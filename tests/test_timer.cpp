#include <algorithm>
#include <atomic>
#include <chrono>
#include <random>
#include <vector>

#include <gtest/gtest.h>

#include "coop/cooperator.h"
#include "coop/cooperator_configuration.h"
#include "coop/context.h"
#include "coop/coordinate_with.h"
#include "coop/io/uring.h"
#include "coop/coordinator.h"
#include "coop/signal.h"
#include "coop/thread.h"
#include "coop/time/sleep.h"
#include "coop/time/timer_queue.h"
#include "test_helpers.h"

using namespace std::chrono_literals;

// Run a test body inside a cooperator configured with a specific TimerMode. The integration tests
// run their assertions under BOTH modes so the userspace queue is proven to match the proven
// kernel-per-timer path, not merely to pass on its own.
//
static void RunWithTimerMode(coop::TimerMode mode, std::function<void(coop::Context*)> fn,
                             bool virtualTime = false)
{
    coop::CooperatorConfiguration cfg;
    cfg.timerMode = mode;
    cfg.virtualTime = virtualTime;
    coop::Cooperator cooperator(cfg);
    coop::Thread t(&cooperator);

    cooperator.Submit([&fn](coop::Context* ctx)
    {
        fn(ctx);
        ctx->GetCooperator()->Shutdown();
    });
}

// ---------------------------------------------------------------------------
// TimerQueue unit tests: the structure in isolation, no cooperator.
// ---------------------------------------------------------------------------

// PopExpired returns nodes in non-decreasing deadline order, and never returns a node whose
// deadline is past the supplied 'now'.
//
TEST(TimerQueueTest, PopsInDeadlineOrder)
{
    coop::time::TimerQueue q;
    coop::Coordinator dummy;

    std::vector<int64_t> deadlines = {500, 100, 900, 100, 300, 700, 200, 100, 800, 400};
    std::vector<coop::time::TimerNode> nodes(deadlines.size());
    for (size_t i = 0; i < deadlines.size(); i++)
    {
        q.Insert(&nodes[i], deadlines[i], &dummy);
        ASSERT_TRUE(q.Validate());
    }

    EXPECT_FALSE(q.Empty());
    EXPECT_EQ(q.MinDeadlineUs(), 100);

    std::vector<int64_t> popped;
    while (auto* n = q.PopExpired(1'000'000))
    {
        popped.push_back(n->DeadlineUs());
        ASSERT_TRUE(q.Validate());
    }
    EXPECT_TRUE(q.Empty());

    auto sorted = deadlines;
    std::sort(sorted.begin(), sorted.end());
    EXPECT_EQ(popped, sorted);
}

// PopExpired respects the 'now' cutoff: only deadlines at or before it come out.
//
TEST(TimerQueueTest, PopExpiredRespectsCutoff)
{
    coop::time::TimerQueue q;
    coop::Coordinator dummy;

    std::vector<coop::time::TimerNode> nodes(5);
    int64_t deadlines[5] = {10, 20, 30, 40, 50};
    for (int i = 0; i < 5; i++)
    {
        q.Insert(&nodes[i], deadlines[i], &dummy);
    }

    int count = 0;
    while (q.PopExpired(25)) count++;
    EXPECT_EQ(count, 2);                 // only 10 and 20 are <= 25
    EXPECT_EQ(q.MinDeadlineUs(), 30);

    while (q.PopExpired(1000)) count++;
    EXPECT_EQ(count, 5);
    EXPECT_TRUE(q.Empty());
}

// Arbitrary Remove keeps the heap valid and the min correct, and is idempotent on an already
// removed node (the cleanup-path contract).
//
TEST(TimerQueueTest, ArbitraryRemove)
{
    coop::time::TimerQueue q;
    coop::Coordinator dummy;

    std::vector<coop::time::TimerNode> nodes(8);
    for (int i = 0; i < 8; i++)
    {
        q.Insert(&nodes[i], (i + 1) * 100, &dummy);
    }

    q.Remove(&nodes[0]);                 // remove the minimum (deadline 100)
    EXPECT_TRUE(q.Validate());
    EXPECT_EQ(q.MinDeadlineUs(), 200);

    q.Remove(&nodes[4]);                 // remove an interior node (deadline 500)
    EXPECT_TRUE(q.Validate());

    q.Remove(&nodes[4]);                 // idempotent: already unlinked
    EXPECT_TRUE(q.Validate());
    EXPECT_FALSE(nodes[4].Linked());

    int remaining = 0;
    while (q.PopExpired(1'000'000)) remaining++;
    EXPECT_EQ(remaining, 6);
}

