#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <semaphore>
#include <span>
#include <thread>
#include <vector>

#include <benchmark/benchmark.h>

#include "coop/cooperator.h"
#include "coop/countdown_latch.h"
#include "coop/group.h"
#include "coop/thread.h"
#include "coop/work/ask.h"
#include "coop/work/blocking_pool.h"
#include "coop/work/detail/deque.h"
#include "coop/work/erg.h"
#include "coop/work/grid.h"
#include "coop/work/parallel.h"

// ---------------------------------------------------------------------------
// Gating microbenchmarks for the two speculative concurrency builds in the
// backlog: a per-cooperator Erg slab with cross-thread free (#8) and a
// block-based / owner-cooperative deque to enable chunked steals (#4).
//
// Both builds are expensive and both are justified ONLY if the substrate unit
// they replace is hot. bench_fanout.cpp measures the whole pipeline and cannot
// price a single new/delete or a single steal CAS. These benchmarks isolate
// exactly those two units so the go/no-go is a number, not a hunch:
//
//   - Erg alloc/free  -> greenlights or kills #8 (the slab must beat plain
//                        new/delete, and especially malloc's CROSS-THREAD free,
//                        which is what a stealer on another core pays).
//   - one steal CAS   -> greenlights or kills #4 (chunking only pays if the
//                        per-item steal cost is a meaningful fraction of a
//                        morsel's runtime; the balancing work puts irregular
//                        morsels at tens of microseconds).
//
// All numbers are algorithm-intrinsic where possible (success/attempt counts on
// the steal path) so a shared, noisy box does not corrupt the verdict.
// ---------------------------------------------------------------------------

namespace
{

// A no-op Erg body: the smallest possible Run(), so the benchmark prices the
// allocation, the virtual dispatch, and the free -- not the work.
//
struct Noop
{
    void operator()() const { benchmark::DoNotOptimize(this); }
};

} // namespace

