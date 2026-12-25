#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <semaphore>
#include <thread>
#include <vector>

#include <benchmark/benchmark.h>

#include "coop/chan/watch.h"
#include "coop/context.h"
#include "coop/cooperator.h"
#include "coop/coordinator.h"
#include "coop/self.h"
#include "coop/single_flight.h"
#include "coop/thread.h"

namespace
{

struct WatchSfBenchArgs
{
    benchmark::State*                                      m_state;
    std::function<void(coop::Context*, benchmark::State&)>* m_fn;
};

static void RunInBenchCooperator(
    benchmark::State& state,
    std::function<void(coop::Context*, benchmark::State&)> fn)
{
    coop::Cooperator cooperator;
    coop::Thread thread(&cooperator);

    WatchSfBenchArgs args{&state, &fn};
    cooperator.Submit([](coop::Context* ctx, void* arg)
    {
        auto* a = static_cast<WatchSfBenchArgs*>(arg);
        (*a->m_fn)(ctx, *a->m_state);
        ctx->GetCooperator()->Shutdown();
    }, &args);
}

struct WatchBenchSnapshot
{
    uint64_t epoch{1};
    uint64_t weightA{42};
    uint64_t weightB{58};
    uint64_t limit{1000};
};

// Simulated compute + cooperative IO yield cost of a cache-miss backend lookup.
//
[[gnu::noinline]] static uint64_t SimulateBackendLookup(coop::Context* ctx, uint64_t key) noexcept
{
    ctx->Yield(true);
    uint64_t acc = key ^ 0x9e3779b97f4a7c15ULL;
    for (int i = 0; i < 64; ++i)
    {
        acc = (acc ^ (acc >> 30)) * 0xbf58476d1ce4e5b9ULL;
        acc = (acc ^ (acc >> 27)) * 0x94d049bb133111ebULL;
    }
    return acc ^ (acc >> 31);
}

} // end anonymous namespace

// ---------------------------------------------------------------------------
// BM_Watch_Read_Rcu: single-core & 4-core concurrent readers during Publish
// ---------------------------------------------------------------------------
//
// Range argument = total concurrent reader cooperators (1 = quiet single-core reader;
// 4 = 4 concurrent reader cooperators with a background publisher periodically swapping snapshots).
//
static void BM_Watch_Read_Rcu(benchmark::State& state)
{
    int const numReaders = static_cast<int>(state.range(0));

    if (numReaders <= 1)
    {
        RunInBenchCooperator(state, [](coop::Context*, benchmark::State& st)
        {
            coop::chan::Watch<WatchBenchSnapshot> watch(WatchBenchSnapshot{});
            uint64_t sum = 0;
            int64_t iters = 0;

            for (auto _ : st)
            {
                watch.Read([&](WatchBenchSnapshot const& snap)
                {
                    sum += snap.weightA + snap.weightB;
                });
                benchmark::DoNotOptimize(sum);
                ++iters;
            }
            st.SetItemsProcessed(iters);
        });
        return;
    }

    coop::chan::Watch<WatchBenchSnapshot> watch(WatchBenchSnapshot{});
    std::atomic<bool> stopPeers{false};

    int const peerCount = numReaders - 1;
    std::vector<std::unique_ptr<coop::Cooperator>> peerCoops;
    std::vector<std::unique_ptr<coop::Thread>> peerThreads;
    peerCoops.reserve(static_cast<size_t>(peerCount));
    peerThreads.reserve(static_cast<size_t>(peerCount));

    std::binary_semaphore peersReady{0};
    for (int i = 0; i < peerCount; ++i)
    {
        peerCoops.push_back(std::make_unique<coop::Cooperator>());
        peerThreads.push_back(std::make_unique<coop::Thread>(peerCoops.back().get()));
        peerCoops.back()->Submit([&](coop::Context* peerCtx)
        {
            peersReady.release();
            uint64_t localSum = 0;
            while (!stopPeers.load(std::memory_order_relaxed))
            {
                for (int b = 0; b < 256; ++b)
                {
                    watch.Read([&](WatchBenchSnapshot const& snap)
                    {
                        localSum += snap.weightA;
                    });
                }
                benchmark::DoNotOptimize(localSum);
                peerCtx->Yield(true);
            }
            peerCtx->GetCooperator()->Shutdown();
        });
    }

    for (int i = 0; i < peerCount; ++i)
    {
        peersReady.acquire();
    }

    // Background writer periodically publishes fresh RCU snapshots across all 4 reader cores.
    //
    std::thread bgWriter([&]
    {
        uint64_t gen = 2;
        while (!stopPeers.load(std::memory_order_relaxed))
        {
            watch.Publish(WatchBenchSnapshot{gen, gen + 10, gen + 20, 1000});
            ++gen;
            std::this_thread::sleep_for(std::chrono::microseconds(250));
        }
    });

    RunInBenchCooperator(state, [&](coop::Context* ctx, benchmark::State& st)
    {
        uint64_t sum = 0;
        int64_t iters = 0;

        for (auto _ : st)
        {
            watch.Read([&](WatchBenchSnapshot const& snap)
            {
                sum += snap.weightA + snap.weightB;
            });
            benchmark::DoNotOptimize(sum);
            ++iters;
            if ((iters & 4095) == 0) [[unlikely]]
            {
                ctx->Yield(true);
            }
        }
        st.SetItemsProcessed(iters);
    });

    stopPeers.store(true, std::memory_order_release);
    bgWriter.join();
    peerThreads.clear();
    peerCoops.clear();
}
BENCHMARK(BM_Watch_Read_Rcu)->Arg(1)->Arg(4);