// Stress: random interleaving of inserts and removes keeps the heap invariant, and a final drain
// yields exactly the still-linked nodes in deadline order.
//
TEST(TimerQueueTest, RandomizedStress)
{
    coop::time::TimerQueue q;
    coop::Coordinator dummy;

    constexpr int N = 400;
    std::vector<coop::time::TimerNode> nodes(N);
    std::mt19937 rng(12345);
    std::uniform_int_distribution<int64_t> deadlineDist(0, 100000);

    std::vector<int> linked;
    for (int i = 0; i < N; i++)
    {
        q.Insert(&nodes[i], deadlineDist(rng), &dummy);
        linked.push_back(i);

        // Occasionally remove a random currently-linked node.
        //
        if ((i & 3) == 0 && !linked.empty())
        {
            std::uniform_int_distribution<size_t> pick(0, linked.size() - 1);
            size_t idx = pick(rng);
            q.Remove(&nodes[linked[idx]]);
            linked.erase(linked.begin() + idx);
        }
        ASSERT_TRUE(q.Validate());
    }

    int64_t prev = -1;
    int drained = 0;
    while (auto* n = q.PopExpired(1'000'000))
    {
        EXPECT_GE(n->DeadlineUs(), prev);    // non-decreasing
        prev = n->DeadlineUs();
        drained++;
    }
    EXPECT_EQ(drained, static_cast<int>(linked.size()));
}

// ---------------------------------------------------------------------------
// Integration: sleeps running on a real cooperator.
// ---------------------------------------------------------------------------

// The integration tests run under both timer modes via a value-parameterized fixture.
//
class TimerIntegrationTest : public ::testing::TestWithParam<coop::TimerMode> {};

INSTANTIATE_TEST_SUITE_P(
    Modes, TimerIntegrationTest,
    ::testing::Values(coop::TimerMode::KernelPerTimer, coop::TimerMode::UserspaceQueue),
    [](const ::testing::TestParamInfo<coop::TimerMode>& info)
    {
        return info.param == coop::TimerMode::UserspaceQueue ? "UserspaceQueue" : "KernelPerTimer";
    });

// Many concurrent sleeps each wake no earlier than their requested interval. This is the
// fan-out the timer queue exists to serve.
//
TEST_P(TimerIntegrationTest, ConcurrentSleepsDoNotFireEarly)
{
    RunWithTimerMode(GetParam(), [](coop::Context* ctx)
    {
        constexpr int N = 64;

        struct Record { int id; int64_t requestedUs; int64_t elapsedUs; };
        std::vector<Record> done;
        done.reserve(N);

        int completed = 0;

        for (int i = 0; i < N; i++)
        {
            // Spread deadlines across a window wide enough that the cooperator genuinely idles
            // between expiries (so the single-timer arm/service path is exercised), with repeated
            // intervals. Each child starts at a different time, so intervals do not order deadlines.
            //
            int64_t requestedUs = 2000 + (i % 32) * 1000;

            ctx->GetCooperator()->Spawn([&, i, requestedUs](coop::Context* child)
            {
                auto t0 = std::chrono::steady_clock::now();
                auto r = coop::time::Sleep(child, std::chrono::microseconds(requestedUs));
                auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                if (r == coop::time::SleepResult::Ok)
                {
                    done.push_back({i, requestedUs, elapsed});
                }
                completed++;
            });
        }

        while (completed < N)
        {
            ctx->Yield(true);
        }

        ASSERT_EQ(static_cast<int>(done.size()), N);

        // One-sided covenant: no sleep returns before its requested interval.
        //
        for (auto& r : done)
        {
            EXPECT_GE(r.elapsedUs, r.requestedUs)
                << "sleep " << r.id << " fired early";
        }

    });
}