// -- (1a) Erg alloc + run + free, all on one thread -------------------------
//
// Steady-state cost of a shed-then-locally-stolen Erg: the common Grid path
// where the cooperator that shed the work is also the one that runs and frees
// it. This is the floor #8 must beat for the no-migration case.
//
static void BM_ErgAllocFree(benchmark::State& state)
{
    for (auto _ : state)
    {
        coop::work::Erg* e = coop::work::MakeErg(Noop{});
        coop::work::RunErg(e);              // runs Noop, then delete
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_ErgAllocFree);

// Pooled local alloc + run + free on a Grid-participating cooperator (owner-local ErgPool fast
// path: zero atomics, zero system allocator calls in steady state).
//
static void BM_ErgAllocFree_GridLocal(benchmark::State& state)
{
    coop::work::Grid grid;
    grid.Init(1, std::chrono::hours(1), std::chrono::hours(1));
    coop::Cooperator co;
    {
        coop::Thread thread(&co);
        grid.Join(&co);
        co.SubmitSync([](coop::Context*) {});
        co.SubmitSync([&](coop::Context*)
        {
            for (auto _ : state)
            {
                coop::work::Erg* e = coop::work::MakeErg(Noop{});
                coop::work::RunErg(e);
            }
            state.SetItemsProcessed(state.iterations());
        });
        co.Shutdown();
    }
}
BENCHMARK(BM_ErgAllocFree_GridLocal);

// -- (1b) Run only, no allocation -------------------------------------------
//
// The same Erg dispatched from the stack, no new/delete. Subtracting this from
// (1a) isolates the pure malloc+free cost from the virtual call overhead.
//
static void BM_ErgRunOnly(benchmark::State& state)
{
    coop::work::ErgImpl<Noop> e{Noop{}};
    coop::work::Erg* p = &e;
    for (auto _ : state)
    {
        p->Run();
        benchmark::ClobberMemory();
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_ErgRunOnly);

// -- (1c) Cross-thread free -------------------------------------------------
//
// The case a slab actually has to beat: an Erg shed (allocated) on one core and
// run+freed by a stealer on another. glibc malloc returns the block to the
// allocating arena under a lock, so the free crosses cores. A pinned consumer
// thread drains a bounded SPSC ring and frees; the benchmark thread allocates
// and pushes. Backpressure makes the reported ns/Erg the throughput of the
// slower side of the alloc||cross-free pipeline -- the real steady-state cost.
//
static void BM_ErgAllocFree_CrossThread(benchmark::State& state)
{
    constexpr size_t kRing = 4096;             // power of two
    constexpr size_t kMask = kRing - 1;
    std::vector<std::atomic<coop::work::Erg*>> ring(kRing);
    for (auto& slot : ring)
    {
        slot.store(nullptr, std::memory_order_relaxed);
    }

    std::atomic<bool> stop{false};
    alignas(64) std::atomic<uint64_t> head{0};  // consumer reads here
    alignas(64) std::atomic<uint64_t> tail{0};  // producer writes here

    std::thread consumer([&]
    {
        // Pin the consumer to a sibling core so the free genuinely crosses cores.
        //
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(3, &set);
        pthread_setaffinity_np(pthread_self(), sizeof(set), &set);

        uint64_t h = 0;
        while (true)
        {
            coop::work::Erg* e = ring[h & kMask].exchange(nullptr, std::memory_order_acquire);
            if (e == nullptr)
            {
                if (stop.load(std::memory_order_acquire) &&
                    head.load(std::memory_order_relaxed) == tail.load(std::memory_order_acquire))
                {
                    break;
                }
                continue;
            }
            coop::work::RunErg(e);              // Run + cross-thread delete
            ++h;
            head.store(h, std::memory_order_release);
        }
    });

    uint64_t t = 0;
    for (auto _ : state)
    {
        coop::work::Erg* e = coop::work::MakeErg(Noop{});
        // Wait for a free ring slot (consumer has drained it).
        //
        while (t - head.load(std::memory_order_acquire) >= kRing)
        {
            benchmark::DoNotOptimize(t);
        }
        ring[t & kMask].store(e, std::memory_order_release);
        ++t;
        tail.store(t, std::memory_order_release);
    }

    stop.store(true, std::memory_order_release);
    consumer.join();
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_ErgAllocFree_CrossThread)->UseRealTime();

// Same cross-core SPSC pipeline as BM_ErgAllocFree_CrossThread, run between two Grid-joined
// cooperators so MakeErg allocates from the producer shard's ErgPool and RunErg returns blocks via
// the lock-free MPSC remote-free list instead of cross-arena malloc/free.
//
static void BM_ErgAllocFree_GridCrossCoop(benchmark::State& state)
{
    constexpr size_t kRing = 4096;
    constexpr size_t kMask = kRing - 1;
    std::vector<std::atomic<coop::work::Erg*>> ring(kRing);
    for (auto& slot : ring)
    {
        slot.store(nullptr, std::memory_order_relaxed);
    }

    std::atomic<bool> stop{false};
    std::binary_semaphore consumerDone{0};
    alignas(64) std::atomic<uint64_t> head{0};
    alignas(64) std::atomic<uint64_t> tail{0};

    coop::work::Grid grid;
    grid.Init(2, std::chrono::hours(1), std::chrono::hours(1));
    coop::Cooperator producerCo({.cpuAffinity = 1});
    coop::Cooperator consumerCo({.cpuAffinity = 3});
    {
        coop::Thread producerThread(&producerCo);
        coop::Thread consumerThread(&consumerCo);
        grid.Join(&producerCo);
        grid.Join(&consumerCo);
        producerCo.SubmitSync([](coop::Context*) {});
        consumerCo.SubmitSync([](coop::Context*) {});

        consumerCo.Submit([&](coop::Context*)
        {
            uint64_t h = 0;
            while (true)
            {
                coop::work::Erg* e = ring[h & kMask].exchange(nullptr, std::memory_order_acquire);
                if (e == nullptr)
                {
                    if (stop.load(std::memory_order_acquire) &&
                        head.load(std::memory_order_relaxed) ==
                            tail.load(std::memory_order_acquire))
                    {
                        break;
                    }
                    continue;
                }
                coop::work::RunErg(e);
                ++h;
                head.store(h, std::memory_order_release);
            }
            consumerDone.release();
        });

        producerCo.SubmitSync([&](coop::Context*)
        {
            uint64_t t = 0;
            for (auto _ : state)
            {
                coop::work::Erg* e = coop::work::MakeErg(Noop{});
                while (t - head.load(std::memory_order_acquire) >= kRing)
                {
                    benchmark::DoNotOptimize(t);
                }
                ring[t & kMask].store(e, std::memory_order_release);
                ++t;
                tail.store(t, std::memory_order_release);
            }
        });

        stop.store(true, std::memory_order_release);
        consumerDone.acquire();
        producerCo.Shutdown();
        consumerCo.Shutdown();
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_ErgAllocFree_GridCrossCoop)->UseRealTime();

// -- (1d) Cross-thread handoff only, no malloc ------------------------------
//
// Same SPSC pipeline as (1c) but the payload is a single pre-allocated Erg that
// is handed across and never freed -- so this prices only the ring handoff and
// cache-line bounce, with zero malloc traffic. (1c) minus (1d) is the part of
// the cross-thread cost that is genuinely malloc/free arena contention, i.e.
// the part a slab with a cross-thread free-list could actually remove.
//
static void BM_CrossThreadHandoffOnly(benchmark::State& state)
{
    constexpr size_t kRing = 4096;
    constexpr size_t kMask = kRing - 1;
    std::vector<std::atomic<coop::work::Erg*>> ring(kRing);
    for (auto& slot : ring)
    {
        slot.store(nullptr, std::memory_order_relaxed);
    }

    coop::work::Erg* token = coop::work::MakeErg(Noop{});   // one block, reused forever
    std::atomic<bool> stop{false};
    alignas(64) std::atomic<uint64_t> head{0};
    alignas(64) std::atomic<uint64_t> tail{0};

    std::thread consumer([&]
    {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(3, &set);
        pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
        uint64_t h = 0;
        while (true)
        {
            coop::work::Erg* e = ring[h & kMask].exchange(nullptr, std::memory_order_acquire);
            if (e == nullptr)
            {
                if (stop.load(std::memory_order_acquire) &&
                    head.load(std::memory_order_relaxed) == tail.load(std::memory_order_acquire))
                {
                    break;
                }
                continue;
            }
            benchmark::DoNotOptimize(e);       // touch it like a real consumer would
            ++h;
            head.store(h, std::memory_order_release);
        }
    });

    uint64_t t = 0;
    for (auto _ : state)
    {
        while (t - head.load(std::memory_order_acquire) >= kRing)
        {
            benchmark::DoNotOptimize(t);
        }
        ring[t & kMask].store(token, std::memory_order_release);
        ++t;
        tail.store(t, std::memory_order_release);
    }

    stop.store(true, std::memory_order_release);
    consumer.join();
    delete token;
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_CrossThreadHandoffOnly)->UseRealTime();

// -- (2a) Uncontended steal cost --------------------------------------------
//
// One thread alone: push an item, steal it back, repeat. No concurrent thief
// and no owner/thief scheduling, so this is the scheduling-noise-free floor for
// a single Steal -- the seq_cst fence plus the lock cmpxchg on m_top. The push
// is priced separately (next benchmark) and subtracted. This number survives a
// saturated box; the contended sweep below does not, so this is the steal CAS
// unit cost #4 has to amortize.
//
static void BM_StealUncontended(benchmark::State& state)
{
    coop::work::detail::Deque<void*, 8192> deque;
    void* item = reinterpret_cast<void*>(uintptr_t{0x1});
    void* out;
    for (auto _ : state)
    {
        deque.PushBottom(item);            // refill the one slot the steal will take
        benchmark::DoNotOptimize(deque.Steal(out));       // Steal: seq_cst fence + lock cmpxchg
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_StealUncontended);

// Owner-local push+pop round trip, for scale: PushBottom + a non-last PopBottom share the same
// seq_cst fence Steal pays but pop takes the LIFO bottom with no cross-thread CAS in the common
// (non-last-element) case. The gap to BM_StealUncontended is the locked top CAS Steal adds.
//
static void BM_OwnerPushPop(benchmark::State& state)
{
    coop::work::detail::Deque<void*, 8192> deque;
    void* item = reinterpret_cast<void*>(uintptr_t{0x1});
    void* out;
    deque.PushBottom(item);                // keep one resident so pops are never last-element
    for (auto _ : state)
    {
        deque.PushBottom(item);
        deque.PopBottom(out);
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_OwnerPushPop);

// -- (2) Steal unit cost vs thief count -------------------------------------
//
// One owner thread keeps a Chase-Lev deque non-empty (PushBottom in a tight
// loop); N pinned thieves Steal concurrently. Because the owner outpaces the
// thieves, a failed Steal is almost always a lost CAS race on m_top -- not an
// empty deque -- so the success/attempt ratio measures the m_top cache-line
// bounce directly. Reported per thief-count sweep point:
//
//   contention    failed attempts per success (CAS races lost = line bounce).
//   success_rate  fraction of Steal() calls that won their m_top CAS.
//
// The contention / success_rate ratios are algorithm-intrinsic and survive a
// loaded box. The items/s (and any ns/steal derived from it) is wall-clock and
// is only trustworthy when every thief + the owner each own an idle physical
// core; under oversubscription it reports the scheduling tax, not the steal.
// Read the ratios for the contention shape; read BM_StealUncontended for the
// unit cost. Manual timing: the loop spins a fixed real-time window and counts
// the steal delta over it, so thread create/join never taxes the interval.
//
static void BM_StealUnitCost(benchmark::State& state)
{
    const int nThieves = static_cast<int>(state.range(0));
    coop::work::detail::Deque<void*, 8192> deque;

    std::atomic<bool> stop{false};
    alignas(64) std::atomic<uint64_t> successes{0};
    alignas(64) std::atomic<uint64_t> attempts{0};

    // Per-thief live counters, one cache line each, so the main thread can read a running steal
    // total mid-run without forcing thieves to share an atomic (which would itself add the very
    // m_top-style contention we are measuring). 8 uint64 == 64 bytes of stride.
    //
    std::vector<std::atomic<uint64_t>> liveSucc(static_cast<size_t>(nThieves) * 8);
    for (auto& c : liveSucc)
    {
        c.store(0, std::memory_order_relaxed);
    }

    // Owner: keep the deque full so thieves always race on a real item.
    //
    std::thread owner([&]
    {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(2, &set);
        pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
        void* item = reinterpret_cast<void*>(uintptr_t{0x1});
        while (!stop.load(std::memory_order_relaxed))
        {
            deque.PushBottom(item);            // false when full; just spin-retry
        }
    });

    std::vector<std::thread> thieves;
    for (int i = 0; i < nThieves; ++i)
    {
        thieves.emplace_back([&, i]
        {
            cpu_set_t set;
            CPU_ZERO(&set);
            CPU_SET(4 + i, &set);              // thieves on cores 4..4+N-1
            pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
            uint64_t s = 0, a = 0;
            std::atomic<uint64_t>& mine = liveSucc[static_cast<size_t>(i) * 8];
            void* out;
            while (!stop.load(std::memory_order_relaxed))
            {
                ++a;
                if (deque.Steal(out))
                {
                    ++s;
                    if ((s & 0x3FF) == 0)
                    {
                        mine.store(s, std::memory_order_relaxed);   // publish ~every 1024 steals
                    }
                }
            }
            mine.store(s, std::memory_order_relaxed);
            successes.fetch_add(s, std::memory_order_relaxed);
            attempts.fetch_add(a, std::memory_order_relaxed);
        });
    }

    // Let the threads reach steady state before measuring.
    //
    std::this_thread::sleep_for(std::chrono::milliseconds(5));

    auto liveTotal = [&]
    {
        uint64_t sum = 0;
        for (int i = 0; i < nThieves; ++i)
        {
            sum += liveSucc[static_cast<size_t>(i) * 8].load(std::memory_order_relaxed);
        }
        return sum;
    };

    uint64_t totalSteals = 0;
    for (auto _ : state)
    {
        uint64_t s0 = liveTotal();
        auto t0 = std::chrono::steady_clock::now();
        // Spin a fixed real-time window; count steals over it.
        //
        while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(2))
        {
            benchmark::DoNotOptimize(s0);
        }
        auto t1 = std::chrono::steady_clock::now();
        uint64_t s1 = liveTotal();
        double secs = std::chrono::duration<double>(t1 - t0).count();
        uint64_t delta = s1 - s0;
        totalSteals += delta;
        // Report the real window as the iteration time and the steals over it as the items;
        // gbench then computes items/s = aggregate steal throughput, ns/steal = 1e9 / that.
        //
        state.SetIterationTime(secs);
    }

    stop.store(true, std::memory_order_relaxed);
    owner.join();
    for (auto& th : thieves)
    {
        th.join();
    }

    uint64_t s = successes.load(), a = attempts.load();
    state.SetItemsProcessed(totalSteals);
    state.counters["thieves"] = nThieves;
    state.counters["contention"] =
        s > 0 ? static_cast<double>(a - s) / static_cast<double>(s) : 0.0;
    state.counters["success_rate"] =
        a > 0 ? static_cast<double>(s) / static_cast<double>(a) : 0.0;
}
BENCHMARK(BM_StealUnitCost)->Arg(1)->Arg(2)->Arg(3)->Arg(4)->UseManualTime();

// Uncontended batch steal throughput: push B items, drain all B in a single StealBatch CAS,
// reporting per-item cost vs single-item BM_StealUncontended.
//
static void BM_Grid_StealBatch_Throughput(benchmark::State& state)
{
    const size_t batchSize = static_cast<size_t>(state.range(0));
    coop::work::detail::Deque<void*, 8192> deque;
    void* item = reinterpret_cast<void*>(uintptr_t{0x1});
    void* out[64];

    for (auto _ : state)
    {
        for (size_t i = 0; i < batchSize; ++i)
        {
            deque.PushBottom(item);
        }
        size_t claimed = deque.StealBatch(out, batchSize, /*takeHalf=*/false);
        benchmark::DoNotOptimize(claimed);
        benchmark::DoNotOptimize(out);
    }
    state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(batchSize));
}
BENCHMARK(BM_Grid_StealBatch_Throughput)->Arg(1)->Arg(4)->Arg(8)->Arg(16);

// Zero-allocation structured ParallelFor across a 4-cooperator Grid.
//
static void BM_Grid_ParallelFor(benchmark::State& state)
{
    constexpr int kWorkers = 4;
    const size_t count = static_cast<size_t>(state.range(0));

    coop::work::Grid grid;
    grid.Init(kWorkers);
    std::vector<std::unique_ptr<coop::Cooperator>> coops(kWorkers);
    std::vector<std::unique_ptr<coop::Thread>> threads(kWorkers);
    for (int m = 0; m < kWorkers; ++m)
    {
        coops[m] = std::make_unique<coop::Cooperator>();
        threads[m] = std::make_unique<coop::Thread>(coops[m].get());
        grid.Join(coops[m].get());
    }
    for (int m = 0; m < kWorkers; ++m)
    {
        coops[m]->SubmitSync([](coop::Context*) {});
    }

    std::vector<uint64_t> data(count, 1);
    coops[0]->SubmitSync([&](coop::Context* ctx)
    {
        for (auto _ : state)
        {
            coop::work::ParallelFor(ctx, 0, count, [&](size_t b, size_t e)
            {
                for (size_t i = b; i < e; ++i)
                {
                    data[i] = data[i] * 1664525ULL + 1013904223ULL;
                }
            });
            benchmark::DoNotOptimize(data.data());
        }
    });

    for (int m = 0; m < kWorkers; ++m)
    {
        coops[m]->Shutdown();
    }
    threads.clear();
    coops.clear();
    state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(count));
}
BENCHMARK(BM_Grid_ParallelFor)->Arg(256)->Arg(1024)->Arg(16384)->Arg(262144)->UseRealTime();

// Bounded-turn zero-allocation AssistGroup across a 4-cooperator Grid (owner on slot 0 + up to 3
// helper slots on shards 1..3), directly comparable to BM_Grid_ParallelFor at identical sizes.
//
static void BM_Grid_AssistGroup_FixedWidth(benchmark::State& state)
{
    constexpr int kWorkers = 4;
    const size_t count = static_cast<size_t>(state.range(0));

    coop::work::Grid grid;
    grid.Init(kWorkers);
    std::vector<std::unique_ptr<coop::Cooperator>> coops(kWorkers);
    std::vector<std::unique_ptr<coop::Thread>> threads(kWorkers);
    for (int m = 0; m < kWorkers; ++m)
    {
        coops[m] = std::make_unique<coop::Cooperator>();
        threads[m] = std::make_unique<coop::Thread>(coops[m].get());
        grid.Join(coops[m].get());
    }
    for (int m = 0; m < kWorkers; ++m)
    {
        coops[m]->SubmitSync([](coop::Context*) {});
    }

    std::vector<uint64_t> data(count, 1);

    struct BenchAssistCtx
    {
        std::atomic<size_t> cursor{0};
        size_t count = 0;
        size_t claimGrain = 64;
        uint64_t* data = nullptr;
    };

    auto step = +[](void* raw, coop::work::Turn& turn) noexcept -> coop::work::AssistNext
    {
        auto* c = static_cast<BenchAssistCtx*>(raw);
        while (!turn.ShouldReturn())
        {
            size_t const b = c->cursor.fetch_add(c->claimGrain, std::memory_order_relaxed);
            if (b >= c->count)
            {
                return coop::work::AssistNext::Retire;
            }
            size_t const e = std::min(c->count, b + c->claimGrain);
            for (size_t i = b; i < e; ++i)
            {
                c->data[i] = c->data[i] * 1664525ULL + 1013904223ULL;
            }
        }
        return coop::work::AssistNext::Again;
    };

    coops[0]->SubmitSync([&](coop::Context* ctx)
    {
        std::array<coop::work::AssistSlot, 4> slots{};
        size_t const grain = std::max<size_t>(64, count / (kWorkers * 8));
        for (auto _ : state)
        {
            BenchAssistCtx ac{{0}, count, grain, data.data()};
            coop::work::AssistGroup group(
                grid,
                coop::work::Participants::Mask(0b1110),
                slots,
                step,
                &ac);
            for (unsigned s = 1; s < 4; ++s)
            {
                group.TryOffer(s, std::chrono::microseconds(25), coop::work::AssistWake::WakeIdle);
            }
            while (ac.cursor.load(std::memory_order_relaxed) < count)
            {
                coop::work::AssistReturnReason reason{};
                if (group.RunOwnerTurn(std::chrono::microseconds(25), &reason) ==
                    coop::work::AssistNext::Retire)
                {
                    break;
                }
                if (reason == coop::work::AssistReturnReason::ServicePressure)
                {
                    ctx->Yield(true);
                }
            }
            group.Join(ctx);
            benchmark::DoNotOptimize(data.data());
        }
    });

    for (int m = 0; m < kWorkers; ++m)
    {
        coops[m]->Shutdown();
    }
    threads.clear();
    coops.clear();
    state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(count));
}
BENCHMARK(BM_Grid_AssistGroup_FixedWidth)->Arg(256)->Arg(1024)->Arg(16384)->Arg(262144)->UseRealTime();

// Adaptive owner-prefix + conditional AssistGroup recruitment across a 4-cooperator Grid:
// runs a 256-element local prefix on the owner first using AssistTicksNow(), skipping scoreboard
// registration, cross-thread wakeups, and Join fences altogether when remaining predicted finish
// time falls below helper wake+join overhead.
//
static void BM_Grid_AssistGroup_AdaptivePrefix(benchmark::State& state)
{
    constexpr int kWorkers = 4;
    const size_t count = static_cast<size_t>(state.range(0));

    coop::work::Grid grid;
    grid.Init(kWorkers);
    std::vector<std::unique_ptr<coop::Cooperator>> coops(kWorkers);
    std::vector<std::unique_ptr<coop::Thread>> threads(kWorkers);
    for (int m = 0; m < kWorkers; ++m)
    {
        coops[m] = std::make_unique<coop::Cooperator>();
        threads[m] = std::make_unique<coop::Thread>(coops[m].get());
        grid.Join(coops[m].get());
    }
    for (int m = 0; m < kWorkers; ++m)
    {
        coops[m]->SubmitSync([](coop::Context*) {});
    }

    std::vector<uint64_t> data(count, 1);

    struct AdaptiveAssistCtx
    {
        std::atomic<size_t> cursor{0};
        size_t count = 0;
        size_t claimGrain = 256;
        uint64_t* data = nullptr;
    };

    auto step = +[](void* raw, coop::work::Turn& turn) noexcept -> coop::work::AssistNext
    {
        auto* c = static_cast<AdaptiveAssistCtx*>(raw);
        while (!turn.ShouldReturn())
        {
            size_t const b = c->cursor.fetch_add(c->claimGrain, std::memory_order_relaxed);
            if (b >= c->count)
            {
                return coop::work::AssistNext::Retire;
            }
            size_t const e = std::min(c->count, b + c->claimGrain);
            for (size_t i = b; i < e; ++i)
            {
                c->data[i] = c->data[i] * 1664525ULL + 1013904223ULL;
            }
        }
        return coop::work::AssistNext::Again;
    };

    uint64_t const recruitThresholdTicks =
        coop::work::AssistTicksFor(std::chrono::microseconds(18));

    coops[0]->SubmitSync([&](coop::Context* ctx)
    {
        std::array<coop::work::AssistSlot, 4> slots{};
        for (auto _ : state)
        {
            size_t const prefixEnd = std::min<size_t>(count, 256);
            uint64_t const t0 = coop::work::AssistTicksNow();
            for (size_t i = 0; i < prefixEnd; ++i)
            {
                data[i] = data[i] * 1664525ULL + 1013904223ULL;
            }
            uint64_t const prefixTicks = coop::work::AssistTicksNow() - t0;

            if (prefixEnd < count)
            {
                size_t const rem = count - prefixEnd;
                uint64_t const predictedRemTicks =
                    (prefixTicks * rem) / std::max<size_t>(1, prefixEnd);
                if (predictedRemTicks <= recruitThresholdTicks)
                {
                    for (size_t i = prefixEnd; i < count; ++i)
                    {
                        data[i] = data[i] * 1664525ULL + 1013904223ULL;
                    }
                }
                else
                {
                    size_t const grain = std::max<size_t>(256, rem / (kWorkers * 8));
                    AdaptiveAssistCtx ac{{prefixEnd}, count, grain, data.data()};
                    coop::work::AssistGroup group(
                        grid,
                        coop::work::Participants::Mask(0b1110),
                        slots,
                        step,
                        &ac);
                    for (unsigned s = 1; s < 4; ++s)
                    {
                        group.TryOffer(
                            s, std::chrono::microseconds(25), coop::work::AssistWake::WakeIdle);
                    }
                    while (ac.cursor.load(std::memory_order_relaxed) < count)
                    {
                        coop::work::AssistReturnReason reason{};
                        if (group.RunOwnerTurn(std::chrono::microseconds(25), &reason) ==
                            coop::work::AssistNext::Retire)
                        {
                            break;
                        }
                        if (reason == coop::work::AssistReturnReason::ServicePressure)
                        {
                            ctx->Yield(true);
                        }
                    }
                    group.Join(ctx);
                }
            }
            benchmark::DoNotOptimize(data.data());
        }
    });

    for (int m = 0; m < kWorkers; ++m)
    {
        coops[m]->Shutdown();
    }
    threads.clear();
    coops.clear();
    state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(count));
}
BENCHMARK(BM_Grid_AssistGroup_AdaptivePrefix)->Arg(256)->Arg(1024)->Arg(16384)->Arg(262144)->UseRealTime();