// ---------------------------------------------------------------------------
// BM_SingleFlight_Uncontended
// ---------------------------------------------------------------------------
//
// Measures the warm steady-state single-caller fast path (open-addressed lookup + stack FlightNode
// + backward-shift erase, zero heap allocations, zero atomics).
//
static void BM_SingleFlight_Uncontended(benchmark::State& state)
{
    RunInBenchCooperator(state, [](coop::Context* ctx, benchmark::State& st)
    {
        coop::SingleFlight<uint64_t, uint64_t> sf(ctx->GetCooperator(), 16);
        (void)sf.Do(ctx, 42ULL, [] { return uint64_t{1}; });

        uint64_t acc = 0;
        int64_t iters = 0;
        for (auto _ : st)
        {
            auto res = sf.Do(ctx, 42ULL, [&]() noexcept -> uint64_t
            {
                return static_cast<uint64_t>(iters) + 1ULL;
            });
            acc += *res;
            benchmark::DoNotOptimize(acc);
            ++iters;
        }
        st.SetItemsProcessed(iters);
    });
}
BENCHMARK(BM_SingleFlight_Uncontended);

// ---------------------------------------------------------------------------
// BM_SingleFlight_Coalesce/{1,8,64} vs BM_SingleFlight_Uncoalesced_Baseline
// ---------------------------------------------------------------------------
//
// M concurrent contexts request the same hot key across a yield-bounded backend lookup.
// SingleFlight collapses each M-caller wave into 1 lookup while followers park stack-resident
// FlightNodes with zero heap allocation.
//
static void BM_SingleFlight_Coalesce(benchmark::State& state)
{
    size_t const numCallers = static_cast<size_t>(state.range(0));

    RunInBenchCooperator(state, [numCallers](coop::Context* ctx, benchmark::State& st)
    {
        coop::SingleFlight<uint64_t, uint64_t> sf(ctx->GetCooperator(), 16);
        uint64_t completedRequests = 0;
        uint64_t backendCalls = 0;
        bool running = false;
        bool stop = false;

        coop::Coordinator peersDone(ctx);
        size_t activePeers = numCallers - 1;

        auto lookupFn = [&](coop::Context* lc) -> uint64_t
        {
            ++backendCalls;
            return SimulateBackendLookup(lc, 0xfeedbeefULL);
        };

        for (size_t i = 0; i < numCallers - 1; ++i)
        {
            ctx->GetCooperator()->Spawn([&](coop::Context* peer)
            {
                while (!running)
                {
                    peer->Yield(true);
                }
                while (!stop)
                {
                    auto r = sf.Do(peer, 0xfeedbeefULL, lookupFn);
                    benchmark::DoNotOptimize(*r);
                    ++completedRequests;
                }
                if (--activePeers == 0)
                {
                    peersDone.Release(peer, false);
                }
            });
        }

        ctx->Yield(true);
        running = true;

        for (auto _ : st)
        {
            auto r = sf.Do(ctx, 0xfeedbeefULL, lookupFn);
            benchmark::DoNotOptimize(*r);
            ++completedRequests;
        }

        stop = true;
        if (numCallers > 1)
        {
            peersDone.Acquire(ctx);
            peersDone.Release(ctx, false);
        }
        ctx->JoinChildren();

        st.SetItemsProcessed(static_cast<int64_t>(completedRequests));
        if (backendCalls > 0)
        {
            st.counters["coalesce_factor"] =
                static_cast<double>(completedRequests) / static_cast<double>(backendCalls);
        }
    });
}
BENCHMARK(BM_SingleFlight_Coalesce)->Arg(1)->Arg(8)->Arg(64);

static void BM_SingleFlight_Uncoalesced_Baseline(benchmark::State& state)
{
    size_t const numCallers = static_cast<size_t>(state.range(0));

    RunInBenchCooperator(state, [numCallers](coop::Context* ctx, benchmark::State& st)
    {
        uint64_t completedRequests = 0;
        uint64_t backendCalls = 0;
        bool running = false;
        bool stop = false;

        coop::Coordinator peersDone(ctx);
        size_t activePeers = numCallers - 1;

        for (size_t i = 0; i < numCallers - 1; ++i)
        {
            ctx->GetCooperator()->Spawn([&](coop::Context* peer)
            {
                while (!running)
                {
                    peer->Yield(true);
                }
                while (!stop)
                {
                    ++backendCalls;
                    uint64_t v = SimulateBackendLookup(peer, 0xfeedbeefULL);
                    benchmark::DoNotOptimize(v);
                    ++completedRequests;
                }
                if (--activePeers == 0)
                {
                    peersDone.Release(peer, false);
                }
            });
        }

        ctx->Yield(true);
        running = true;

        for (auto _ : st)
        {
            ++backendCalls;
            uint64_t v = SimulateBackendLookup(ctx, 0xfeedbeefULL);
            benchmark::DoNotOptimize(v);
            ++completedRequests;
        }

        stop = true;
        if (numCallers > 1)
        {
            peersDone.Acquire(ctx);
            peersDone.Release(ctx, false);
        }
        ctx->JoinChildren();

        st.SetItemsProcessed(static_cast<int64_t>(completedRequests));
        if (backendCalls > 0)
        {
            st.counters["coalesce_factor"] =
                static_cast<double>(completedRequests) / static_cast<double>(backendCalls);
        }
    });
}
BENCHMARK(BM_SingleFlight_Uncoalesced_Baseline)->Arg(1)->Arg(8)->Arg(64);
