#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>

#include <benchmark/benchmark.h>

#include "coop/burst.h"
#include "coop/context.h"
#include "coop/cooperator.h"
#include "coop/epoch/epoch.h"
#include "coop/rcu.h"
#include "coop/self.h"
#include "coop/thread.h"

namespace
{

struct BenchmarkArgs
{
    benchmark::State* state;
    std::function<void(coop::Context*, benchmark::State&)>* fn;
};

static void RunInCooperatorBench(
    benchmark::State& state,
    std::function<void(coop::Context*, benchmark::State&)> fn)
{
    coop::Cooperator cooperator;
    coop::Thread thread(&cooperator);

    BenchmarkArgs args{&state, &fn};
    cooperator.Submit([](coop::Context* ctx, void* arg)
    {
        auto* a = static_cast<BenchmarkArgs*>(arg);
        (*a->fn)(ctx, *a->state);
        ctx->GetCooperator()->Shutdown();
    }, &args);
}

struct BenchPayload
{
    uint64_t key{0x123456789abcdef0ULL};
    uint64_t value{42};
};

// Indirect step functions compiled with COOP_PRESERVE_NONE vs default System V / AAPCS64 ABI.
//
COOP_PRESERVE_NONE [[gnu::noinline]] uint64_t PreserveNoneStage0(
    coop::BurstToken, uint64_t x, uint64_t y, uint64_t z) noexcept
{
    return (x ^ (y << 7)) + z * 0x9e3779b97f4a7c15ULL;
}

COOP_PRESERVE_NONE [[gnu::noinline]] uint64_t PreserveNoneStage1(
    coop::BurstToken, uint64_t x, uint64_t y, uint64_t z) noexcept
{
    return ((x + y) ^ (z >> 5)) * 0xbf58476d1ce4e5b9ULL;
}

[[gnu::noinline]] uint64_t SysVStage0(uint64_t x, uint64_t y, uint64_t z) noexcept
{
    return (x ^ (y << 7)) + z * 0x9e3779b97f4a7c15ULL;
}

[[gnu::noinline]] uint64_t SysVStage1(uint64_t x, uint64_t y, uint64_t z) noexcept
{
    return ((x + y) ^ (z >> 5)) * 0xbf58476d1ce4e5b9ULL;
}

using PreserveNoneFn = decltype(&PreserveNoneStage0);
using SysVFn         = decltype(&SysVStage0);

[[gnu::noinline]] uint64_t ScratchKernelBurst(coop::Cooperator* co, uint32_t seed) noexcept
{
    coop::BurstScratchLease lease(co);
    auto* a = lease.Alloc<uint32_t>(256, 64);
    auto* b = lease.Alloc<uint32_t>(256, 64);
    a[0] = seed;
    a[64] = seed ^ 0x55aa55aau;
    b[0] = a[0] + 1u;
    b[64] = a[64] + 3u;
    benchmark::DoNotOptimize(a);
    benchmark::DoNotOptimize(b);
    return static_cast<uint64_t>(b[0] ^ b[64]);
}

[[gnu::noinline]] uint64_t StackAlign64Kernel(uint32_t seed) noexcept
{
    alignas(64) uint32_t a[256];
    alignas(64) uint32_t b[256];
    a[0] = seed;
    a[64] = seed ^ 0x55aa55aau;
    b[0] = a[0] + 1u;
    b[64] = a[64] + 3u;
    benchmark::DoNotOptimize(a);
    benchmark::DoNotOptimize(b);
    return static_cast<uint64_t>(b[0] ^ b[64]);
}

[[gnu::noinline]] uint64_t HeapAlign64Kernel(uint32_t seed) noexcept
{
    void* rawA = nullptr;
    void* rawB = nullptr;
    if (posix_memalign(&rawA, 64, 256 * sizeof(uint32_t)) != 0 ||
        posix_memalign(&rawB, 64, 256 * sizeof(uint32_t)) != 0)
    {
        std::free(rawA);
        std::free(rawB);
        return 0;
    }
    auto* a = static_cast<uint32_t*>(rawA);
    auto* b = static_cast<uint32_t*>(rawB);
    a[0] = seed;
    a[64] = seed ^ 0x55aa55aau;
    b[0] = a[0] + 1u;
    b[64] = a[64] + 3u;
    benchmark::DoNotOptimize(a);
    benchmark::DoNotOptimize(b);
    uint64_t const res = static_cast<uint64_t>(b[0] ^ b[64]);
    std::free(rawB);
    std::free(rawA);
    return res;
}

} // end anonymous namespace