// Balanced placement + join of full stackful Context workers via work::ShedContext across a
// 4-cooperator Grid.
//
static void BM_Grid_ShedContext(benchmark::State& state)
{
    constexpr int kWorkers = 4;
    const size_t fanout = static_cast<size_t>(state.range(0));

    coop::work::Grid grid;
    grid.Init(kWorkers);
    std::vector<std::unique_ptr<coop::Cooperator>> coops(kWorkers);
    std::vector<std::unique_ptr<coop::Thread>> threads(kWorkers);
    for (int m = 0; m < kWorkers; ++m)
    {
        coops[m] = std::make_unique<coop::Cooperator>();
        threads[m] = std::make_unique<coop::Thread>(coops[m].get());
        grid.Join(coops[m].get());
    }
    for (int m = 0; m < kWorkers; ++m)
    {
        coops[m]->SubmitSync([](coop::Context*) {});
    }

    coops[0]->SubmitSync([&](coop::Context* ctx)
    {
        for (auto _ : state)
        {
            coop::CountdownLatch latch(static_cast<uint32_t>(fanout));
            for (size_t i = 0; i < fanout; ++i)
            {
                coop::work::ShedContext([&latch](coop::Context* w)
                {
                    benchmark::DoNotOptimize(w);
                    latch.Arrive();
                });
            }
            latch.Wait(ctx);
        }
    });

    for (int m = 0; m < kWorkers; ++m)
    {
        coops[m]->Shutdown();
    }
    threads.clear();
    coops.clear();
    state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(fanout));
}
BENCHMARK(BM_Grid_ShedContext)->Arg(4)->Arg(16)->UseRealTime();

