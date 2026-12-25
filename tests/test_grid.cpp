#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <thread>
#include <unistd.h>
#include <vector>

#include <gtest/gtest.h>

#include "coop/chan/channel.h"
#include "coop/context.h"
#include "coop/countdown_latch.h"
#include "coop/group.h"
#include "coop/io/descriptor.h"
#include "coop/io/handle.h"
#include "coop/io/read.h"
#include "coop/io/timeout.h"
#include "coop/io/uring.h"
#include "coop/io/write.h"
#include "coop/self.h"
#include "coop/thread.h"
#include "coop/time/sleep.h"
#include "coop/work/grid.h"
#include "coop/work/parallel.h"
#include "test_helpers.h"

using namespace coop;
using Clock = std::chrono::steady_clock;

namespace
{
struct ThrowingErg : work::Erg
{
    std::atomic<int>& destroyed;
    explicit ThrowingErg(std::atomic<int>& count) : destroyed(count) {}
    ~ThrowingErg() override { ++destroyed; }
    void Run() override { throw std::runtime_error("erg failed"); }
};
}

TEST(RuntimeExceptionTest, RunErgFailureReleasesOnlyOwnedStorage)
{
    std::atomic<int> destroyed{0};
    EXPECT_THROW(work::RunErg(new ThrowingErg(destroyed)), std::runtime_error);
    EXPECT_EQ(destroyed.load(), 1);
    {
        ThrowingErg borrowed(destroyed);
        borrowed.m_stealerOwned = false;
        EXPECT_THROW(work::RunErg(&borrowed), std::runtime_error);
        EXPECT_EQ(destroyed.load(), 1);
    }
    EXPECT_EQ(destroyed.load(), 2);
}

TEST(RuntimeExceptionDeathTest, GridFailureReleasesErgAndKeepsStealerRunning)
{
    EXPECT_EXIT(([]
    {
        alarm(5);
        std::atomic<int> destroyed{0};
        std::atomic<bool> laterRan{false};
        work::Grid grid;
        grid.Init(1);
        Cooperator target;
        {
            Thread thread(&target);
            grid.Join(&target);
            EXPECT_TRUE(target.SubmitSync([&](Context*)
            {
                auto* failed = new ThrowingErg(destroyed);
                if (!Shed(failed))
                {
                    delete failed;
                    ADD_FAILURE() << "grid rejected the first item";
                }
                Shed([&] { laterRan.store(true, std::memory_order_release); });
            }));
            auto const until = Clock::now() + std::chrono::seconds(2);
            while (!laterRan.load(std::memory_order_acquire) && Clock::now() < until)
                std::this_thread::yield();
            EXPECT_TRUE(laterRan.load(std::memory_order_acquire));
            EXPECT_EQ(destroyed.load(), 1);
            target.Shutdown();
        }
        _exit(::testing::Test::HasFailure() ? 1 : 0);
    }()), testing::ExitedWithCode(0), "");
}

static inline uint64_t NowNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}
static inline void BusyFor(uint64_t ns)
{
    if (!ns) return;
    const uint64_t s = NowNs();
    volatile uint64_t x = 0;
    while (NowNs() - s < ns) for (int i = 0; i < 64; i++) x = x + (uint64_t)i;
    (void)x;
}

// Clustered shed (all Ergs shed from one cooperator -> land on one shard) must be drained by the
// whole grid via stealing: every Erg runs exactly once, and more than one cooperator participates.
//
TEST(GridTest, ShedBalancesAcrossCooperators)
{
    const int M = 4, N = 600;
    std::vector<Cooperator*> coops(M);
    std::vector<Thread*> threads(M);
    for (int m = 0; m < M; m++) { coops[m] = new Cooperator(); threads[m] = new Thread(coops[m]); }

    work::Grid grid;
    grid.Init(M);
    for (int m = 0; m < M; m++) grid.Join(coops[m]);

    // Join posts setup asynchronously. Let every owner start its stealer before the finite
    // burst, so inherited affinity and thread startup order cannot hide work from its peers.
    //
    for (int m = 0; m < M; m++)
        EXPECT_TRUE(coops[m]->SubmitSync([](Context*) {}));

    EXPECT_EQ(grid.Pulls(), 0u);
    const auto initialMaxIdleRun = grid.MaxIdleRun();
    const auto initialParks = grid.Parks();
    EXPECT_GT(initialMaxIdleRun, 0u);
    EXPECT_GE(initialParks, static_cast<uint64_t>(M));

    std::atomic<int> remaining{N};
    std::vector<std::atomic<int>> ranOn(M);
    for (int m = 0; m < M; m++) ranOn[m].store(0, std::memory_order_relaxed);

    // Shed all N from cooperator 0; they cluster on shard 0 and must be stolen to balance.
    //
    coops[0]->Submit([&](Context*)
    {
        for (int i = 0; i < N; i++)
        {
            Shed([&]
            {
                BusyFor(5000);                               // heavy enough to force stealing
                Cooperator* me = GetCooperator();
                for (int m = 0; m < M; m++)
                    if (coops[m] == me) { ranOn[m].fetch_add(1, std::memory_order_relaxed); break; }
                remaining.fetch_sub(1, std::memory_order_acq_rel);
            });
        }
    });

    for (int spins = 0; remaining.load(std::memory_order_acquire) > 0 && spins < 200000; spins++)
        std::this_thread::sleep_for(std::chrono::microseconds(100));

    for (int m = 0; m < M; m++) coops[m]->Shutdown();
    for (int m = 0; m < M; m++) { delete threads[m]; delete coops[m]; }

    int total = 0, used = 0;
    for (int m = 0; m < M; m++) { int r = ranOn[m].load(std::memory_order_relaxed); total += r; if (r > 0) used++; }
    EXPECT_EQ(total, N) << "every shed Erg must run exactly once";
    EXPECT_GT(used, 1)  << "work-stealing must spread clustered Ergs across more than one cooperator";
    EXPECT_EQ(grid.Pulls(), static_cast<uint64_t>(N));
    EXPECT_GE(grid.Parks(), initialParks);
    EXPECT_GE(grid.MaxIdleRun(), initialMaxIdleRun);
    EXPECT_LE(grid.MaxIdleRun(), grid.Parks());
}

// A caller-owned Erg (m_stealerOwned=false) shed via Shed(Erg*) -- the zero-allocation companion to
// Shed(fn) -- must be run by the grid and NOT freed by the stealer: the caller keeps ownership so a
// stable pipeline can re-shed the same object. We verify both the run and the no-free: the Erg sets
// a sentinel during Run, and after shutdown the caller still reads its state (a freed object would
// trip the debug guard pages). All Ergs are stack-resident in the test frame; none are allocated per
// shed.
//
TEST(GridTest, ShedReusableErgNotFreed)
{
    struct OwnedErg final : work::Erg
    {
        std::atomic<int> runs{0};
        OwnedErg() { m_stealerOwned = false; }
        void Run() final { runs.fetch_add(1, std::memory_order_relaxed); }
    };

    const int M = 4, N = 400;
    std::vector<Cooperator*> coops(M);
    std::vector<Thread*> threads(M);
    for (int m = 0; m < M; m++) { coops[m] = new Cooperator(); threads[m] = new Thread(coops[m]); }

    work::Grid grid;
    grid.Init(M);
    for (int m = 0; m < M; m++) grid.Join(coops[m]);

    std::vector<OwnedErg> ergs(N);
    std::atomic<int> remaining{N};

    coops[0]->Submit([&](Context*)
    {
        for (int i = 0; i < N; i++)
        {
            // Shed our own long-lived Erg; the stealer runs it without freeing it.
            //
            bool ok = Shed(&ergs[i]);
            EXPECT_TRUE(ok) << "Shed(Erg*) must accept a caller-owned Erg on a participating cooperator";
            (void)ok;
        }
    });

    // Drain: each Erg runs exactly once; count completions by polling the per-Erg sentinel.
    //
    for (int spins = 0; spins < 200000; spins++)
    {
        int done = 0;
        for (int i = 0; i < N; i++) if (ergs[i].runs.load(std::memory_order_relaxed) > 0) done++;
        if (done == N) break;
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }

    for (int m = 0; m < M; m++) coops[m]->Shutdown();
    for (int m = 0; m < M; m++) { delete threads[m]; delete coops[m]; }

    // The caller still owns every Erg (not freed by the stealer) and each ran exactly once.
    //
    for (int i = 0; i < N; i++)
        EXPECT_EQ(ergs[i].runs.load(std::memory_order_relaxed), 1)
            << "caller-owned Erg " << i << " must run exactly once and survive (not be freed)";
}

