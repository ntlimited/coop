#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <semaphore>
#include <vector>

#include <benchmark/benchmark.h>

#include "coop/context.h"
#include "coop/cooperator.h"
#include "coop/coordinator.h"
#include "coop/epoch/epoch.h"
#include "coop/self.h"
#include "coop/signal.h"
#include "coop/thread.h"

namespace
{

struct BenchmarkArgs
{
    benchmark::State* state;
    std::function<void(coop::Context*, benchmark::State&)>* fn;
};

struct BenchRetireEntry : coop::epoch::RetireEntry
{
    bool* m_done{nullptr};
};

// Run a benchmark body inside a cooperator with N additional idle contexts parked on a single
// coordinator. Exposes whether epoch pin/watermark operations scale with total live contexts on
// the cooperator or only with actively pinned contexts.
//
static void RunWithParkedContexts(
    benchmark::State& state,
    size_t parkedCount,
    std::function<void(coop::Context*, coop::epoch::Manager&,
                       std::vector<coop::Context*> const&, benchmark::State&)> fn)
{
    coop::Cooperator cooperator;
    coop::Thread thread(&cooperator);

    std::function<void(coop::Context*, benchmark::State&)> body =
        [&](coop::Context* ctx, benchmark::State& st)
    {
        auto* co = ctx->GetCooperator();
        auto& mgr = *coop::epoch::GetManager();

        coop::Signal releaseAll(ctx);
        std::vector<coop::Context*> parked(parkedCount, nullptr);
        size_t exited = 0;

        coop::SpawnConfiguration smallStack{.stackSize = 4096};
        for (size_t i = 0; i < parkedCount; ++i)
        {
            co->Spawn(smallStack, [&, i](coop::Context* self)
            {
                parked[i] = self;
                releaseAll.Wait(self);
                ++exited;
            });
        }

        fn(ctx, mgr, parked, st);

        releaseAll.Notify(ctx, false);
        while (exited < parkedCount)
        {
            ctx->Yield(true);
        }
        ctx->Yield(true);
    };

    BenchmarkArgs args{&state, &body};
    cooperator.Submit([](coop::Context* ctx, void* arg)
    {
        auto* a = static_cast<BenchmarkArgs*>(arg);
        (*a->fn)(ctx, *a->state);
        ctx->GetCooperator()->Shutdown();
    }, &args);
}

} // end namespace

// ---------------------------------------------------------------------------
// BM_Epoch_PinUnpin_Parked — application Pin + Unpin with N parked contexts
// ---------------------------------------------------------------------------
//
// Transaction begin/commit pins and unpins the calling context's application slot and publishes
// the cooperator's watermark on each transition. Flat latency across N = 0..4096 confirms that
// watermark maintenance does not walk idle parked contexts.
//
static void BM_Epoch_PinUnpin_Parked(benchmark::State& state)
{
    size_t const parkedCount = static_cast<size_t>(state.range(0));

    RunWithParkedContexts(state, parkedCount,
        [](coop::Context* ctx, coop::epoch::Manager& mgr,
           std::vector<coop::Context*> const&, benchmark::State& st)
    {
        for (int i = 0; i < 16; ++i)
        {
            mgr.Advance();
        }
        coop::epoch::Epoch const pinEpoch = mgr.Current();

        int64_t iters = 0;
        for (auto _ : st)
        {
            mgr.Pin(ctx, pinEpoch);
            benchmark::DoNotOptimize(ctx->GetCooperator()->GetEpochWatermark());
            mgr.Unpin(ctx);
            ++iters;
        }
        st.SetItemsProcessed(iters);
    });
}
BENCHMARK(BM_Epoch_PinUnpin_Parked)->Arg(0)->Arg(64)->Arg(512)->Arg(4096);

// ---------------------------------------------------------------------------
// BM_Epoch_Guard_Parked — sole Guard enter/exit with N parked contexts
// ---------------------------------------------------------------------------
//
// An isolated reader traversal enters at Epoch{1} and restores m_epochExact on exit without
// consulting unpinned contexts or dereferencing the application-pin heap root.
//
static void BM_Epoch_Guard_Parked(benchmark::State& state)
{
    size_t const parkedCount = static_cast<size_t>(state.range(0));

    RunWithParkedContexts(state, parkedCount,
        [](coop::Context* ctx, coop::epoch::Manager& mgr,
           std::vector<coop::Context*> const&, benchmark::State& st)
    {
        for (int i = 0; i < 16; ++i)
        {
            mgr.Advance();
        }

        int64_t iters = 0;
        for (auto _ : st)
        {
            coop::epoch::Guard guard(mgr, ctx);
            benchmark::DoNotOptimize(guard.PinnedEpoch());
            ++iters;
        }
        st.SetItemsProcessed(iters);
    });
}
BENCHMARK(BM_Epoch_Guard_Parked)->Arg(0)->Arg(64)->Arg(512)->Arg(4096);