// Zero-allocation stack-resident work::Ask cross-core round-trip over a 2-cooperator Grid.
//
static void BM_Grid_Ask_RoundTrip(benchmark::State& state)
{
    constexpr int kWorkers = 2;

    coop::work::Grid grid;
    grid.Init(kWorkers);
    std::vector<std::unique_ptr<coop::Cooperator>> coops(kWorkers);
    std::vector<std::unique_ptr<coop::Thread>> threads(kWorkers);
    for (int m = 0; m < kWorkers; ++m)
    {
        coops[m] = std::make_unique<coop::Cooperator>();
        threads[m] = std::make_unique<coop::Thread>(coops[m].get());
        grid.Join(coops[m].get());
    }
    for (int m = 0; m < kWorkers; ++m)
    {
        coops[m]->SubmitSync([](coop::Context*) {});
    }

    coops[0]->SubmitSync([&](coop::Context* ctx)
    {
        uint64_t seq = 1;
        for (auto _ : state)
        {
            uint64_t res = coop::work::Ask(ctx, grid, [seq]() noexcept -> uint64_t
            {
                return seq * 0x9E3779B97F4A7C15ULL + 1ULL;
            });
            benchmark::DoNotOptimize(res);
            ++seq;
        }
    });

    for (int m = 0; m < kWorkers; ++m)
    {
        coops[m]->Shutdown();
    }
    threads.clear();
    coops.clear();
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_Grid_Ask_RoundTrip)->UseRealTime();