// A burst larger than the bounded shard must execute every closure and release every capture.
// With a single cooperator, nothing can drain the shard until the producer yields.
//
TEST(GridTest, ClosureOverflowRunsInlineAndReleasesCaptures)
{
    constexpr int N = 9000; // exceeds the shard's 8192 slots
    std::vector<int> runs(N, 0);
    auto lifetime = std::make_shared<int>(0);
    int completed = 0;
    work::Grid grid;
    grid.Init(1);
    Cooperator co;
    {
        Thread thread(&co);
        grid.Join(&co);
        ASSERT_TRUE(co.Submit([&](Context* ctx)
        {
            for (int i = 0; i < N; ++i)
            {
                Shed([&, i, keep = lifetime]
                {
#ifndef NDEBUG
                    EXPECT_TRUE(coop::detail::InThunk());
#endif
                    ++runs[i];
                    ++completed;
                });
            }
            EXPECT_GT(completed, 0) << "overflow must run on the producer before it yields";
#ifndef NDEBUG
            EXPECT_FALSE(coop::detail::InThunk()) << "inline execution must restore thunk scope";
#endif
            const auto deadline = Clock::now() + std::chrono::seconds(2);
            while (completed < N && Clock::now() < deadline)
            {
                ctx->Yield(true);
            }
            co.Shutdown();
        }));
    }
    EXPECT_EQ(completed, N);
    EXPECT_EQ(runs, std::vector<int>(N, 1)) << "each closure must run exactly once";
    EXPECT_EQ(lifetime.use_count(), 1) << "no closure captures may leak on overflow";
}

class GridFairnessTest : public ::testing::TestWithParam<bool> {};

// A producer that has already yielded can stay in rotation with the stealer.
// Check the park count so a second local doorbell cannot hide a premature park.
//
TEST_P(GridFairnessTest, YieldingProducerGetsAnotherScanBeforePark)
{
    work::Grid grid;
    grid.Init(1, std::chrono::hours(1), std::chrono::hours(1));
    auto config = s_defaultCooperatorConfiguration;
    config.directYield = GetParam();
    config.timerMode = TimerMode::UserspaceQueue;
    Cooperator co(config);
    Thread thread(&co);
    grid.Join(&co);
    EXPECT_TRUE(co.SubmitSync([&](Context* ctx)
    {
        // Waking a lone completion waiter should still let the stealer park.
        //
        Coordinator done;
        done.TryAcquire(ctx);
        const auto initial = grid.Parks();
        Shed([&] { done.Release(Self(), false); });
        done.Acquire(ctx);
        EXPECT_EQ(grid.Parks(), initial + 1);

        ctx->Yield(true);
        const auto parks = grid.Parks();
        Shed([] {});
        ctx->Yield(true);
        EXPECT_EQ(grid.Pulls(), 2u);
        EXPECT_EQ(grid.Parks(), parks);
    }));
    co.Shutdown();
}

// Keep a single shard continuously runnable by re-shedding its one Erg. The load stops on its
// finite run budget so a missing yield fails assertions instead of hanging the test process.
//
TEST_P(GridFairnessTest, SaturatedShardServicesContextsChannelsAndCqes)
{
    struct Load final : work::Erg
    {
        bool started = false;
        bool active = true;
        uint64_t startNs = 0;
        int runs = 0;
        Load() { m_stealerOwned = false; }
        void Run() final
        {
            if (!started)
            {
                started = true;
                startNs = NowNs();
            }
            ++runs;
            BusyFor(20000);
            if (runs >= 5000) // about 100ms of compute, with a nonempty shard until the final Run
            {
                active = false;
                return;
            }
            EXPECT_TRUE(Shed(this)); // no member accesses after publishing to the deque
        }
    } load;

    work::Grid grid;
    grid.Init(1);
    CooperatorConfiguration config = s_defaultCooperatorConfiguration;
    config.directYield = GetParam();
    Cooperator co(config);
    {
        Thread thread(&co);
        grid.Join(&co);
        ASSERT_TRUE(co.Submit([&](Context* ctx)
        {
            int buffer[1];
            chan::Channel<int> channel(ctx, buffer, 1);
            Group peers(ctx);
            int yields = 0, messages = 0, cqes = 0;
            uint64_t firstYieldUs = 0, firstChannelUs = 0, firstCqeUs = 0;
            EXPECT_TRUE(peers.Go([&](Context* peer)
            {
                while (!load.started) peer->Yield(true);
                for (int i = 0; i < 16; ++i)
                {
                    // A slow peer must not prevent subsequent service of the other contexts.
                    //
                    if (i == 0) BusyFor(2000000);
                    if (load.active)
                    {
                        if (++yields == 1) firstYieldUs = (NowNs() - load.startNs) / 1000;
                    }
                    peer->Yield(true);
                }
            }));
            EXPECT_TRUE(peers.Go([&](Context* peer)
            {
                while (!load.started) peer->Yield(true);
                for (int i = 0; i < 8; ++i)
                {
                    // An explicit io_uring timeout proves CQE reaping as well as context service.
                    //
                    Coordinator completion;
                    io::Handle timer(peer, GetUring(), &completion);
                    EXPECT_TRUE(io::Timeout(timer, std::chrono::milliseconds(1)));
                    EXPECT_EQ(timer.Wait(), -ETIME);
                    if (load.active)
                    {
                        if (++cqes == 1) firstCqeUs = (NowNs() - load.startNs) / 1000;
                    }
                }
            }));
            EXPECT_TRUE(peers.Go([&](Context* peer)
            {
                while (!load.started) peer->Yield(true);
                for (int i = 0; i < 16; ++i) EXPECT_TRUE(channel.Send(i));
            }));
            EXPECT_TRUE(peers.Go([&](Context* peer)
            {
                while (!load.started) peer->Yield(true);
                for (int i = 0; i < 16; ++i)
                {
                    int value = -1;
                    EXPECT_TRUE(channel.Recv(value));
                    EXPECT_EQ(value, i);
                    if (load.active)
                    {
                        if (++messages == 1) firstChannelUs = (NowNs() - load.startNs) / 1000;
                    }
                }
            }));
            EXPECT_TRUE(Shed(&load));
            while (load.active) ctx->Yield(true);
            EXPECT_TRUE(peers.Wait());
            EXPECT_GT(load.runs, 1);
            EXPECT_EQ(yields, 16) << "runnable contexts must run before the shed load ends";
            EXPECT_EQ(messages, 16) << "channel peers must exchange data while the shard stays busy";
            EXPECT_EQ(cqes, 8) << "io_uring completions must be reaped under sustained shed load";
            RecordProperty("first_context_us", static_cast<int>(firstYieldUs));
            RecordProperty("first_channel_us", static_cast<int>(firstChannelUs));
            RecordProperty("first_cqe_us", static_cast<int>(firstCqeUs));
            co.Shutdown();
        }));
    }
}

// With no runnable peer, stealer yields reach ReapOnly until the scheduler's batch ends.
// Queue the SQE inside the load so no setup poll can submit it; only the stealer's explicit
// Poll bounds submission and completion service to its quantum rather than a whole resume batch.
//
TEST_P(GridFairnessTest, LoneStealerServicesDeferredSqeWithinQuantumBound)
{
    struct Load final : work::Erg
    {
        io::Handle& op;
        Coordinator& completion;
        Coordinator& finished;
        int runs = 0;
        Clock::time_point submitted;
        Clock::time_point completed;
        Clock::duration longestRun{};

        Load(io::Handle& op, Coordinator& completion, Coordinator& finished)
            : op(op), completion(completion), finished(finished)
        {
            m_stealerOwned = false;
        }

        void Run() final
        {
            const auto start = Clock::now();
            EXPECT_EQ(GetCooperator()->YieldedCount(), 0u)
                << "only the stealer may be runnable during the saturated load";
            if (++runs == 1)
            {
                auto* sqe = GetUring()->GetSqe();
                EXPECT_NE(sqe, nullptr);
                if (!sqe)
                {
                    finished.Release(Self(), false);
                    return;
                }
                io_uring_prep_nop(sqe);
                submitted = Clock::now();
                op.Submit(sqe);
                EXPECT_TRUE(GetUring()->HasPendingSubmissions());
            }
            if (completed == Clock::time_point{} && !completion.IsHeld())
            {
                completed = Clock::now();
                EXPECT_EQ(op.Result(), 0);
            }
            constexpr auto morsel = work::detail::kStealerRunQuantum / 4;
            BusyFor(std::chrono::duration_cast<std::chrono::nanoseconds>(morsel).count());
            if (completed == Clock::time_point{})
            {
                longestRun = std::max(longestRun, Clock::now() - start);
            }
            if (runs < 128)
            {
                EXPECT_TRUE(Shed(this));
                return;
            }
            finished.Release(Self(), false);
        }
    };

    work::Grid grid;
    grid.Init(1);
    CooperatorConfiguration config = s_defaultCooperatorConfiguration;
    config.directYield = GetParam();
    Cooperator co(config);
    {
        Thread thread(&co);
        grid.Join(&co);
        ASSERT_TRUE(co.Submit([&](Context* ctx)
        {
            Coordinator completion, finished;
            io::Handle op(ctx, GetUring(), &completion);
            Load load(op, completion, finished);
            ASSERT_TRUE(finished.TryAcquire(ctx));
            ASSERT_TRUE(Shed(&load));
            finished.Acquire(ctx); // owner parks; no runnable peers or eager Handle::Wait poll

            EXPECT_NE(load.completed, Clock::time_point{})
                << "the deferred SQE must complete while the load is still saturating the shard";
            if (load.completed != Clock::time_point{})
            {
                // One quantum to submit, one to reap, plus two for dispatch/observation slack.
                // An indivisible Erg can overrun a quantum, so include its measured maximum.
                // The finite load lasts at least 32 quanta; draining it cannot satisfy this bound.
                //
                const auto bound = 4 * work::detail::kStealerRunQuantum + load.longestRun;
                EXPECT_LE(load.completed - load.submitted, bound);
                RecordProperty("lone_stealer_bound_us", static_cast<int>(
                    std::chrono::duration_cast<std::chrono::microseconds>(bound).count()));
                RecordProperty("lone_stealer_cqe_us", static_cast<int>(
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        load.completed - load.submitted).count()));
            }
            EXPECT_EQ(op.Wait(), 0); // drain even when the explicit-poll regression is present
            co.Shutdown();
        }));
    }
}