// ---------------------------------------------------------------------------
// BM_EmptyLoop_Baseline, BM_Rcu_ReadGuard vs BM_Epoch_Guard_Baseline
// ---------------------------------------------------------------------------
//
// Prices zero-instruction read-side RCU (coop::rcu::Guard + rcu::Load) against traditional
// epoch-based reclamation traversal pinning (coop::epoch::Guard, which publishes a watermark and
// executes a seq_cst store-buffer handshake fence on entry), anchored against the bare loop floor.
// Both root and payload are escaped and clobbered each iteration so -O3 / ThinLTO cannot fold
// the atomic root load or p->value dereference into an immediate constant addition.
//
static void BM_EmptyLoop_Baseline(benchmark::State& state)
{
    RunInCooperatorBench(state, [](coop::Context*, benchmark::State& st)
    {
        uint64_t n = 0;
        int64_t iters = 0;

        for (auto _ : st)
        {
            benchmark::DoNotOptimize(n);
            benchmark::ClobberMemory();
            ++iters;
        }
        st.SetItemsProcessed(iters);
    });
}
BENCHMARK(BM_EmptyLoop_Baseline);

static void BM_Rcu_ReadGuard(benchmark::State& state)
{
    RunInCooperatorBench(state, [](coop::Context*, benchmark::State& st)
    {
        BenchPayload payload{};
        std::atomic<BenchPayload*> root{&payload};
        BenchPayload* escapedPayload = &payload;
        std::atomic<BenchPayload*>* escapedRoot = &root;
        benchmark::DoNotOptimize(escapedPayload);
        benchmark::DoNotOptimize(escapedRoot);

        uint64_t sum = 0;
        int64_t iters = 0;

        for (auto _ : st)
        {
            benchmark::ClobberMemory();
            coop::rcu::Guard guard;
            BenchPayload const* p = coop::rcu::Load(*escapedRoot, guard);
            sum += p->value;
            benchmark::DoNotOptimize(sum);
            ++iters;
        }
        st.SetItemsProcessed(iters);
    });
}
BENCHMARK(BM_Rcu_ReadGuard);

static void BM_Epoch_Guard_Baseline(benchmark::State& state)
{
    RunInCooperatorBench(state, [](coop::Context* ctx, benchmark::State& st)
    {
        auto& mgr = *coop::epoch::GetManager();
        for (int i = 0; i < 8; ++i)
        {
            mgr.Advance();
        }

        BenchPayload payload{};
        std::atomic<BenchPayload*> root{&payload};
        BenchPayload* escapedPayload = &payload;
        std::atomic<BenchPayload*>* escapedRoot = &root;
        benchmark::DoNotOptimize(escapedPayload);
        benchmark::DoNotOptimize(escapedRoot);

        uint64_t sum = 0;
        int64_t iters = 0;

        for (auto _ : st)
        {
            benchmark::ClobberMemory();
            coop::epoch::Guard guard(mgr, ctx);
            BenchPayload const* p = escapedRoot->load(std::memory_order_acquire);
            sum += p->value;
            benchmark::DoNotOptimize(sum);
            ++iters;
        }
        st.SetItemsProcessed(iters);
    });
}
BENCHMARK(BM_Epoch_Guard_Baseline);

// ---------------------------------------------------------------------------
// BM_PreserveNone_StepPipeline vs BM_SysV_StepPipeline_Baseline
// ---------------------------------------------------------------------------
//
// Evaluates a 4-stage indirect function-pointer pipeline while keeping 12 64-bit accumulators
// live in the caller loop, pricing COOP_PRESERVE_NONE register allocation against standard ABI
// callee-save prologue/epilogue spills inside each indirect step function.
//
static void BM_PreserveNone_StepPipeline(benchmark::State& state)
{
    RunInCooperatorBench(state, [](coop::Context*, benchmark::State& st)
    {
        std::array<PreserveNoneFn, 4> stages = {
            &PreserveNoneStage0, &PreserveNoneStage1,
            &PreserveNoneStage0, &PreserveNoneStage1,
        };
        benchmark::DoNotOptimize(stages.data());

        uint64_t a0 = 1, a1 = 2, a2 = 3, a3 = 4, a4 = 5, a5 = 6;
        uint64_t a6 = 7, a7 = 8, a8 = 9, a9 = 10, a10 = 11, a11 = 12;
        int64_t iters = 0;

        for (auto _ : st)
        {
            coop::NoYieldScope burst;
            auto const tok = burst.Token();
            a0  ^= stages[0](tok, a0, a6, a11);
            a3  += stages[1](tok, a1, a7, a10);
            a6  ^= stages[2](tok, a2, a8, a9);
            a9  += stages[3](tok, a4, a5, a3);
            a11 ^= (a0 + a6 + a9);
            ++iters;
        }
        benchmark::DoNotOptimize(a0 ^ a3 ^ a6 ^ a9 ^ a11 ^ a1 ^ a2 ^ a4 ^ a5 ^ a7 ^ a8 ^ a10);
        st.SetItemsProcessed(iters * 4);
    });
}
BENCHMARK(BM_PreserveNone_StepPipeline);