// ---------------------------------------------------------------------------
// BM_Epoch_OverlappingGuard_Parked — Guard enter/exit while a sibling traverses
// ---------------------------------------------------------------------------
//
// When a sibling context already holds a traversal pin (or an Epoch{1} pin forces m_epochExact
// below the single-traversal restore threshold), Exit cannot restore m_epochExact > 1. Active
// traversal counting keeps both overlapping Exit and final Exit O(1) regardless of N parked
// contexts.
//
static void BM_Epoch_OverlappingGuard_Parked(benchmark::State& state)
{
    size_t const parkedCount = static_cast<size_t>(state.range(0));

    RunWithParkedContexts(state, parkedCount,
        [](coop::Context* ctx, coop::epoch::Manager& mgr,
           std::vector<coop::Context*> const&, benchmark::State& st)
    {
        for (int i = 0; i < 16; ++i)
        {
            mgr.Advance();
        }

        // Keep one sibling parked with an active traversal pin across the benchmark loop.
        //
        coop::Coordinator holdSibling;
        holdSibling.TryAcquire(ctx);
        bool siblingDone = false;
        ctx->GetCooperator()->Spawn({.stackSize = 4096}, [&](coop::Context* sibling)
        {
            mgr.Enter(sibling);
            holdSibling.Acquire(sibling);
            mgr.Exit(sibling);
            siblingDone = true;
        });

        int64_t iters = 0;
        for (auto _ : st)
        {
            coop::epoch::Guard guard(mgr, ctx);
            benchmark::DoNotOptimize(guard.PinnedEpoch());
            ++iters;
        }
        st.SetItemsProcessed(iters);

        holdSibling.Release(ctx, false);
        while (!siblingDone)
        {
            ctx->Yield(true);
        }
        ctx->Yield(true);
    });
}
BENCHMARK(BM_Epoch_OverlappingGuard_Parked)->Arg(0)->Arg(64)->Arg(512)->Arg(4096);

// ---------------------------------------------------------------------------
// BM_Epoch_SnapshotPins_Parked — SnapshotPins query with N parked contexts
// ---------------------------------------------------------------------------
//
// Observability snapshots read the active traversal counter and pairing-heap root/count directly
// rather than walking parked context segments.
//
static void BM_Epoch_SnapshotPins_Parked(benchmark::State& state)
{
    size_t const parkedCount = static_cast<size_t>(state.range(0));

    RunWithParkedContexts(state, parkedCount,
        [](coop::Context* ctx, coop::epoch::Manager& mgr,
           std::vector<coop::Context*> const&, benchmark::State& st)
    {
        for (int i = 0; i < 16; ++i)
        {
            mgr.Advance();
        }
        mgr.Pin(ctx, mgr.Current());

        int64_t iters = 0;
        for (auto _ : st)
        {
            auto snap = mgr.SnapshotPins();
            benchmark::DoNotOptimize(snap);
            ++iters;
        }
        st.SetItemsProcessed(iters);

        mgr.Unpin(ctx);
    });
}
BENCHMARK(BM_Epoch_SnapshotPins_Parked)->Arg(0)->Arg(64)->Arg(512)->Arg(4096);

// ---------------------------------------------------------------------------
// BM_Epoch_AdvancePin_Parked — fence-free monotonic AdvancePin with N parked
// ---------------------------------------------------------------------------
//
// Long-lived sessions refreshing their read snapshot monotonically raise their application pin
// in place via AdvancePin without transiently unpinning to Alive() or executing a seq_cst fence.
//
static void BM_Epoch_AdvancePin_Parked(benchmark::State& state)
{
    size_t const parkedCount = static_cast<size_t>(state.range(0));

    RunWithParkedContexts(state, parkedCount,
        [](coop::Context* ctx, coop::epoch::Manager& mgr,
           std::vector<coop::Context*> const&, benchmark::State& st)
    {
        mgr.Pin(ctx, mgr.Current());

        int64_t iters = 0;
        for (auto _ : st)
        {
            auto const next = mgr.Advance();
            mgr.AdvancePin(ctx, next);
            benchmark::DoNotOptimize(ctx->GetCooperator()->GetEpochWatermark());
            ++iters;
        }
        st.SetItemsProcessed(iters);

        mgr.Unpin(ctx);
    });
}
BENCHMARK(BM_Epoch_AdvancePin_Parked)->Arg(0)->Arg(64)->Arg(512)->Arg(4096);

// ---------------------------------------------------------------------------
// BM_Epoch_Reclaim_Empty — Reclaim() on an empty retire queue
// ---------------------------------------------------------------------------
//
// Periodic drain calls frequently find nothing retired. Empty-queue detection returns in O(1)
// without executing SafeEpoch()'s seq_cst fence or scanning cross-core watermarks.
//
static void BM_Epoch_Reclaim_Empty(benchmark::State& state)
{
    RunWithParkedContexts(state, 0,
        [](coop::Context*, coop::epoch::Manager& mgr,
           std::vector<coop::Context*> const&, benchmark::State& st)
    {
        int64_t iters = 0;
        for (auto _ : st)
        {
            benchmark::DoNotOptimize(mgr.Reclaim());
            ++iters;
        }
        st.SetItemsProcessed(iters);
    });
}
BENCHMARK(BM_Epoch_Reclaim_Empty);