INSTANTIATE_TEST_SUITE_P(YieldModes, GridFairnessTest, ::testing::Bool());

// A yielding stealer services CQEs that can immediately re-shed hot pipelines. Those new stages
// must not continually overtake older queued work on the same shard.
//
TEST(GridTest, ReshedWorkDoesNotOvertakeQueuedWork)
{
    struct Hot final : work::Erg
    {
        int runs = 0;
        Hot() { m_stealerOwned = false; }
        void Run() final
        {
            ++runs;
            if (runs < 20) EXPECT_TRUE(Shed(this));
        }
    } hot;

    work::Grid grid;
    grid.Init(1);
    Cooperator co;
    {
        Thread thread(&co);
        grid.Join(&co);
        ASSERT_TRUE(co.Submit([&](Context* ctx)
        {
            int observedRuns = -1;
            Shed([&] { observedRuns = hot.runs; });
            EXPECT_TRUE(Shed(&hot));
            while (hot.runs < 20 || observedRuns < 0) ctx->Yield(true);
            EXPECT_GE(observedRuns, 0);
            EXPECT_LT(observedRuns, 20);
            co.Shutdown();
        }));
    }
}

namespace
{

// Move-only capture tracker verifying exact destructor execution and zero live leaks across local
// and cross-cooperator Erg retirement.
//
struct TrackedCapture
{
    std::atomic<int>* live      = nullptr;
    std::atomic<int>* destroyed = nullptr;
    bool              active    = false;

    TrackedCapture(std::atomic<int>* l, std::atomic<int>* d)
        : live(l), destroyed(d), active(true)
    {
        live->fetch_add(1, std::memory_order_relaxed);
    }

    TrackedCapture(const TrackedCapture&) = delete;
    TrackedCapture& operator=(const TrackedCapture&) = delete;

    TrackedCapture(TrackedCapture&& other) noexcept
        : live(other.live), destroyed(other.destroyed), active(other.active)
    {
        other.active = false;
    }

    TrackedCapture& operator=(TrackedCapture&&) = delete;

    ~TrackedCapture()
    {
        if (active)
        {
            destroyed->fetch_add(1, std::memory_order_relaxed);
            live->fetch_sub(1, std::memory_order_acq_rel);
        }
    }
};

template<size_t PadBytes>
struct PaddedTask
{
    TrackedCapture cap;
    std::atomic<int>* runs;
    uint8_t pad[PadBytes]{};

    void operator()()
    {
        runs->fetch_add(1, std::memory_order_relaxed);
    }
};

} // namespace