// Zero-allocation stack-resident Task<Fn> fan-out + Await across a 4-cooperator Grid.
//
static void BM_Grid_Task_Fanout(benchmark::State& state)
{
    constexpr int kWorkers = 4;
    const size_t fanout = static_cast<size_t>(state.range(0));

    coop::work::Grid grid;
    grid.Init(kWorkers);
    std::vector<std::unique_ptr<coop::Cooperator>> coops(kWorkers);
    std::vector<std::unique_ptr<coop::Thread>> threads(kWorkers);
    for (int m = 0; m < kWorkers; ++m)
    {
        coops[m] = std::make_unique<coop::Cooperator>();
        threads[m] = std::make_unique<coop::Thread>(coops[m].get());
        grid.Join(coops[m].get());
    }
    for (int m = 0; m < kWorkers; ++m)
    {
        coops[m]->SubmitSync([](coop::Context*) {});
    }

    coops[0]->SubmitSync([&](coop::Context* ctx)
    {
        auto makeFn = [](uint64_t seed)
        {
            return [seed]() noexcept -> uint64_t
            {
                uint64_t z = seed + 0x9E3779B97F4A7C15ULL;
                z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
                return z ^ (z >> 27);
            };
        };
        using Fn = decltype(makeFn(0));

        std::array<coop::work::Task<Fn>, 16> tasks;
        assert(fanout <= tasks.size());

        uint64_t iter = 0;
        for (auto _ : state)
        {
            for (size_t i = 0; i < fanout; ++i)
            {
                tasks[i] = coop::work::DeferTask(grid, makeFn(iter + i));
            }
            coop::work::StartBatch(
                ctx, std::span<coop::work::Task<Fn>>(tasks.data(), fanout));

            uint64_t sum = 0;
            for (size_t i = 0; i < fanout; ++i)
            {
                sum += tasks[i].Await(ctx);
            }
            benchmark::DoNotOptimize(sum);
            ++iter;
        }
    });

    for (int m = 0; m < kWorkers; ++m)
    {
        coops[m]->Shutdown();
    }
    threads.clear();
    coops.clear();
    state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(fanout));
}
BENCHMARK(BM_Grid_Task_Fanout)->Arg(4)->Arg(16)->UseRealTime();