// ---------------------------------------------------------------------------
// BM_Epoch_Reclaim_Blocked — Reclaim() while a remote witness pin holds horizon
// ---------------------------------------------------------------------------
//
// When a long-lived reader on another cooperator holds back the safe horizon, Reclaim() probes
// the cached witness slot with a relaxed load before paying a seq_cst fence and full scan.
//
static void BM_Epoch_Reclaim_Blocked(benchmark::State& state)
{
    coop::Cooperator blockerCoop;
    coop::Thread blockerThread(&blockerCoop);
    std::binary_semaphore blockerPinned{0};
    std::binary_semaphore releaseBlocker{0};

    blockerCoop.Submit([&](coop::Context* ctx)
    {
        auto& mgrB = *coop::epoch::GetManager();
        mgrB.Pin(ctx, coop::epoch::Epoch{1});
        blockerPinned.release();
        releaseBlocker.acquire();
        mgrB.Unpin(ctx);
        ctx->GetCooperator()->Shutdown();
    });
    blockerPinned.acquire();

    RunWithParkedContexts(state, 0,
        [&](coop::Context*, coop::epoch::Manager& mgr,
            std::vector<coop::Context*> const&, benchmark::State& st)
    {
        bool reclaimed = false;
        BenchRetireEntry entry;
        entry.m_done = &reclaimed;
        entry.reclaim = [](coop::epoch::RetireEntry* e)
        {
            *static_cast<BenchRetireEntry*>(e)->m_done = true;
        };

        mgr.Advance();
        mgr.Retire(&entry);
        mgr.Advance();

        // Prime the initial full scan so m_lastBlockerSlot caches the remote blocker.
        //
        benchmark::DoNotOptimize(mgr.Reclaim());

        int64_t iters = 0;
        for (auto _ : st)
        {
            benchmark::DoNotOptimize(mgr.Reclaim());
            ++iters;
        }
        st.SetItemsProcessed(iters);

        releaseBlocker.release();
        while (!reclaimed)
        {
            mgr.Reclaim();
        }
    });
}
BENCHMARK(BM_Epoch_Reclaim_Blocked);

// ---------------------------------------------------------------------------
// BM_Epoch_SafeEpoch_MultiCoop — SafeEpoch() scan across N live cooperators
// ---------------------------------------------------------------------------
//
// Measures the lock-free contiguous watermark-table scan (including its leading seq_cst EBR
// fence) across N active cooperators without global mutex serialization or pointer chasing.
//
static void BM_Epoch_SafeEpoch_MultiCoop(benchmark::State& state)
{
    size_t const totalCoops = static_cast<size_t>(state.range(0));
    size_t const peerCount = totalCoops > 0 ? totalCoops - 1 : 0;

    std::atomic<size_t> peersReady{0};
    std::counting_semaphore<128> stopPeers{0};
    std::vector<std::unique_ptr<coop::Cooperator>> peerCoops;
    std::vector<std::unique_ptr<coop::Thread>> peerThreads;
    peerCoops.reserve(peerCount);
    peerThreads.reserve(peerCount);

    for (size_t i = 0; i < peerCount; ++i)
    {
        peerCoops.push_back(std::make_unique<coop::Cooperator>());
        peerThreads.push_back(std::make_unique<coop::Thread>(peerCoops.back().get()));
        peerCoops.back()->Submit([&, i](coop::Context* ctx)
        {
            auto& peerMgr = *coop::epoch::GetManager();
            for (size_t a = 0; a <= i + 4; ++a)
            {
                peerMgr.Advance();
            }
            peerMgr.Pin(ctx, peerMgr.Current());
            peersReady.fetch_add(1, std::memory_order_release);

            stopPeers.acquire();
            peerMgr.Unpin(ctx);
            ctx->GetCooperator()->Shutdown();
        });
    }

    while (peersReady.load(std::memory_order_acquire) < peerCount)
    {
        std::this_thread::yield();
    }

    RunWithParkedContexts(state, 0,
        [](coop::Context* ctx, coop::epoch::Manager& mgr,
           std::vector<coop::Context*> const&, benchmark::State& st)
    {
        for (int i = 0; i < 4; ++i)
        {
            mgr.Advance();
        }
        mgr.Pin(ctx, mgr.Current());

        int64_t iters = 0;
        for (auto _ : st)
        {
            benchmark::DoNotOptimize(mgr.SafeEpoch());
            ++iters;
        }
        st.SetItemsProcessed(iters);

        mgr.Unpin(ctx);
    });

    for (size_t i = 0; i < peerCount; ++i)
    {
        stopPeers.release();
    }
    peerThreads.clear();
    peerCoops.clear();
}
BENCHMARK(BM_Epoch_SafeEpoch_MultiCoop)->Arg(1)->Arg(4)->Arg(16)->Arg(32);
