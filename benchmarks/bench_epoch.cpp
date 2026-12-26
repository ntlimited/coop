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
    coop::Cooperator cooperator;
    coop::Thread thread(&cooperator);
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

// ---------------------------------------------------------------------------
// BM_Epoch_ManagedPin_ActiveCount — Pin + Unpin with M background ManagedPins
// ---------------------------------------------------------------------------
//
// Exposes whether ManagedPin publication scales O(1) via Manager::m_managedPins pairing heap
// + DistinctPinCache regardless of M open session ManagedPins on the same cooperator.
//
static void BM_Epoch_ManagedPin_ActiveCount(benchmark::State& state)
{
    size_t const bgCount = static_cast<size_t>(state.range(0));

    RunWithParkedContexts(state, 0,
        [bgCount](coop::Context*, coop::epoch::Manager& mgr,
                  std::vector<coop::Context*> const&, benchmark::State& st)
    {
        std::vector<coop::epoch::ManagedPin> bg(bgCount);
        for (size_t i = 0; i < bgCount; ++i)
        {
            // Half share realistic session snapshot epochs, half have distinct epochs.
            //
            mgr.Pin(bg[i], coop::epoch::Epoch{100 + (i / 4)});
        }

        coop::epoch::ManagedPin active;
        coop::epoch::Epoch const hotEpoch{1000};
        int64_t iters = 0;
        for (auto _ : st)
        {
            mgr.Pin(active, hotEpoch);
            benchmark::DoNotOptimize(active.PinnedEpoch());
            mgr.Unpin(active);
            ++iters;
        }
        st.SetItemsProcessed(iters);

        for (size_t i = 0; i < bgCount; ++i)
        {
            mgr.Unpin(bg[i]);
        }
    });
}
BENCHMARK(BM_Epoch_ManagedPin_ActiveCount)->Arg(0)->Arg(8)->Arg(64)->Arg(256)->Arg(1024);

// ---------------------------------------------------------------------------
// BM_Epoch_PinUnpin_DistinctPins — Context Pin + Unpin across D distinct pins
// ---------------------------------------------------------------------------
//
// Axis 1: Writer hot-path cost as a function of D distinct active snapshot epochs on this
// cooperator (including PinFloor validation and seqlock publication).
//
static void BM_Epoch_PinUnpin_DistinctPins(benchmark::State& state)
{
    size_t const distinctBg = static_cast<size_t>(state.range(0));

    RunWithParkedContexts(state, 0,
        [distinctBg](coop::Context* ctx, coop::epoch::Manager& mgr,
                     std::vector<coop::Context*> const&, benchmark::State& st)
    {
        coop::epoch::PinFloor floor(coop::epoch::Epoch{10});
        mgr.SetPinFloor(&floor);

        std::vector<coop::epoch::ManagedPin> bg(distinctBg);
        for (size_t i = 0; i < distinctBg; ++i)
        {
            mgr.Pin(bg[i], coop::epoch::Epoch{100 + i * 10});
        }

        coop::epoch::Epoch const freshEpoch{5000};
        int64_t iters = 0;
        for (auto _ : st)
        {
            mgr.Pin(ctx, freshEpoch);
            benchmark::DoNotOptimize(ctx->GetCooperator()->GetEpochWatermark());
            mgr.Unpin(ctx);
            ++iters;
        }
        st.SetItemsProcessed(iters);

        for (size_t i = 0; i < distinctBg; ++i)
        {
            mgr.Unpin(bg[i]);
        }
        mgr.SetPinFloor(nullptr);
    });
}
BENCHMARK(BM_Epoch_PinUnpin_DistinctPins)->Arg(0)->Arg(1)->Arg(4)->Arg(16)->Arg(29)->Arg(64);