// Exact and slack sleeps coexist without firing early. Wall-clock wake latency also includes
// scheduler and host delays; the quantization bound is checked with virtual time below.
//
TEST_P(TimerIntegrationTest, MixedSlackAndExact)
{
    RunWithTimerMode(GetParam(), [](coop::Context* ctx)
    {
        constexpr int N = 32;
        std::atomic<int> failures{0};
        int completed = 0;

        for (int i = 0; i < N; i++)
        {
            const bool useSlack = (i % 2) == 0;
            const int64_t requestedUs = 3000 + i * 200;
            const int64_t slackUs = useSlack ? 1000 : 0;

            ctx->GetCooperator()->Spawn([&, requestedUs, slackUs](coop::Context* child)
            {
                auto t0 = std::chrono::steady_clock::now();
                auto r = coop::time::Sleep(child, std::chrono::microseconds(requestedUs),
                                           std::chrono::microseconds(slackUs));
                auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0).count();

                // Never early, regardless of slack.
                //
                if (r != coop::time::SleepResult::Ok || elapsed < requestedUs)
                {
                    failures++;
                }
                completed++;
            });
        }

        while (completed < N)
        {
            ctx->Yield(true);
        }
        EXPECT_EQ(failures.load(), 0);
    });
}

// Exercise the production Sleeper and timer service with a clock that advances only to queued
// deadlines. Host scheduling cannot contribute to this elapsed time, so the slack bound is exact.
//
TEST(TimerSlackTest, QuantizationAddsLessThanOneTick)
{
    RunWithTimerMode(coop::TimerMode::UserspaceQueue, [](coop::Context* ctx)
    {
        auto* co = ctx->GetCooperator();
        for (int64_t requestedUs : {1, 999, 1000, 1001, 3199, 3200})
        {
            for (int64_t slackUs : {0, 1000})
            {
                SCOPED_TRACE(::testing::Message()
                    << "requestedUs=" << requestedUs << " slackUs=" << slackUs);
                int64_t start = co->NowUs();
                auto result = coop::time::Sleep(ctx, std::chrono::microseconds(requestedUs),
                                               std::chrono::microseconds(slackUs));
                int64_t end = co->NowUs();
                ASSERT_EQ(result, coop::time::SleepResult::Ok);
                EXPECT_GE(end - start, requestedUs);
                if (slackUs == 0)
                {
                    EXPECT_EQ(end - start, requestedUs);
                }
                else
                {
                    EXPECT_LT(end - start, requestedUs + slackUs);
                    EXPECT_EQ(end % slackUs, 0);
                }
            }
        }
    }, true);
}

// Observe the relative timeout produced by Sleeper::Arm before the scheduler submits its SQE.
// QuantizedInterval reads the real clock, but for every clock value its output must add less than
// one slack interval. Checking the submitted timespec excludes host wake latency from the bound.
// The Sleeper destructor cancels and drains the operation after each observation.
//
TEST(TimerSlackTest, KernelTimeoutAddsLessThanOneTick)
{
    RunWithTimerMode(coop::TimerMode::KernelPerTimer, [](coop::Context* ctx)
    {
        auto* ring = ctx->GetCooperator()->GetUring()->Ring();
        for (int64_t requestedUs : {1, 999, 1000, 1001, 3199, 3200, 1'000'001})
        {
            for (int64_t slackUs : {0, 37, 1000})
            {
                SCOPED_TRACE(::testing::Message()
                    << "requestedUs=" << requestedUs << " slackUs=" << slackUs);
                coop::time::Sleeper sleeper(ctx, std::chrono::microseconds(requestedUs),
                                           std::chrono::microseconds(slackUs));
                ASSERT_TRUE(sleeper.Arm());
                const auto& sqe = ring->sq.sqes[(ring->sq.sqe_tail - 1) & ring->sq.ring_mask];
                ASSERT_EQ(sqe.opcode, IORING_OP_TIMEOUT);
                const auto* timeout = reinterpret_cast<const __kernel_timespec*>(sqe.addr);
                const int64_t intervalUs = timeout->tv_sec * 1'000'000 + timeout->tv_nsec / 1000;
                EXPECT_EQ(timeout->tv_nsec % 1000, 0);
                EXPECT_GE(intervalUs, requestedUs);
                if (slackUs == 0)
                {
                    EXPECT_EQ(intervalUs, requestedUs);
                }
                else
                {
                    EXPECT_LT(intervalUs, requestedUs + slackUs);
                }
            }
        }
    });
}