// Zero-allocation stack-resident OffloadBlocking throughput across a 4-thread BlockingPool
// (1 = single in-flight round-trip latency; 8 = 8 concurrent cooperative contexts offloading
// without stalling the origin Cooperator).
//
static void BM_BlockingPool_Offload(benchmark::State& state)
{
    const size_t concurrency = static_cast<size_t>(state.range(0));
    coop::work::BlockingPool pool(4, "coop-bm-bg");

    coop::Cooperator co;
    {
        coop::Thread thread(&co);
        co.SubmitSync([&](coop::Context* ctx)
        {
            if (concurrency <= 1)
            {
                uint64_t seq = 1;
                for (auto _ : state)
                {
                    uint64_t v = coop::work::OffloadBlocking(ctx, pool, [seq]() noexcept -> uint64_t
                    {
                        return seq ^ 0xA5A55A5AA5A55A5AULL;
                    });
                    benchmark::DoNotOptimize(v);
                    ++seq;
                }
                return;
            }

            // Persistent worker contexts synchronize on start/done Signals per round so fiber
            // spawn/teardown cost is excluded from the measured OffloadBlocking throughput.
            //
            std::atomic<bool> stop{false};
            coop::CountdownLatch workersReady(static_cast<uint32_t>(concurrency - 1));
            std::unique_ptr<coop::Coordinator[]> startGates(
                new coop::Coordinator[concurrency - 1]);
            coop::CountdownLatch roundDone(0);

            for (size_t w = 0; w < concurrency - 1; ++w)
            {
                startGates[w].TryAcquire(ctx);
            }

            coop::Group workers(ctx);
            for (size_t w = 0; w < concurrency - 1; ++w)
            {
                workers.Go([&, w](coop::Context* fiber)
                {
                    workersReady.Arrive();
                    uint64_t localSeq = static_cast<uint64_t>(w + 1);
                    for (;;)
                    {
                        startGates[w].Acquire(fiber);
                        if (stop.load(std::memory_order_relaxed))
                        {
                            break;
                        }
                        uint64_t v = coop::work::OffloadBlocking(
                            fiber, pool, [localSeq]() noexcept -> uint64_t
                            {
                                return localSeq * 0x9E3779B97F4A7C15ULL;
                            });
                        benchmark::DoNotOptimize(v);
                        ++localSeq;
                        roundDone.Arrive();
                    }
                });
            }
            workersReady.Wait(ctx);

            uint64_t mainSeq = 1000;
            for (auto _ : state)
            {
                roundDone.Reset(static_cast<uint32_t>(concurrency - 1));
                for (size_t w = 0; w < concurrency - 1; ++w)
                {
                    startGates[w].Release(ctx, /*schedule=*/false);
                }
                uint64_t v = coop::work::OffloadBlocking(
                    ctx, pool, [mainSeq]() noexcept -> uint64_t
                    {
                        return mainSeq * 0x9E3779B97F4A7C15ULL;
                    });
                benchmark::DoNotOptimize(v);
                ++mainSeq;
                roundDone.Wait(ctx);
            }

            stop.store(true, std::memory_order_relaxed);
            for (size_t w = 0; w < concurrency - 1; ++w)
            {
                startGates[w].Release(ctx, /*schedule=*/false);
            }
            workers.Wait();
        });
        co.Shutdown();
    }

    pool.Shutdown();
    state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(concurrency));
}
BENCHMARK(BM_BlockingPool_Offload)->Arg(1)->Arg(8)->UseRealTime();