// ---------------------------------------------------------------------------
// BM_Epoch_AdvancePin_WithFloor — interval-GC AdvancePin with bound PinFloor
// ---------------------------------------------------------------------------
//
static void BM_Epoch_AdvancePin_WithFloor(benchmark::State& state)
{
    RunWithParkedContexts(state, 0,
        [](coop::Context* ctx, coop::epoch::Manager& mgr,
           std::vector<coop::Context*> const&, benchmark::State& st)
    {
        coop::epoch::PinFloor floor(coop::epoch::Epoch{1});
        mgr.SetPinFloor(&floor);
        uint64_t ep = 10;
        mgr.Pin(ctx, coop::epoch::Epoch{ep});

        int64_t iters = 0;
        for (auto _ : st)
        {
            ++ep;
            mgr.AdvancePin(ctx, coop::epoch::Epoch{ep});
            benchmark::DoNotOptimize(ctx->GetCooperator()->GetEpochWatermark());
            ++iters;
        }
        st.SetItemsProcessed(iters);

        mgr.Unpin(ctx);
        mgr.SetPinFloor(nullptr);
    });
}
BENCHMARK(BM_Epoch_AdvancePin_WithFloor);

// ---------------------------------------------------------------------------
// BM_Epoch_PinUnpin_DuplicateEpoch — Context Pin + Unpin at an already-held epoch
// ---------------------------------------------------------------------------
//
// When concurrent fibers share the current master snapshot epoch, DistinctPinCache increments
// refcount in place without writing the cross-core PublishedPinSlot seqlock line.
//
static void BM_Epoch_PinUnpin_DuplicateEpoch(benchmark::State& state)
{
    RunWithParkedContexts(state, 0,
        [](coop::Context* ctx, coop::epoch::Manager& mgr,
           std::vector<coop::Context*> const&, benchmark::State& st)
    {
        coop::epoch::ManagedPin peerHoldingSameSnapshot;
        coop::epoch::Epoch const sharedSnapshot{500};
        mgr.Pin(peerHoldingSameSnapshot, sharedSnapshot);

        int64_t iters = 0;
        for (auto _ : st)
        {
            mgr.Pin(ctx, sharedSnapshot);
            benchmark::DoNotOptimize(ctx->GetCooperator()->GetEpochWatermark());
            mgr.Unpin(ctx);
            ++iters;
        }
        st.SetItemsProcessed(iters);

        mgr.Unpin(peerHoldingSameSnapshot);
    });
}
BENCHMARK(BM_Epoch_PinUnpin_DuplicateEpoch);

// ---------------------------------------------------------------------------
// BM_Epoch_SafeEpoch_ChurningPeers — SafeEpoch() while N-1 peers churn Pin/Unpin
// ---------------------------------------------------------------------------
//
static void BM_Epoch_SafeEpoch_ChurningPeers(benchmark::State& state)
{
    size_t const totalCoops = static_cast<size_t>(state.range(0));
    size_t const peerCount = totalCoops > 0 ? totalCoops - 1 : 0;

    std::atomic<size_t> peersReady{0};
    std::atomic<bool> stopPeers{false};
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
            uint64_t ep = 100 + i * 16;
            peersReady.fetch_add(1, std::memory_order_release);
            while (!stopPeers.load(std::memory_order_relaxed))
            {
                peerMgr.Pin(ctx, coop::epoch::Epoch{ep});
                ++ep;
                peerMgr.Unpin(ctx);
            }
            ctx->GetCooperator()->Shutdown();
        });
    }

    while (peersReady.load(std::memory_order_acquire) < peerCount)
    {
        std::this_thread::yield();
    }

    RunWithParkedContexts(state, 0,
        [](coop::Context*, coop::epoch::Manager& mgr,
           std::vector<coop::Context*> const&, benchmark::State& st)
    {
        int64_t iters = 0;
        for (auto _ : st)
        {
            benchmark::DoNotOptimize(mgr.SafeEpoch());
            ++iters;
        }
        st.SetItemsProcessed(iters);
    });

    stopPeers.store(true, std::memory_order_release);
    peerThreads.clear();
    peerCoops.clear();
}
BENCHMARK(BM_Epoch_SafeEpoch_ChurningPeers)->Arg(1)->Arg(4)->Arg(16)->Arg(32);