// A context killed mid-sleep wakes with Killed, and its deadline is cleanly removed from the queue
// by the Sleeper destructor — exercised alongside other live sleeps so the removal is an interior
// one, not just a min pop.
//
TEST_P(TimerIntegrationTest, KillMidSleepRemovesFromQueue)
{
    RunWithTimerMode(GetParam(), [](coop::Context* ctx)
    {
        coop::Context::Handle victim;
        coop::time::SleepResult victimResult = coop::time::SleepResult::Ok;
        bool victimDone = false;

        // A few long-lived background sleeps so the killed sleep is not the only node in the queue.
        //
        int bgCompleted = 0;
        for (int i = 0; i < 4; i++)
        {
            ctx->GetCooperator()->Spawn([&](coop::Context* child)
            {
                coop::time::Sleep(child, 30ms);
                bgCompleted++;
            });
        }

        ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            victimResult = coop::time::Sleep(child, std::chrono::seconds(60));
            victimDone = true;
        }, &victim);

        // Let everything register and block.
        //
        for (int i = 0; i < 4; i++) ctx->Yield(true);

        victim.Kill();

        while (!victimDone || bgCompleted < 4)
        {
            ctx->Yield(true);
        }

        EXPECT_EQ(victimResult, coop::time::SleepResult::Killed);
        EXPECT_EQ(bgCompleted, 4);          // the kill did not disturb the other sleeps
    });
}

// Contended timed CoordinateWith / CoordinateWithKill where a user Coordinator or Signal wins
// before the timeout expires. Under UserspaceQueue, arming and cancelling the timeout performs
// zero Handle IO submissions.
//
TEST_P(TimerIntegrationTest, ContendedCoordinateWithUserWinsBeforeTimeout)
{
    const auto mode = GetParam();
    RunWithTimerMode(mode, [mode](coop::Context* ctx)
    {
        coop::Coordinator coord(ctx);
        const size_t submitsBefore = ctx->m_statistics.ioSubmits;

        ctx->GetCooperator()->Spawn([&](coop::Context* releaser)
        {
            coop::time::Sleep(releaser, 5ms);
            coord.Release(releaser, false);
        });

        auto r1 = coop::CoordinateWith(ctx, &coord, 5s);
        EXPECT_FALSE(r1.TimedOut());
        EXPECT_FALSE(r1.Error());
        EXPECT_EQ(r1.index, 0u);
        EXPECT_EQ(r1.coordinator, &coord);
        EXPECT_TRUE(coord.IsHeld());

        if (mode == coop::TimerMode::UserspaceQueue)
        {
            EXPECT_EQ(ctx->m_statistics.ioSubmits, submitsBefore);
        }

        // Repeat with CoordinateWithKill over a contended Coordinator and a Signal notified first.
        //
        coop::Signal sig(ctx);
        ctx->GetCooperator()->Spawn([&](coop::Context* notifier)
        {
            coop::time::Sleep(notifier, 5ms);
            sig.Notify(notifier, false);
        });

        auto r2 = coop::CoordinateWithKill(ctx, &coord, &sig, 5s);
        EXPECT_FALSE(r2.Killed());
        EXPECT_FALSE(r2.TimedOut());
        EXPECT_FALSE(r2.Error());
        EXPECT_EQ(r2.index, 1u);
        EXPECT_NE(r2.coordinator, nullptr);

        if (mode == coop::TimerMode::UserspaceQueue)
        {
            EXPECT_EQ(ctx->m_statistics.ioSubmits, submitsBefore);
        }

        // Signal remains reset and reusable after winning on the contended timeout path.
        //
        auto r3 = coop::CoordinateWith(ctx, &sig, 1s);
        EXPECT_FALSE(r3.TimedOut());
        EXPECT_EQ(r3.index, 0u);

        coord.Release(ctx, false);
    });
}