static void BM_SysV_StepPipeline_Baseline(benchmark::State& state)
{
    RunInCooperatorBench(state, [](coop::Context*, benchmark::State& st)
    {
        std::array<SysVFn, 4> stages = {
            &SysVStage0, &SysVStage1,
            &SysVStage0, &SysVStage1,
        };
        benchmark::DoNotOptimize(stages.data());

        uint64_t a0 = 1, a1 = 2, a2 = 3, a3 = 4, a4 = 5, a5 = 6;
        uint64_t a6 = 7, a7 = 8, a8 = 9, a9 = 10, a10 = 11, a11 = 12;
        int64_t iters = 0;

        for (auto _ : st)
        {
            a0  ^= stages[0](a0, a6, a11);
            a3  += stages[1](a1, a7, a10);
            a6  ^= stages[2](a2, a8, a9);
            a9  += stages[3](a4, a5, a3);
            a11 ^= (a0 + a6 + a9);
            ++iters;
        }
        benchmark::DoNotOptimize(a0 ^ a3 ^ a6 ^ a9 ^ a11 ^ a1 ^ a2 ^ a4 ^ a5 ^ a7 ^ a8 ^ a10);
        st.SetItemsProcessed(iters * 4);
    });
}
BENCHMARK(BM_SysV_StepPipeline_Baseline);

// ---------------------------------------------------------------------------
// BM_BurstScratch_64B vs stack alignas(64) DRAP / heap posix_memalign
// ---------------------------------------------------------------------------
//
// Compares per-burst 64-byte-aligned scratch acquisition from the cooperator's L1 scratchpad
// against over-aligned stack frames (DRAP realignment) and dynamic heap allocation.
//
static void BM_BurstScratch_64B(benchmark::State& state)
{
    RunInCooperatorBench(state, [](coop::Context* ctx, benchmark::State& st)
    {
        auto* co = ctx->GetCooperator();
        (void)ScratchKernelBurst(co, 1u);

        uint32_t seed = 1u;
        uint64_t acc = 0;
        int64_t iters = 0;
        for (auto _ : st)
        {
            acc ^= ScratchKernelBurst(co, seed++);
            ++iters;
        }
        benchmark::DoNotOptimize(acc);
        st.SetItemsProcessed(iters);
    });
}
BENCHMARK(BM_BurstScratch_64B);

static void BM_StackAlign64_DRAP_Baseline(benchmark::State& state)
{
    RunInCooperatorBench(state, [](coop::Context*, benchmark::State& st)
    {
        uint32_t seed = 1u;
        uint64_t acc = 0;
        int64_t iters = 0;
        for (auto _ : st)
        {
            acc ^= StackAlign64Kernel(seed++);
            ++iters;
        }
        benchmark::DoNotOptimize(acc);
        st.SetItemsProcessed(iters);
    });
}
BENCHMARK(BM_StackAlign64_DRAP_Baseline);

static void BM_HeapAlign64_Baseline(benchmark::State& state)
{
    RunInCooperatorBench(state, [](coop::Context*, benchmark::State& st)
    {
        uint32_t seed = 1u;
        uint64_t acc = 0;
        int64_t iters = 0;
        for (auto _ : st)
        {
            acc ^= HeapAlign64Kernel(seed++);
            ++iters;
        }
        benchmark::DoNotOptimize(acc);
        st.SetItemsProcessed(iters);
    });
}
BENCHMARK(BM_HeapAlign64_Baseline);

// ---------------------------------------------------------------------------
// BM_FpModeLease_FTZ — subnormal decay burst with and without FlushDenormals
// ---------------------------------------------------------------------------
//
// Measures a 64-lane floating-point decay loop entering IEEE-754 subnormal range under
// FpModeLease(FpMode::FlushDenormals) vs default gradual underflow.
//
static void BM_FpModeLease_FTZ(benchmark::State& state)
{
    bool const flushDenormals = state.range(0) != 0;

    RunInCooperatorBench(state, [flushDenormals](coop::Context*, benchmark::State& st)
    {
        alignas(64) std::array<float, 64> lanes{};
        float const decay = 0.5f;
        int64_t iters = 0;

        for (auto _ : st)
        {
            for (size_t i = 0; i < lanes.size(); ++i)
            {
                lanes[i] = 1e-35f * static_cast<float>(i + 1);
            }
            benchmark::DoNotOptimize(lanes.data());

            if (flushDenormals)
            {
                coop::reg::FpModeLease lease(coop::reg::FpMode::FlushDenormals);
                for (int step = 0; step < 32; ++step)
                {
                    for (float& v : lanes)
                    {
                        v *= decay;
                    }
                    benchmark::DoNotOptimize(lanes.data());
                }
            }
            else
            {
                for (int step = 0; step < 32; ++step)
                {
                    for (float& v : lanes)
                    {
                        v *= decay;
                    }
                    benchmark::DoNotOptimize(lanes.data());
                }
            }
            ++iters;
        }
        st.SetItemsProcessed(iters * static_cast<int64_t>(lanes.size() * 32));
    });
}
BENCHMARK(BM_FpModeLease_FTZ)->Arg(1)->Arg(0);