// ---------------------------------------------------------------------------
// BM_Epoch_SnapshotAllPins_Idle & BM_Epoch_SnapshotAllPins_Churn
// ---------------------------------------------------------------------------
//
// Axis 2: Cross-core SnapshotAllApplicationPins(PinSet&) latency across C cooperators both idle
// (Shared cache lines) and under 100% concurrent Pin/Unpin churn (Modified remote lines).
//
static void RunSnapshotAllPinsBench(benchmark::State& state, bool churnPeers)
{
    size_t const totalCoops = static_cast<size_t>(state.range(0));
    size_t const peerCount = totalCoops > 0 ? totalCoops - 1 : 0;

    std::atomic<size_t> peersReady{0};
    std::atomic<bool> stopPeers{false};
    std::counting_semaphore<128> wakeIdlePeers{0};
    std::vector<std::unique_ptr<coop::Cooperator>> peerCoops;
    std::vector<std::unique_ptr<coop::Thread>> peerThreads;
    peerCoops.reserve(peerCount);
    peerThreads.reserve(peerCount);

    for (size_t i = 0; i < peerCount; ++i)
    {
        peerCoops.push_back(std::make_unique<coop::Cooperator>());
        peerThreads.push_back(std::make_unique<coop::Thread>(peerCoops.back().get()));
        peerCoops.back()->Submit([&, i, churnPeers](coop::Context* ctx)
        {
            auto& peerMgr = *coop::epoch::GetManager();
            coop::epoch::ManagedPin steadyPin;
            peerMgr.Pin(steadyPin, coop::epoch::Epoch{50 + i * 10});
            peersReady.fetch_add(1, std::memory_order_release);

            if (churnPeers)
            {
                uint64_t ep = 10000 + i * 32;
                while (!stopPeers.load(std::memory_order_relaxed))
                {
                    peerMgr.Pin(ctx, coop::epoch::Epoch{ep});
                    ++ep;
                    peerMgr.Unpin(ctx);
                }
            }
            else
            {
                wakeIdlePeers.acquire();
            }

            peerMgr.Unpin(steadyPin);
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
        mgr.Pin(ctx, coop::epoch::Epoch{25});
        coop::epoch::PinSet reusable;

        int64_t iters = 0;
        for (auto _ : st)
        {
            mgr.SnapshotAllApplicationPins(reusable);
            benchmark::DoNotOptimize(reusable.Size());
            benchmark::DoNotOptimize(reusable.Data());
            ++iters;
        }
        st.SetItemsProcessed(iters);

        mgr.Unpin(ctx);
    });

    stopPeers.store(true, std::memory_order_release);
    if (!churnPeers)
    {
        for (size_t i = 0; i < peerCount; ++i)
        {
            wakeIdlePeers.release();
        }
    }
    peerThreads.clear();
    peerCoops.clear();
}

static void BM_Epoch_SnapshotAllPins_Idle(benchmark::State& state)
{
    RunSnapshotAllPinsBench(state, /*churnPeers=*/false);
}
BENCHMARK(BM_Epoch_SnapshotAllPins_Idle)->Arg(1)->Arg(4)->Arg(16)->Arg(32);

static void BM_Epoch_SnapshotAllPins_Churn(benchmark::State& state)
{
    RunSnapshotAllPinsBench(state, /*churnPeers=*/true);
}
BENCHMARK(BM_Epoch_SnapshotAllPins_Churn)->Arg(1)->Arg(4)->Arg(16)->Arg(32);

// ---------------------------------------------------------------------------
// BM_Epoch_PinSet_AnyIn — Axis 3: Per-version [birth, death) query latency
// ---------------------------------------------------------------------------
//
static void BM_Epoch_PinSet_AnyIn_LoneAncientReader(benchmark::State& state)
{
    RunWithParkedContexts(state, 0,
        [](coop::Context* ctx, coop::epoch::Manager& mgr,
           std::vector<coop::Context*> const&, benchmark::State& st)
    {
        mgr.Pin(ctx, coop::epoch::Epoch{5});
        coop::epoch::PinSet const snap = mgr.SnapshotAllApplicationPins();

        uint64_t v = 100;
        int64_t iters = 0;
        for (auto _ : st)
        {
            // Every hot-row dead version [v, v+1) lies strictly above the lone ancient snapshot 5.
            //
            bool const pinned = snap.AnyIn(coop::epoch::Epoch{v}, coop::epoch::Epoch{v + 1});
            benchmark::DoNotOptimize(pinned);
            v = (v + 1) & 0xFFFFu;
            v += 16;
            ++iters;
        }
        st.SetItemsProcessed(iters);
        mgr.Unpin(ctx);
    });
}
BENCHMARK(BM_Epoch_PinSet_AnyIn_LoneAncientReader);

static void BM_Epoch_PinSet_AnyIn_Interior(benchmark::State& state)
{
    size_t const pinCount = static_cast<size_t>(state.range(0));

    RunWithParkedContexts(state, 0,
        [pinCount](coop::Context*, coop::epoch::Manager& mgr,
                   std::vector<coop::Context*> const&, benchmark::State& st)
    {
        // Populate up to 29 pins per cooperator across transient peer cooperators when pinCount > 29
        // so the resulting PinSet holds `pinCount` exact sorted epochs without truncation.
        //
        size_t const neededCoops = (pinCount + 28) / 29;
        std::atomic<size_t> ready{0};
        std::counting_semaphore<64> stop{0};
        std::vector<std::unique_ptr<coop::Cooperator>> peers;
        std::vector<std::unique_ptr<coop::Thread>> threads;

        for (size_t c = 0; c < neededCoops; ++c)
        {
            peers.push_back(std::make_unique<coop::Cooperator>());
            threads.push_back(std::make_unique<coop::Thread>(peers.back().get()));
            peers.back()->Submit([&, c](coop::Context* peerCtx)
            {
                auto& peerMgr = *coop::epoch::GetManager();
                size_t const base = c * 29;
                size_t const count = std::min<size_t>(29, pinCount - base);
                std::vector<coop::epoch::ManagedPin> pins(count);
                for (size_t k = 0; k < count; ++k)
                {
                    peerMgr.Pin(pins[k], coop::epoch::Epoch{100 + (base + k) * 16});
                }
                ready.fetch_add(1, std::memory_order_release);
                stop.acquire();
                for (size_t k = 0; k < count; ++k)
                {
                    peerMgr.Unpin(pins[k]);
                }
                peerCtx->GetCooperator()->Shutdown();
            });
        }

        while (ready.load(std::memory_order_acquire) < neededCoops)
        {
            std::this_thread::yield();
        }

        coop::epoch::PinSet const snap = mgr.SnapshotAllApplicationPins();
        uint64_t const span = static_cast<uint64_t>(pinCount * 16);
        uint64_t cursor = 0;

        int64_t iters = 0;
        for (auto _ : st)
        {
            // Probe interior gaps and straddles across the entire [100, 100 + span) range.
            //
            uint64_t const birth = 102 + (cursor % (span > 16 ? span - 8 : 8));
            bool const pinned = snap.AnyIn(
                coop::epoch::Epoch{birth}, coop::epoch::Epoch{birth + 6});
            benchmark::DoNotOptimize(pinned);
            cursor += 37;
            ++iters;
        }
        st.SetItemsProcessed(iters);

        for (size_t c = 0; c < neededCoops; ++c)
        {
            stop.release();
        }
        threads.clear();
        peers.clear();
    });
}
BENCHMARK(BM_Epoch_PinSet_AnyIn_Interior)->Arg(1)->Arg(8)->Arg(32)->Arg(128)->Arg(512);