// Pooled MakeErg must invoke non-trivial capture destructors exactly once across both owner-local
// recycling and cross-cooperator stolen retirement, covering all four ErgPool size classes.
//
TEST(GridTest, PooledErgDestructorsLocalAndStolen)
{
    work::Grid grid;
    grid.Init(4);

    std::vector<std::unique_ptr<Cooperator>> coops(4);
    std::vector<std::unique_ptr<Thread>> threads(4);
    for (int m = 0; m < 4; ++m)
    {
        coops[m] = std::make_unique<Cooperator>();
        threads[m] = std::make_unique<Thread>(coops[m].get());
        grid.Join(coops[m].get());
    }
    for (int m = 0; m < 4; ++m)
    {
        ASSERT_TRUE(coops[m]->SubmitSync([](Context*) {}));
    }

    // Verify tag assignment, local FreeLocal reuse, and cross-cooperator FreeRemote adoption.
    //
    std::atomic<int> live{0};
    std::atomic<int> destroyed{0};
    std::atomic<int> runs{0};
    work::Erg* firstSlot = nullptr;
    work::Erg* remoteErg = nullptr;

    ASSERT_TRUE(coops[0]->SubmitSync([&](Context*)
    {
        work::Erg* e0 = work::MakeErg(PaddedTask<8>{TrackedCapture(&live, &destroyed), &runs});
        EXPECT_TRUE(e0->IsPooled());
        EXPECT_EQ(e0->PoolClassIndex(), 0u);
        firstSlot = e0;
        work::RunErg(e0);

        work::Erg* e0Reused = work::MakeErg(PaddedTask<8>{TrackedCapture(&live, &destroyed), &runs});
        EXPECT_EQ(e0Reused, firstSlot) << "owner-local FreeLocal must recycle the slot LIFO";
        work::RunErg(e0Reused);

        // Drain the local free slot so the next allocation after a remote free adopts m_remoteFree.
        //
        remoteErg = work::MakeErg(PaddedTask<8>{TrackedCapture(&live, &destroyed), &runs});
        EXPECT_EQ(remoteErg, firstSlot);
    }));

    // Retire remoteErg on cooperator 1 (cross-cooperator FreeRemote), then re-allocate on
    // cooperator 0 and confirm the returned block is adopted back into shard 0's pool.
    //
    ASSERT_TRUE(coops[1]->SubmitSync([&](Context*)
    {
        work::RunErg(remoteErg);
    }));
    ASSERT_TRUE(coops[0]->SubmitSync([&](Context*)
    {
        work::Erg* adopted = work::MakeErg(PaddedTask<8>{TrackedCapture(&live, &destroyed), &runs});
        EXPECT_EQ(adopted, firstSlot) << "owner Allocate must adopt remotely freed slots";
        work::RunErg(adopted);
    }));

    EXPECT_EQ(runs.load(), 4);
    EXPECT_EQ(destroyed.load(), 4);
    EXPECT_EQ(live.load(), 0);

    // Clustered multi-class burst stolen across all 4 cooperators.
    //
    constexpr int kPerClass = 300;
    constexpr int kTotal = kPerClass * 4;
    live.store(0);
    destroyed.store(0);
    runs.store(0);
    std::atomic<int> stolenCount{0};

    coops[0]->Submit([&](Context*)
    {
        Cooperator* origin = GetCooperator();
        for (int i = 0; i < kPerClass; ++i)
        {
            Shed([&stolenCount, &runs, origin, cap = TrackedCapture(&live, &destroyed)]
            {
                (void)cap;
                BusyFor(2000);
                if (GetCooperator() != origin)
                    stolenCount.fetch_add(1, std::memory_order_relaxed);
                runs.fetch_add(1, std::memory_order_acq_rel);
            });
            Shed(PaddedTask<64>{TrackedCapture(&live, &destroyed), &runs});
            Shed(PaddedTask<160>{TrackedCapture(&live, &destroyed), &runs});
            Shed(PaddedTask<320>{TrackedCapture(&live, &destroyed), &runs});
        }
    });

    const auto deadline = Clock::now() + std::chrono::seconds(5);
    while (runs.load(std::memory_order_acquire) < kTotal && Clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    while (live.load(std::memory_order_acquire) > 0 && Clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }

    for (int m = 0; m < 4; ++m) coops[m]->Shutdown();
    threads.clear();
    coops.clear();

    EXPECT_EQ(runs.load(), kTotal);
    EXPECT_EQ(destroyed.load(), kTotal);
    EXPECT_EQ(live.load(), 0);
    EXPECT_GT(stolenCount.load(), 0) << "peers must steal and retire pooled Ergs cross-thread";
}

// Closures exceeding ErgPool::kMaxSize (> 512B) or requiring extended alignment (alignas(64)) must
// bypass the size-only pool transparently, preserve alignment, and destroy captures once.
//
TEST(GridTest, LargeAndOverAlignedClosuresBypassPoolCleanly)
{
    struct LargeClosure
    {
        TrackedCapture cap;
        std::atomic<int>* runs;
        uint64_t payload[80];

        void operator()()
        {
            uint64_t sum = 0;
            for (int i = 0; i < 80; ++i) sum += payload[i];
            EXPECT_EQ(sum, 80u * 7u);
            runs->fetch_add(1, std::memory_order_acq_rel);
        }
    };

    struct alignas(64) OverAlignedClosure
    {
        TrackedCapture cap;
        std::atomic<int>* runs;
        uint64_t magic = 0xCAFEBABE12345678ULL;

        void operator()()
        {
            EXPECT_EQ(reinterpret_cast<uintptr_t>(this) % 64u, 0u)
                << "over-aligned closure must preserve 64-byte alignment";
            EXPECT_EQ(magic, 0xCAFEBABE12345678ULL);
            runs->fetch_add(1, std::memory_order_acq_rel);
        }
    };
    static_assert(sizeof(work::ErgImpl<OverAlignedClosure>) <= work::detail::ErgPool::kMaxSize,
        "OverAlignedClosure should fit in size bounds so alignment alone triggers unpooled new");

    work::Grid grid;
    grid.Init(3);
    std::vector<std::unique_ptr<Cooperator>> coops(3);
    std::vector<std::unique_ptr<Thread>> threads(3);
    for (int m = 0; m < 3; ++m)
    {
        coops[m] = std::make_unique<Cooperator>();
        threads[m] = std::make_unique<Thread>(coops[m].get());
        grid.Join(coops[m].get());
    }
    for (int m = 0; m < 3; ++m)
    {
        ASSERT_TRUE(coops[m]->SubmitSync([](Context*) {}));
    }

    std::atomic<int> live{0};
    std::atomic<int> destroyed{0};
    std::atomic<int> runs{0};
    constexpr int kPairs = 120;

    ASSERT_TRUE(coops[0]->SubmitSync([&](Context*)
    {
        LargeClosure large{TrackedCapture(&live, &destroyed), &runs, {}};
        for (int i = 0; i < 80; ++i) large.payload[i] = 7;
        work::Erg* eLarge = work::MakeErg(std::move(large));
        EXPECT_FALSE(eLarge->IsPooled());
        work::RunErg(eLarge);

        work::Erg* eAligned = work::MakeErg(
            OverAlignedClosure{TrackedCapture(&live, &destroyed), &runs});
        EXPECT_FALSE(eAligned->IsPooled());
        work::RunErg(eAligned);
    }));
    EXPECT_EQ(runs.load(), 2);
    EXPECT_EQ(destroyed.load(), 2);
    EXPECT_EQ(live.load(), 0);

    runs.store(0);
    destroyed.store(0);
    coops[0]->Submit([&](Context*)
    {
        for (int i = 0; i < kPairs; ++i)
        {
            LargeClosure large{TrackedCapture(&live, &destroyed), &runs, {}};
            for (int j = 0; j < 80; ++j) large.payload[j] = 7;
            Shed(std::move(large));
            Shed(OverAlignedClosure{TrackedCapture(&live, &destroyed), &runs});
        }
    });

    const auto deadline = Clock::now() + std::chrono::seconds(5);
    while (runs.load(std::memory_order_acquire) < kPairs * 2 && Clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    while (live.load(std::memory_order_acquire) > 0 && Clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }

    for (int m = 0; m < 3; ++m) coops[m]->Shutdown();
    threads.clear();
    coops.clear();

    EXPECT_EQ(runs.load(), kPairs * 2);
    EXPECT_EQ(destroyed.load(), kPairs * 2);
    EXPECT_EQ(live.load(), 0);
}

// High-volume bursts exceeding both ErgPool's per-class retention cap (4096) and the shard deque
// capacity (8192) must trim excess blocks cleanly without leaking captures or pooled slabs.
//
TEST(GridTest, HighVolumePooledBurstCapsAndDrainsWithoutLeaks)
{
    constexpr int M = 4;
    constexpr int kTotal = 16000;

    work::Grid grid;
    grid.Init(M);
    std::vector<std::unique_ptr<Cooperator>> coops(M);
    std::vector<std::unique_ptr<Thread>> threads(M);
    for (int m = 0; m < M; ++m)
    {
        coops[m] = std::make_unique<Cooperator>();
        threads[m] = std::make_unique<Thread>(coops[m].get());
        grid.Join(coops[m].get());
    }
    for (int m = 0; m < M; ++m)
    {
        ASSERT_TRUE(coops[m]->SubmitSync([](Context*) {}));
    }

    std::atomic<int> live{0};
    std::atomic<int> destroyed{0};
    std::atomic<int> runs{0};

    // Two waves of 8000 tasks from shard 0: exercises remote free batch adoption above kCaps[0],
    // local cap overflow, and ~ErgPool cleanup on teardown.
    //
    for (int wave = 0; wave < 2; ++wave)
    {
        const int target = (wave + 1) * (kTotal / 2);
        coops[0]->Submit([&](Context*)
        {
            for (int i = 0; i < kTotal / 2; ++i)
            {
                Shed([&runs, cap = TrackedCapture(&live, &destroyed)]
                {
                    (void)cap;
                    runs.fetch_add(1, std::memory_order_acq_rel);
                });
            }
        });
        const auto deadline = Clock::now() + std::chrono::seconds(5);
        while (runs.load(std::memory_order_acquire) < target && Clock::now() < deadline)
        {
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
    }

    const auto deadline = Clock::now() + std::chrono::seconds(5);
    while (live.load(std::memory_order_acquire) > 0 && Clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }

    for (int m = 0; m < M; ++m) coops[m]->Shutdown();
    threads.clear();
    coops.clear();

    EXPECT_EQ(runs.load(), kTotal);
    EXPECT_EQ(destroyed.load(), kTotal);
    EXPECT_EQ(live.load(), 0);
}

// Verify two-tier NUMA victim partitioning and randomized starting offsets: same-socket peers must
// drain before cross-socket peers, degenerate topologies collapse to a single tier, and multi-shard
// Grid stealing distributes load fairly with zero lost tasks.
//
TEST(GridTest, NumaTieredAndRandomizedStealingFairness)
{
    // 1. Two-socket topology: shards 0..2 on node 0, shards 3..5 on node 1.
    //
    {
        const int nodes[6] = {0, 0, 0, 1, 1, 1};
        int peers[5] = {};
        const int localCount = work::detail::BuildStealTiers(0, nodes, 6, peers);
        ASSERT_EQ(localCount, 2);
        EXPECT_EQ(peers[0], 1);
        EXPECT_EQ(peers[1], 2);
        EXPECT_EQ(peers[2], 3);
        EXPECT_EQ(peers[3], 4);
        EXPECT_EQ(peers[4], 5);

        work::detail::Shards<int*> shards;
        shards.Init(6);
        int localA = 10, localB = 20, remoteC = 30;
        ASSERT_TRUE(shards.Shed(1, &localA));
        ASSERT_TRUE(shards.Shed(2, &localB));
        ASSERT_TRUE(shards.Shed(4, &remoteC));

        // Varying `start` selects different first victims within the local tier, while keeping
        // remote-tier items untouched until the local tier is empty.
        //
        int* first = shards.StealPeers(peers, localCount, /*start=*/1);
        ASSERT_EQ(first, &localB);
        int* second = shards.StealPeers(peers, localCount, /*start=*/0);
        ASSERT_EQ(second, &localA);
        EXPECT_EQ(shards.StealPeers(peers, localCount, /*start=*/0), nullptr);

        int* third = shards.StealPeers(peers + localCount, 5 - localCount, /*start=*/1);
        ASSERT_EQ(third, &remoteC);
    }

    // 2. Degenerate topologies collapse to a single tier (localCount == n - 1).
    //
    {
        const int sameSocket[4] = {0, 0, 0, 0};
        const int unknownSelf[4] = {-1, 0, 1, 1};
        const int loneSelf[4] = {2, 0, 0, 1};
        int peers[3] = {};
        EXPECT_EQ(work::detail::BuildStealTiers(1, sameSocket, 4, peers), 3);
        EXPECT_EQ(work::detail::BuildStealTiers(0, unknownSelf, 4, peers), 3);
        EXPECT_EQ(work::detail::BuildStealTiers(0, loneSelf, 4, peers), 3);
    }

    // 3. Multi-cooperator Grid with two concurrent burst producers and four stealers: every task
    //    must execute once and work must spread across the grid without convoy starvation.
    //
    constexpr int M = 6;
    constexpr int kPerProducer = 400;
    constexpr int kTotal = kPerProducer * 2;

    work::Grid grid;
    grid.Init(M);
    std::vector<std::unique_ptr<Cooperator>> coops(M);
    std::vector<std::unique_ptr<Thread>> threads(M);
    for (int m = 0; m < M; ++m)
    {
        coops[m] = std::make_unique<Cooperator>();
        threads[m] = std::make_unique<Thread>(coops[m].get());
        grid.Join(coops[m].get());
    }
    for (int m = 0; m < M; ++m)
    {
        ASSERT_TRUE(coops[m]->SubmitSync([](Context*) {}));
    }

    std::vector<std::atomic<int>> seen(kTotal);
    for (auto& s : seen) s.store(0, std::memory_order_relaxed);
    std::vector<std::atomic<int>> ranOn(M);
    for (auto& r : ranOn) r.store(0, std::memory_order_relaxed);
    std::atomic<int> remaining{kTotal};

    for (int p = 0; p < 2; ++p)
    {
        coops[p]->Submit([&seen, &coops, &ranOn, &remaining, p](Context*)
        {
            const int base = p * kPerProducer;
            for (int i = 0; i < kPerProducer; ++i)
            {
                const int id = base + i;
                Shed([&seen, &coops, &ranOn, &remaining, id]
                {
                    BusyFor(3000);
                    seen[id].fetch_add(1, std::memory_order_relaxed);
                    Cooperator* me = GetCooperator();
                    for (int m = 0; m < M; ++m)
                    {
                        if (coops[m].get() == me)
                        {
                            ranOn[m].fetch_add(1, std::memory_order_relaxed);
                            break;
                        }
                    }
                    remaining.fetch_sub(1, std::memory_order_acq_rel);
                });
            }
        });
    }

    const auto deadline = Clock::now() + std::chrono::seconds(5);
    while (remaining.load(std::memory_order_acquire) > 0 && Clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }

    for (int m = 0; m < M; ++m) coops[m]->Shutdown();
    threads.clear();
    coops.clear();

    ASSERT_EQ(remaining.load(), 0);
    for (int i = 0; i < kTotal; ++i)
    {
        ASSERT_EQ(seen[i].load(std::memory_order_relaxed), 1) << "task " << i;
    }
    int activeStealers = 0;
    for (int m = 0; m < M; ++m)
    {
        if (ranOn[m].load(std::memory_order_relaxed) > 0) ++activeStealers;
    }
    EXPECT_GE(activeStealers, 3) << "randomized stealing must spread dual bursts across peers";
}

// On a default KernelPerTimer cooperator (!UsesTimerQueue()), Grid::StealerLoop parks via
// Sleeper::ArmUserspaceQueue() rather than submitting a private Handle IORING_OP_TIMEOUT. Across
// repeated park + doorbell-wake cycles the stealer context must issue zero Handle IO submissions
// and zero PendingOps growth, while still waking via the cooperator's shared timer when idle.
//
TEST(GridTest, StealerParksOnUserspaceQueueWithoutPrivateHandleTimeouts)
{
    work::Grid grid;
    grid.Init(1, std::chrono::microseconds(50), std::chrono::milliseconds(5));

    Cooperator co; // default TimerMode::KernelPerTimer
    ASSERT_FALSE(co.UsesTimerQueue());
    {
        Thread thread(&co);
        grid.Join(&co);

        Context* stealerCtx = nullptr;
        ASSERT_TRUE(co.SubmitSync([&](Context* ctx)
        {
            const auto deadline = Clock::now() + std::chrono::seconds(2);
            while (grid.Parks() == 0 && Clock::now() < deadline)
            {
                ctx->Yield(true);
            }
            ASSERT_GT(grid.Parks(), 0u);
        }));

        for (int round = 0; round < 32; ++round)
        {
            ASSERT_TRUE(co.SubmitSync([&](Context* ctx)
            {
                const int baselinePending = co.GetUring()->PendingOps();
                EXPECT_LE(baselinePending, 1)
                    << "parked stealer must not add a counted Handle operation to Uring";

                Coordinator done(ctx);
                Shed([&]
                {
                    stealerCtx = Self();
                    done.Release(Self(), false);
                });
                done.Acquire(ctx);
                ASSERT_NE(stealerCtx, nullptr);
                EXPECT_EQ(stealerCtx->m_statistics.ioSubmits, 0u)
                    << "doorbell wakes must cancel park deadlines in userspace with zero Handle SQEs";
            }));
        }

        // Let the stealer genuinely expire multiple recheck timer ticks on the shared timer queue.
        //
        const uint64_t parksBefore = grid.Parks();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        const auto tickDeadline = Clock::now() + std::chrono::milliseconds(250);
        while (grid.Parks() <= parksBefore && Clock::now() < tickDeadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        EXPECT_GT(grid.Parks(), parksBefore);

        ASSERT_TRUE(co.SubmitSync([&](Context*)
        {
            ASSERT_NE(stealerCtx, nullptr);
            EXPECT_EQ(stealerCtx->m_statistics.ioSubmits, 0u);
        }));
        co.Shutdown();
    }
}

// Verify 3-tier [same-LLC | same-NUMA | remote-NUMA] victim partitioning, tier collapsing on
// uniform/partial topologies, and matching tier bitmasks.
//
TEST(GridTest, ThreeTierLlcNumaPartitioningAndCollapse)
{
    // 2 sockets x 2 CCDs (8 shards: 0..1 LLC0/N0, 2..3 LLC2/N0, 4..5 LLC4/N1, 6..7 LLC6/N1).
    //
    {
        const int llcs[8]  = {0, 0, 2, 2, 4, 4, 6, 6};
        const int nodes[8] = {0, 0, 0, 0, 1, 1, 1, 1};
        int peers[7] = {};
        uint64_t masks[3] = {};
        const auto tiers = work::detail::BuildStealTiers(0, llcs, nodes, 8, peers, masks);

        ASSERT_EQ(tiers.numTiers, 3);
        EXPECT_EQ(tiers.tiers[0].offset, 0);
        EXPECT_EQ(tiers.tiers[0].count, 1);
        EXPECT_EQ(peers[0], 1);
        EXPECT_EQ(masks[0], uint64_t{1} << 1);

        EXPECT_EQ(tiers.tiers[1].offset, 1);
        EXPECT_EQ(tiers.tiers[1].count, 2);
        EXPECT_EQ(peers[1], 2);
        EXPECT_EQ(peers[2], 3);
        EXPECT_EQ(masks[1], (uint64_t{1} << 2) | (uint64_t{1} << 3));

        EXPECT_EQ(tiers.tiers[2].offset, 3);
        EXPECT_EQ(tiers.tiers[2].count, 4);
        EXPECT_EQ(masks[2],
                  (uint64_t{1} << 4) | (uint64_t{1} << 5) |
                  (uint64_t{1} << 6) | (uint64_t{1} << 7));
    }

    // Single-socket dual-CCD collapses remote-NUMA tier -> numTiers == 2.
    //
    {
        const int llcs[4]  = {0, 0, 2, 2};
        const int nodes[4] = {0, 0, 0, 0};
        int peers[3] = {};
        uint64_t masks[3] = {};
        const auto tiers = work::detail::BuildStealTiers(1, llcs, nodes, 4, peers, masks);
        ASSERT_EQ(tiers.numTiers, 2);
        EXPECT_EQ(tiers.tiers[0].count, 1);
        EXPECT_EQ(peers[0], 0);
        EXPECT_EQ(tiers.tiers[1].count, 2);
        EXPECT_EQ(masks[0], uint64_t{1} << 0);
        EXPECT_EQ(masks[1], (uint64_t{1} << 2) | (uint64_t{1} << 3));
        EXPECT_EQ(masks[2], 0u);
    }

    // Uniform single-LLC single-NUMA collapses to numTiers == 1.
    //
    {
        const int llcs[4]  = {0, 0, 0, 0};
        const int nodes[4] = {0, 0, 0, 0};
        int peers[3] = {};
        const auto tiers = work::detail::BuildStealTiers(2, llcs, nodes, 4, peers);
        ASSERT_EQ(tiers.numTiers, 1);
        EXPECT_EQ(tiers.tiers[0].offset, 0);
        EXPECT_EQ(tiers.tiers[0].count, 3);
    }
}

// Verify ErgPool carves cold-miss slots sequentially out of 64-byte-aligned 64 KiB contiguous
// slabs and trims overflow spikes above kCaps cleanly without invalid free or leaked captures.
//
TEST(GridTest, ErgPoolContiguousSlabsAndOverflowTrim)
{
    work::Grid grid;
    grid.Init(1, std::chrono::hours(1), std::chrono::hours(1));
    Cooperator co;
    {
        Thread thread(&co);
        grid.Join(&co);
        ASSERT_TRUE(co.SubmitSync([](Context*) {}));

        std::atomic<int> live{0};
        std::atomic<int> destroyed{0};
        std::atomic<int> runs{0};

        ASSERT_TRUE(co.SubmitSync([&](Context*)
        {
            // First 16 cold allocations in class 0 (64B slots) must sit sequentially 64 bytes
            // apart inside the first 64 KiB contiguous slab.
            //
            std::vector<work::Erg*> contiguous;
            contiguous.reserve(16);
            for (int i = 0; i < 16; ++i)
            {
                contiguous.push_back(
                    work::MakeErg(PaddedTask<8>{TrackedCapture(&live, &destroyed), &runs}));
            }
            for (int i = 0; i < 16; ++i)
            {
                EXPECT_EQ(reinterpret_cast<uintptr_t>(contiguous[i]) % 64u, 0u);
                if (i > 0)
                {
                    const uintptr_t prev = reinterpret_cast<uintptr_t>(contiguous[i - 1]);
                    const uintptr_t curr = reinterpret_cast<uintptr_t>(contiguous[i]);
                    EXPECT_EQ(curr - prev, 64u);
                }
            }
            for (work::Erg* e : contiguous)
            {
                work::RunErg(e);
            }

            // Allocate past kCaps[0] (4096) simultaneously so both all four 64 KiB slabs and
            // individual spike overflow blocks coexist, then retire all of them.
            //
            constexpr size_t kSpike = work::detail::ErgPool::kCaps[0] + 512;
            std::vector<work::Erg*> spike;
            spike.reserve(kSpike);
            for (size_t i = 0; i < kSpike; ++i)
            {
                spike.push_back(
                    work::MakeErg(PaddedTask<8>{TrackedCapture(&live, &destroyed), &runs}));
            }
            for (work::Erg* e : spike)
            {
                work::RunErg(e);
            }
        }));

        EXPECT_EQ(live.load(), 0);
        EXPECT_EQ(destroyed.load(), 16 + static_cast<int>(work::detail::ErgPool::kCaps[0] + 512));
        co.Shutdown();
    }
}

// Configure a 1-hour recheck timer so timer-based peer stealing cannot fire during the test.
// Event-driven cross-cooperator m_parkedMask wakeup on Shed must wake parked peer stealers
// immediately to steal surplus work.
//
TEST(GridTest, CrossCooperatorIdleStealerWakesWithoutTimerTick)
{
    constexpr int M = 4;
    constexpr int N = 32;

    work::Grid grid;
    grid.Init(M, std::chrono::hours(1), std::chrono::hours(1));

    std::vector<std::unique_ptr<Cooperator>> coops(M);
    std::vector<std::unique_ptr<Thread>> threads(M);
    for (int m = 0; m < M; ++m)
    {
        coops[m] = std::make_unique<Cooperator>();
        threads[m] = std::make_unique<Thread>(coops[m].get());
        grid.Join(coops[m].get());
    }

    // Wait until all M stealers have entered their 1-hour park.
    //
    const auto parkDeadline = Clock::now() + std::chrono::seconds(2);
    while (grid.Parks() < static_cast<uint64_t>(M) && Clock::now() < parkDeadline)
    {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    ASSERT_GE(grid.Parks(), static_cast<uint64_t>(M));

    std::atomic<int> remaining{N};
    std::vector<std::atomic<int>> ranOn(M);
    for (auto& r : ranOn) r.store(0, std::memory_order_relaxed);

    coops[0]->Submit([&](Context*)
    {
        for (int i = 0; i < N; ++i)
        {
            Shed([&]
            {
                BusyFor(20000);
                Cooperator* me = GetCooperator();
                for (int m = 0; m < M; ++m)
                {
                    if (coops[m].get() == me)
                    {
                        ranOn[m].fetch_add(1, std::memory_order_relaxed);
                        break;
                    }
                }
                remaining.fetch_sub(1, std::memory_order_acq_rel);
            });
        }
    });

    const auto drainDeadline = Clock::now() + std::chrono::seconds(3);
    while (remaining.load(std::memory_order_acquire) > 0 && Clock::now() < drainDeadline)
    {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }

    for (int m = 0; m < M; ++m) coops[m]->Shutdown();
    threads.clear();
    coops.clear();

    EXPECT_EQ(remaining.load(), 0);
    int peersUsed = 0;
    for (int m = 1; m < M; ++m)
    {
        if (ranOn[m].load(std::memory_order_relaxed) > 0) ++peersUsed;
    }
    EXPECT_GT(peersUsed, 0)
        << "parked peer stealers must wake via cross-thread notification without waiting 1h timer";
}

// Batch steals must retain and drain all claimed items across both 200us quantum yields and
// mid-batch Shutdown() kills without dropping or leaking any Erg.
//
TEST(GridTest, BatchStealDrainsClaimedItemsAcrossYieldAndShutdown)
{
    constexpr int M = 4;
    constexpr int kTotal = 640;

    work::Grid grid;
    grid.Init(M);
    std::vector<std::unique_ptr<Cooperator>> coops(M);
    std::vector<std::unique_ptr<Thread>> threads(M);
    for (int m = 0; m < M; ++m)
    {
        coops[m] = std::make_unique<Cooperator>();
        threads[m] = std::make_unique<Thread>(coops[m].get());
        grid.Join(coops[m].get());
    }
    for (int m = 0; m < M; ++m)
    {
        ASSERT_TRUE(coops[m]->SubmitSync([](Context*) {}));
    }

    std::atomic<int> live{0};
    std::atomic<int> destroyed{0};
    std::atomic<int> runs{0};

    // Each Erg takes ~60us so an 8-item batch (~480us) crosses multiple 200us quantum yields.
    //
    coops[0]->Submit([&](Context*)
    {
        for (int i = 0; i < kTotal; ++i)
        {
            Shed([&runs, cap = TrackedCapture(&live, &destroyed)]
            {
                (void)cap;
                BusyFor(60000);
                runs.fetch_add(1, std::memory_order_acq_rel);
            });
        }
    });

    const auto deadline = Clock::now() + std::chrono::seconds(5);
    while (runs.load(std::memory_order_acquire) < kTotal && Clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    EXPECT_EQ(runs.load(), kTotal);

    // Second wave: trigger Shutdown() mid-drain while stealers hold multi-item local batches.
    // Every Erg that was already claimed out of a deque into a stealer's batch must run and free;
    // remaining unclaimed items stay in the deque or get cleaned up on teardown below.
    //
    std::atomic<int> wave2ClaimedAndRan{0};
    std::atomic<int> wave2Destroyed{0};
    std::array<std::atomic<bool>, 128> slotDestroyed{};
    for (auto& d : slotDestroyed) d.store(false, std::memory_order_relaxed);
    std::array<work::Erg*, 128> wave2Allocs{};

    struct ShutdownBatchErg final : work::Erg
    {
        std::atomic<int>*  ran;
        std::atomic<int>*  destroyed;
        std::atomic<bool>* slotFlag;

        ShutdownBatchErg(std::atomic<int>* r, std::atomic<int>* d, std::atomic<bool>* f)
            : ran(r), destroyed(d), slotFlag(f)
        {
        }

        ~ShutdownBatchErg() final
        {
            slotFlag->store(true, std::memory_order_release);
            destroyed->fetch_add(1, std::memory_order_acq_rel);
        }

        void Run() final
        {
            BusyFor(80000);
            ran->fetch_add(1, std::memory_order_acq_rel);
        }
    };

    std::atomic<bool> startedWave2{false};
    coops[0]->Submit([&](Context*)
    {
        for (size_t i = 0; i < 128; ++i)
        {
            auto* e = new ShutdownBatchErg(&wave2ClaimedAndRan, &wave2Destroyed, &slotDestroyed[i]);
            wave2Allocs[i] = e;
            if (!Shed(e))
            {
                work::RunErg(e);
            }
        }
        startedWave2.store(true, std::memory_order_release);
    });

    while (!startedWave2.load(std::memory_order_acquire) ||
           wave2ClaimedAndRan.load(std::memory_order_acquire) < 4)
    {
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }

    for (int m = 0; m < M; ++m) coops[m]->Shutdown();
    threads.clear();
    coops.clear();

    const int claimed = wave2ClaimedAndRan.load(std::memory_order_acquire);
    EXPECT_EQ(wave2Destroyed.load(std::memory_order_acquire), 128)
        << "all claimed and remaining stealer-owned Ergs must destroy cleanly on shutdown";
    EXPECT_EQ(grid.Pulls(), static_cast<uint64_t>(kTotal + claimed))
        << "every Erg claimed into a stealer batch must run before StealerLoop exits on kill";

    for (size_t i = 0; i < 128; ++i)
    {
        EXPECT_TRUE(slotDestroyed[i].load(std::memory_order_acquire)) << "slot " << i;
    }

    EXPECT_EQ(live.load(), 0);
    EXPECT_EQ(destroyed.load(), kTotal);
}

// SpawnDeferred must work safely inside ThunkScope without switching stacks immediately, and
// work::ShedContext must balance full stackful IO-capable Context workers across Grid cooperators
// (plus survive immediate caller exit on a non-Grid cooperator).
//
TEST(GridTest, SpawnDeferredInThunkAndShedContextBlockingIo)
{
    // 1. Direct SpawnDeferred inside ThunkScope + parent JoinChildren().
    //
    test::RunInCooperator([](Context* ctx)
    {
        int childRan = 0;
        {
            coop::detail::ThunkScope inThunk;
#ifndef NDEBUG
            EXPECT_TRUE(coop::detail::InThunk());
#endif
            ASSERT_TRUE(SpawnDeferred([&](Context* child)
            {
#ifndef NDEBUG
                EXPECT_FALSE(coop::detail::InThunk());
#endif
                EXPECT_EQ(child->Parent(), ctx);
                EXPECT_EQ(time::Sleep(child, std::chrono::milliseconds(1)), time::SleepResult::Ok);
                ++childRan;
            }));
            // Deferred child must NOT have entered before we leave ThunkScope and yield.
            //
            EXPECT_EQ(childRan, 0);
        }
        ctx->JoinChildren();
        EXPECT_EQ(childRan, 1);
    });

    // 2. Non-Grid ShedContext fallback survives immediate caller exit and executes blocking IO.
    //
    {
        Cooperator solo;
        std::atomic<bool> fallbackDone{false};
        {
            Thread thread(&solo);
            ASSERT_TRUE(solo.Submit([&](Context*)
            {
                work::ShedContext([&](Context* w)
                {
                    EXPECT_EQ(w->Parent(), nullptr);
                    EXPECT_EQ(time::Sleep(w, std::chrono::milliseconds(2)), time::SleepResult::Ok);
                    fallbackDone.store(true, std::memory_order_release);
                });
                // Caller exits immediately here before deferred worker runs.
                //
            }));
            const auto deadline = Clock::now() + std::chrono::seconds(2);
            while (!fallbackDone.load(std::memory_order_acquire) && Clock::now() < deadline)
            {
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
            EXPECT_TRUE(fallbackDone.load(std::memory_order_acquire));
            solo.Shutdown();
        }
    }

    // 3. Multi-cooperator Grid ShedContext performing real io_uring pipe IO and sleeps across
    //    stolen cooperators (with 1h recheck timer to exercise immediate cross-core wakeup too).
    //
    constexpr int M = 4;
    constexpr int kWorkers = 24;
    work::Grid grid;
    grid.Init(M, std::chrono::hours(1), std::chrono::hours(1));

    std::vector<std::unique_ptr<Cooperator>> coops(M);
    std::vector<std::unique_ptr<Thread>> threads(M);
    for (int m = 0; m < M; ++m)
    {
        coops[m] = std::make_unique<Cooperator>();
        threads[m] = std::make_unique<Thread>(coops[m].get());
        grid.Join(coops[m].get());
    }
    const auto parkDeadline = Clock::now() + std::chrono::seconds(2);
    while (grid.Parks() < static_cast<uint64_t>(M) && Clock::now() < parkDeadline)
    {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }

    std::vector<std::atomic<int>> ranOn(M);
    for (auto& r : ranOn) r.store(0, std::memory_order_relaxed);
    std::atomic<int> completed{0};

    ASSERT_TRUE(coops[0]->SubmitSync([&](Context* ctx)
    {
        CountdownLatch latch(kWorkers);
        for (int i = 0; i < kWorkers; ++i)
        {
            work::ShedContext([&, i](Context* w)
            {
                int pipeFds[2];
                ASSERT_EQ(::pipe(pipeFds), 0);
                {
                    io::Descriptor rd(pipeFds[0]);
                    io::Descriptor wr(pipeFds[1]);
                    const uint32_t msg = static_cast<uint32_t>(0xA50000u + i);
                    uint32_t out = 0;
                    EXPECT_EQ(io::Write(wr, &msg, sizeof(msg)), static_cast<int>(sizeof(msg)));
                    EXPECT_EQ(time::Sleep(w, std::chrono::milliseconds(1)), time::SleepResult::Ok);
                    EXPECT_EQ(io::Read(rd, &out, sizeof(out)), static_cast<int>(sizeof(out)));
                    EXPECT_EQ(out, msg);
                }
                Cooperator* me = w->GetCooperator();
                for (int m = 0; m < M; ++m)
                {
                    if (coops[m].get() == me)
                    {
                        ranOn[m].fetch_add(1, std::memory_order_relaxed);
                        break;
                    }
                }
                completed.fetch_add(1, std::memory_order_acq_rel);
                latch.Arrive();
            });
        }
        latch.Wait(ctx);
    }));

    for (int m = 0; m < M; ++m) coops[m]->Shutdown();
    threads.clear();
    coops.clear();

    EXPECT_EQ(completed.load(), kWorkers);
    int usedCoops = 0;
    for (int m = 0; m < M; ++m)
    {
        if (ranOn[m].load(std::memory_order_relaxed) > 0) ++usedCoops;
    }
    EXPECT_GT(usedCoops, 1) << "ShedContext must balance full stackful workers across cooperators";
}

// ParallelFor correctness, multi-core stealing (even with 1h recheck timer), strict zero-heap-
// allocation guarantee across all participating threads, and clean exception drain + rethrow.
//
TEST(GridTest, ParallelForCorrectnessZeroAllocAndExceptionDrain)
{
    constexpr int M = 4;
    work::Grid grid;
    grid.Init(M, std::chrono::hours(1), std::chrono::hours(1));

    std::vector<std::unique_ptr<Cooperator>> coops(M);
    std::vector<std::unique_ptr<Thread>> threads(M);
    for (int m = 0; m < M; ++m)
    {
        coops[m] = std::make_unique<Cooperator>();
        threads[m] = std::make_unique<Thread>(coops[m].get());
        grid.Join(coops[m].get());
    }
    for (int m = 0; m < M; ++m)
    {
        ASSERT_TRUE(coops[m]->SubmitSync([](Context*) {}));
    }

    constexpr size_t N = 4096;
    std::vector<uint64_t> out(N, 0);
    std::vector<std::atomic<int>> chunkCoops(M);
    for (auto& c : chunkCoops) c.store(0, std::memory_order_relaxed);

    // Arm per-thread heap allocation probes on all M cooperator threads.
    //
    for (int m = 0; m < M; ++m)
    {
        ASSERT_TRUE(coops[m]->SubmitSync([m](Context*)
        {
            test::BeginThreadAllocationProbe(static_cast<size_t>(m));
        }));
    }

    ASSERT_TRUE(coops[0]->SubmitSync([&](Context* ctx)
    {
        // Empty and single-grain inline fast paths.
        //
        work::ParallelFor(ctx, 10, 10, 4, [&](size_t, size_t) { ADD_FAILURE(); });
        size_t inlineCount = 0;
        work::ParallelFor(ctx, 0, 8, 16, [&](size_t b, size_t e) { inlineCount += (e - b); });
        EXPECT_EQ(inlineCount, 8u);

        // Multi-core parallel loop with explicit grain and zero heap allocations.
        //
        work::ParallelFor(ctx, 0, N, 64, [&](size_t b, size_t e)
        {
            BusyFor(4000);
            Cooperator* me = GetCooperator();
            for (int m = 0; m < M; ++m)
            {
                if (coops[m].get() == me)
                {
                    chunkCoops[m].fetch_add(1, std::memory_order_relaxed);
                    break;
                }
            }
            for (size_t i = b; i < e; ++i)
            {
                out[i] = i * 3 + 1;
            }
        });

        // Auto-grain overload.
        //
        work::ParallelFor(ctx, 0, N, [&](size_t b, size_t e)
        {
            for (size_t i = b; i < e; ++i)
            {
                out[i] += 10;
            }
        });
    }));

    unsigned totalAllocs = 0;
    for (int m = 0; m < M; ++m)
    {
        ASSERT_TRUE(coops[m]->SubmitSync([m, &totalAllocs](Context*)
        {
            totalAllocs += test::EndThreadAllocationProbe(static_cast<size_t>(m));
        }));
    }
    EXPECT_EQ(totalAllocs, 0u) << "ParallelFor must perform zero heap allocations across all cores";

    for (size_t i = 0; i < N; ++i)
    {
        ASSERT_EQ(out[i], i * 3 + 11) << "index " << i;
    }
    int activeCoops = 0;
    for (int m = 0; m < M; ++m)
    {
        if (chunkCoops[m].load(std::memory_order_relaxed) > 0) ++activeCoops;
    }
    EXPECT_GT(activeCoops, 1) << "ParallelFor must distribute chunks across Grid cooperators";

    // Exception thrown mid-ParallelFor must drain all in-flight worker Ergs cleanly before
    // rethrowing to ctx, leaving ctx's bump heap reusable for subsequent ParallelFor calls.
    //
    ASSERT_TRUE(coops[0]->SubmitSync([&](Context* ctx)
    {
        std::atomic<int> inFlight{0};
        EXPECT_THROW(
            work::ParallelFor(ctx, 0, 1024, 8, [&](size_t b, size_t)
            {
                inFlight.fetch_add(1, std::memory_order_acq_rel);
                BusyFor(5000);
                inFlight.fetch_sub(1, std::memory_order_acq_rel);
                if (b == 128)
                {
                    throw std::runtime_error("chunk boom");
                }
            }),
            std::runtime_error);
        EXPECT_EQ(inFlight.load(std::memory_order_acquire), 0)
            << "all peer stealers must finish before ParallelFor unwinds";

        std::atomic<size_t> postSum{0};
        work::ParallelFor(ctx, 0, 256, 16, [&](size_t b, size_t e)
        {
            postSum.fetch_add(e - b, std::memory_order_relaxed);
        });
        EXPECT_EQ(postSum.load(), 256u);
    }));

    for (int m = 0; m < M; ++m) coops[m]->Shutdown();
    threads.clear();
    coops.clear();
}

// ParallelContexts runs blocking io_uring / sleep stages across stolen cooperators and propagates
// task exceptions cleanly after joining every spawned worker context.
//
TEST(GridTest, ParallelContextsBlockingIoAndExceptionDrain)
{
    constexpr int M = 4;
    work::Grid grid;
    grid.Init(M, std::chrono::hours(1), std::chrono::hours(1));

    std::vector<std::unique_ptr<Cooperator>> coops(M);
    std::vector<std::unique_ptr<Thread>> threads(M);
    for (int m = 0; m < M; ++m)
    {
        coops[m] = std::make_unique<Cooperator>();
        threads[m] = std::make_unique<Thread>(coops[m].get());
        grid.Join(coops[m].get());
    }
    for (int m = 0; m < M; ++m)
    {
        ASSERT_TRUE(coops[m]->SubmitSync([](Context*) {}));
    }

    ASSERT_TRUE(coops[0]->SubmitSync([&](Context* ctx)
    {
        constexpr size_t kTasks = 16;
        std::vector<size_t> results(kTasks, 0);
        std::vector<std::atomic<int>> ranOn(M);
        for (auto& r : ranOn) r.store(0, std::memory_order_relaxed);

        work::ParallelContexts(ctx, kTasks, [&](Context* w, size_t idx)
        {
            EXPECT_EQ(time::Sleep(w, std::chrono::milliseconds(1)), time::SleepResult::Ok);
            Cooperator* me = w->GetCooperator();
            for (int m = 0; m < M; ++m)
            {
                if (coops[m].get() == me)
                {
                    ranOn[m].fetch_add(1, std::memory_order_relaxed);
                    break;
                }
            }
            results[idx] = idx + 100;
        });

        for (size_t i = 0; i < kTasks; ++i)
        {
            EXPECT_EQ(results[i], i + 100);
        }
        int used = 0;
        for (int m = 0; m < M; ++m)
        {
            if (ranOn[m].load(std::memory_order_relaxed) > 0) ++used;
        }
        EXPECT_GT(used, 1);

        std::atomic<int> active{0};
        EXPECT_THROW(
            work::ParallelContexts(ctx, 8, [&](Context* w, size_t idx)
            {
                active.fetch_add(1, std::memory_order_acq_rel);
                time::Sleep(w, std::chrono::milliseconds(2));
                active.fetch_sub(1, std::memory_order_acq_rel);
                if (idx == 3)
                {
                    throw std::logic_error("context task failed");
                }
            }),
            std::logic_error);
        EXPECT_EQ(active.load(std::memory_order_acquire), 0);
    }));

    for (int m = 0; m < M; ++m) coops[m]->Shutdown();
    threads.clear();
    coops.clear();
}

// work::Ask<T> sheds a computation onto the Grid and awaits its result with zero heap allocations,
// supporting value types, move-only types, void, exception propagation, and non-Grid fallback.
//
TEST(GridTest, AskValueMoveOnlyVoidExceptionAndZeroAlloc)
{
    // Non-Grid fallback executes inline.
    //
    test::RunInCooperator([](Context* ctx)
    {
        EXPECT_EQ(work::Ask<int>(ctx, [] { return 77; }), 77);
        int side = 0;
        work::Ask(ctx, [&] { side = 99; });
        EXPECT_EQ(side, 99);
    });

    constexpr int M = 2;
    work::Grid grid;
    grid.Init(M, std::chrono::hours(1), std::chrono::hours(1));

    std::vector<std::unique_ptr<Cooperator>> coops(M);
    std::vector<std::unique_ptr<Thread>> threads(M);
    for (int m = 0; m < M; ++m)
    {
        coops[m] = std::make_unique<Cooperator>();
        threads[m] = std::make_unique<Thread>(coops[m].get());
        grid.Join(coops[m].get());
    }
    for (int m = 0; m < M; ++m)
    {
        ASSERT_TRUE(coops[m]->SubmitSync([](Context*) {}));
    }

    ASSERT_TRUE(coops[0]->SubmitSync([&](Context* ctx)
    {
        auto ptr = work::Ask(ctx, [] { return std::make_unique<int>(1234); });
        ASSERT_NE(ptr, nullptr);
        EXPECT_EQ(*ptr, 1234);

        EXPECT_THROW(
            work::Ask<int>(ctx, []() -> int { throw std::invalid_argument("bad ask"); }),
            std::invalid_argument);
    }));

    // Zero-allocation verification across both cooperators for value and void Ask calls.
    //
    for (int m = 0; m < M; ++m)
    {
        ASSERT_TRUE(coops[m]->SubmitSync([m](Context*)
        {
            test::BeginThreadAllocationProbe(static_cast<size_t>(m));
        }));
    }

    ASSERT_TRUE(coops[0]->SubmitSync([&](Context* ctx)
    {
        for (int i = 0; i < 64; ++i)
        {
            const int v = work::Ask<int>(ctx, [i] { return i * 2 + 1; });
            EXPECT_EQ(v, i * 2 + 1);
        }
        int acc = 0;
        work::Ask<void>(ctx, [&] { acc = 42; });
        EXPECT_EQ(acc, 42);
    }));

    unsigned totalAllocs = 0;
    for (int m = 0; m < M; ++m)
    {
        ASSERT_TRUE(coops[m]->SubmitSync([m, &totalAllocs](Context*)
        {
            totalAllocs += test::EndThreadAllocationProbe(static_cast<size_t>(m));
        }));
    }
    EXPECT_EQ(totalAllocs, 0u) << "work::Ask must execute with zero heap allocations";

    for (int m = 0; m < M; ++m) coops[m]->Shutdown();
    threads.clear();
    coops.clear();
}

TEST(GridTest, ParallelForAndAskCompleteDuringConcurrentShutdownAndGridDestructorFreesUnpulledErgs)
{
    // Part 1: ParallelFor and Ask must never hang on their unconditional CountdownLatches when
    // CountdownLatches when Grid cooperators enter Shutdown() while worker Ergs are queued.
    // Also verify coop::CanYield() is false inside ParallelFor / Shed Ergs and true on the
    // calling fiber outside them.
    //
    for (int round = 0; round < 16; ++round)
    {
        constexpr int M = 4;
        work::Grid grid;
        grid.Init(M);

        std::vector<std::unique_ptr<Cooperator>> coops(M);
        std::vector<std::unique_ptr<Thread>> threads(M);
        for (int m = 0; m < M; ++m)
        {
            coops[m] = std::make_unique<Cooperator>();
            threads[m] = std::make_unique<Thread>(coops[m].get());
            grid.Join(coops[m].get());
        }
        for (int m = 0; m < M; ++m)
        {
            ASSERT_TRUE(coops[m]->SubmitSync([](Context*) {}));
        }

        std::atomic<bool> loopEntered{false};
        std::atomic<size_t> totalProcessed{0};
        std::atomic<bool> sawYieldableInSlice{false};
        std::atomic<int> askResult{0};

        ASSERT_TRUE(coops[0]->Submit([&](Context* ctx)
        {
            EXPECT_TRUE(coop::CanYield());
            work::ParallelFor(ctx, 0, 512, 4, [&](size_t b, size_t e)
            {
                if (coop::CanYield())
                {
                    sawYieldableInSlice.store(true, std::memory_order_relaxed);
                }
                loopEntered.store(true, std::memory_order_release);
                BusyFor(5000);
                totalProcessed.fetch_add(e - b, std::memory_order_acq_rel);
            });
            EXPECT_TRUE(coop::CanYield());

            int const r = work::Ask<int>(ctx, [&]
            {
                if (coop::CanYield())
                {
                    sawYieldableInSlice.store(true, std::memory_order_relaxed);
                }
                return 12345;
            });
            askResult.store(r, std::memory_order_release);
        }));

        while (!loopEntered.load(std::memory_order_acquire))
        {
            std::this_thread::yield();
        }
        for (int m = 0; m < M; ++m)
        {
            coops[m]->Shutdown();
        }
        threads.clear();
        coops.clear();

        EXPECT_FALSE(sawYieldableInSlice.load(std::memory_order_acquire));
        EXPECT_EQ(totalProcessed.load(std::memory_order_acquire), 512u);
        EXPECT_EQ(askResult.load(std::memory_order_acquire), 12345);
    }

    // Part 2: ~Grid() must destroy any stealer-owned Ergs still sitting unpulled in shard deques
    // (e.g. pushed directly via ShedErg onto an unlaunched or already-stopped shard) with zero
    // leaks under ASan/LSan.
    //
    std::atomic<int> live{0};
    std::atomic<int> destroyed{0};
    {
        work::Grid grid;
        grid.Init(2);
        for (int i = 0; i < 32; ++i)
        {
            work::Erg* unpooled = work::MakeErg(
                [cap = TrackedCapture(&live, &destroyed)] { (void)cap; });
            ASSERT_TRUE(grid.ShedErg(i & 1, unpooled));
        }
        EXPECT_EQ(live.load(std::memory_order_acquire), 32);
    }
    EXPECT_EQ(live.load(std::memory_order_acquire), 0);
    EXPECT_EQ(destroyed.load(std::memory_order_acquire), 32);
}