// Contended timed CoordinateWith and CoordinateWithKill both report TimedOut() (not Killed()) and
// honor the never-early covenant under both timer modes.
//
TEST_P(TimerIntegrationTest, ContendedCoordinateWithTimeoutFires)
{
    RunWithTimerMode(GetParam(), [](coop::Context* ctx)
    {
        coop::Coordinator held(ctx);

        auto t0 = std::chrono::steady_clock::now();
        auto r1 = coop::CoordinateWith(ctx, &held, 20ms);
        auto elapsed1 = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - t0).count();

        EXPECT_TRUE(r1.TimedOut());
        EXPECT_FALSE(r1.Error());
        EXPECT_EQ(r1.coordinator, nullptr);
        EXPECT_GE(elapsed1, 20'000);

        auto t1 = std::chrono::steady_clock::now();
        auto r2 = coop::CoordinateWithKill(ctx, &held, 20ms);
        auto elapsed2 = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - t1).count();

        EXPECT_TRUE(r2.TimedOut());
        EXPECT_FALSE(r2.Killed());
        EXPECT_FALSE(r2.Error());
        EXPECT_FALSE(ctx->IsKilled());
        EXPECT_GE(elapsed2, 20'000);

        held.Release(ctx, false);
    });
}

// Contended CoordinateWithKill with explicit timeout and with SetDeadlineIn: covers kill beating
// timeout, deadline expiry killing with KillCause::Deadline, and user coordinator beating an
// active deadline under both timer modes.
//
TEST_P(TimerIntegrationTest, ContendedCoordinateWithKillAndDeadline)
{
    RunWithTimerMode(GetParam(), [](coop::Context* ctx)
    {
        coop::Coordinator held(ctx);

        // Background sleep keeps the timer queue populated so cancellations exercise interior
        // heap removal under UserspaceQueue.
        //
        bool bgDone = false;
        ctx->GetCooperator()->Spawn([&](coop::Context* bg)
        {
            EXPECT_EQ(coop::time::Sleep(bg, 30ms), coop::time::SleepResult::Ok);
            bgDone = true;
        });

        // 1. Kill wins over both explicit-timeout CoordinateWithKill and deadline-bounded
        //    CoordinateWithKill.
        //
        coop::Context::Handle timedVictim;
        bool timedKilled = false;
        coop::KillCause timedCause = coop::KillCause::None;
        bool timedDone = false;

        ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            auto r = coop::CoordinateWithKill(child, &held, 60s);
            timedKilled = r.Killed();
            timedCause = child->WhyKilled();
            timedDone = true;
        }, &timedVictim);

        coop::Context::Handle deadlineKillVictim;
        bool deadlineKillResult = false;
        coop::KillCause deadlineKillCause = coop::KillCause::None;
        bool deadlineKillDone = false;

        ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            child->SetDeadlineIn(60s);
            auto r = coop::CoordinateWithKill(child, &held);
            deadlineKillResult = r.Killed();
            deadlineKillCause = child->WhyKilled();
            deadlineKillDone = true;
        }, &deadlineKillVictim);

        for (int i = 0; i < 4; i++) ctx->Yield(true);

        timedVictim.Kill();
        deadlineKillVictim.Kill(coop::KillCause::Drain);

        while (!timedDone || !deadlineKillDone)
        {
            ctx->Yield(true);
        }

        EXPECT_TRUE(timedKilled);
        EXPECT_EQ(timedCause, coop::KillCause::Kill);
        EXPECT_TRUE(deadlineKillResult);
        EXPECT_EQ(deadlineKillCause, coop::KillCause::Drain);

        // 2. Expiring SetDeadlineIn on contended CoordinateWithKill kills with KillCause::Deadline.
        //
        bool expiredKilled = false;
        coop::KillCause expiredCause = coop::KillCause::None;
        bool expiredDone = false;

        ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            child->SetDeadlineIn(20ms);
            auto r = coop::CoordinateWithKill(child, &held);
            expiredKilled = r.Killed();
            expiredCause = child->WhyKilled();
            expiredDone = true;
        });

        while (!expiredDone)
        {
            ctx->Yield(true);
        }

        EXPECT_TRUE(expiredKilled);
        EXPECT_EQ(expiredCause, coop::KillCause::Deadline);

        // 3. User coordinator released before SetDeadlineIn expires wakes cleanly without kill.
        //
        coop::Coordinator gate(ctx);
        bool gateAcquired = false;
        bool gateChildAlive = false;
        bool gateDone = false;

        ctx->GetCooperator()->Spawn([&](coop::Context* waiter)
        {
            waiter->SetDeadlineIn(5s);
            auto r = coop::CoordinateWithKill(waiter, &gate);
            gateAcquired = (r == &gate) && !r.Killed();
            gateChildAlive = !waiter->IsKilled();
            if (r == &gate)
            {
                gate.Release(waiter, false);
            }
            gateDone = true;
        });

        ctx->GetCooperator()->Spawn([&](coop::Context* releaser)
        {
            coop::time::Sleep(releaser, 5ms);
            gate.Release(releaser, false);
        });

        while (!gateDone || !bgDone)
        {
            ctx->Yield(true);
        }

        EXPECT_TRUE(gateAcquired);
        EXPECT_TRUE(gateChildAlive);
        EXPECT_TRUE(bgDone);

        held.Release(ctx, false);
    });
}

