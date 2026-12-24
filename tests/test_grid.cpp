#include <algorithm>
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
#include "coop/group.h"
#include "coop/io/handle.h"
#include "coop/io/timeout.h"
#include "coop/io/uring.h"
#include "coop/self.h"
#include "coop/thread.h"
#include "coop/work/grid.h"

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
        EXPECT_TRUE(e0->m_poolTag.IsPooled());
        EXPECT_EQ(e0->m_poolTag.ClassIndex(), 0u);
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
        EXPECT_FALSE(eLarge->m_poolTag.IsPooled());
        work::RunErg(eLarge);

        work::Erg* eAligned = work::MakeErg(
            OverAlignedClosure{TrackedCapture(&live, &destroyed), &runs});
        EXPECT_FALSE(eAligned->m_poolTag.IsPooled());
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