// Under virtualTime, timed CoordinateWith, CoordinateWithKill, and SetDeadlineIn register on the
// cooperator's userspace timer queue and advance the virtual clock without waiting in wall time.
//
TEST(TimerVirtualTimeTest, CoordinateWithTimeoutAdvancesVirtualClock)
{
    auto wallStart = std::chrono::steady_clock::now();

    RunWithTimerMode(coop::TimerMode::UserspaceQueue, [](coop::Context* ctx)
    {
        auto* co = ctx->GetCooperator();
        coop::Coordinator held(ctx);

        const int64_t t0 = co->VirtualNowUs();
        auto r1 = coop::CoordinateWith(ctx, &held, std::chrono::seconds(30));
        const int64_t t1 = co->VirtualNowUs();
        EXPECT_TRUE(r1.TimedOut());
        EXPECT_EQ(t1 - t0, 30'000'000);

        auto r2 = coop::CoordinateWithKill(ctx, &held, std::chrono::seconds(15));
        const int64_t t2 = co->VirtualNowUs();
        EXPECT_TRUE(r2.TimedOut());
        EXPECT_FALSE(r2.Killed());
        EXPECT_FALSE(ctx->IsKilled());
        EXPECT_EQ(t2 - t1, 15'000'000);

        // Context deadline expiry advances virtual clock by the exact 20s deadline budget.
        //
        bool childExpired = false;
        coop::KillCause childCause = coop::KillCause::None;
        coop::Signal childDone(ctx);
        co->Spawn([&](coop::Context* child)
        {
            child->SetDeadlineIn(std::chrono::seconds(20));
            auto r = coop::CoordinateWithKill(child, &held);
            childExpired = r.Killed();
            childCause = child->WhyKilled();
            childDone.Notify(child, false);
        });
        childDone.Wait(ctx);
        EXPECT_TRUE(childExpired);
        EXPECT_EQ(childCause, coop::KillCause::Deadline);
        const int64_t t3 = co->VirtualNowUs();
        EXPECT_EQ(t3 - t2, 20'000'000);

        // User coordinator released at +5s cancels a +60s CoordinateWith timeout at +5s.
        //
        co->Spawn([&](coop::Context* releaser)
        {
            coop::time::Sleep(releaser, std::chrono::seconds(5));
            held.Release(releaser, false);
        });

        auto r3 = coop::CoordinateWith(ctx, &held, std::chrono::seconds(60));
        const int64_t t4 = co->VirtualNowUs();
        EXPECT_FALSE(r3.TimedOut());
        EXPECT_EQ(r3.coordinator, &held);
        EXPECT_EQ(t4 - t3, 5'000'000);

        held.Release(ctx, false);
    }, /*virtualTime=*/true);

    auto wallElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - wallStart).count();
    EXPECT_LT(wallElapsedMs, 2000);
}
