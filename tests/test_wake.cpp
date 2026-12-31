#include <gtest/gtest.h>
#include <dirent.h>
#include <unistd.h>
#include <cstring>
#include <cstdio>
#include <optional>
#include "coop/continuation.h"
#include "coop/cooperator.h"

namespace
{
int Eventfds()
{
    int count = 0;
    DIR* dir = opendir("/proc/self/fd");
    if (!dir)
        return -1;
    while (auto* entry = readdir(dir))
    {
        char path[128], target[128];
        snprintf(path, sizeof(path), "/proc/self/fd/%s", entry->d_name);
        ssize_t len = readlink(path, target, sizeof(target) - 1);
        if (len < 0)
            continue;
        target[len] = 0;
        if (strstr(target, "eventfd"))
            ++count;
    }
    closedir(dir);
    return count;
}

template<typename Config>
void EnableTiered(Config& config)
{
    // Allows the resource regression to run against releases predating this option.
    if constexpr (requires { config.tieredWake; })
        config.tieredWake = true;
}
} // namespace

TEST(TieredWakeTest, OptInCreatesEventfdOnlyForFallback)
{
    int before = Eventfds();
    ASSERT_GE(before, 0);
    auto config = coop::s_defaultCooperatorConfiguration;
    EnableTiered(config);
    coop::Cooperator co(config);
    EXPECT_EQ(Eventfds(), before + (co.WakeUsesMsgRing() ? 0 : 1));
}

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>
#include "coop/detail/doorbell.h"
#include "coop/thread.h"
#include "coop/cooperate.h"
#include "coop/countdown_latch.h"
#include "coop/io/read.h"
#include "coop/io/descriptor.h"
#include "coop/time/sleep.h"
#include "coop/io/timeout.h"

TEST(DoorbellTest, NotificationBeforeColdInvalidatesSnapshot)
{
    coop::detail::Doorbell bell;
    auto expected = bell.Snapshot();
    EXPECT_EQ(bell.Notify(), coop::detail::WakeTier::Hot);
    EXPECT_FALSE(bell.Enter(expected, coop::detail::WakeTier::Cold));
    EXPECT_EQ(bell.Snapshot(), 4u);
}

TEST(DoorbellTest, ColdBeforeNotificationRequiresKernelMessage)
{
    coop::detail::Doorbell bell;
    auto expected = bell.Snapshot();
    ASSERT_TRUE(bell.Enter(expected, coop::detail::WakeTier::Cold));
    EXPECT_EQ(bell.Notify(), coop::detail::WakeTier::Cold);
    bell.Hot();
    EXPECT_EQ(bell.Snapshot(), 4u);
}

TEST(DoorbellTest, MonitorRechecksNotificationBeforeWaiting)
{
    coop::detail::Doorbell bell;
    auto expected = bell.Snapshot();
    ASSERT_TRUE(bell.Enter(expected, coop::detail::WakeTier::SemiCold));
    bool waited = false;
    coop::detail::MonitorThenWait(
        bell, 1, [&] { EXPECT_EQ(bell.Notify(), coop::detail::WakeTier::SemiCold); },
        [&] { waited = true; });
    EXPECT_FALSE(waited);
    coop::detail::MonitorThenWait(
        bell, bell.Snapshot(), [] {}, [&] { waited = true; });
    EXPECT_TRUE(waited);
}

TEST(DoorbellTest, ConcurrentColdHandshakeHasNoStoreOnlyLostWake)
{
    coop::detail::Doorbell bell;
    std::atomic<int> phase{0};
    std::atomic<bool> message{false};
    std::thread producer(
        [&]
        {
            for (int i = 1; i <= 20000; ++i)
            {
                while (phase.load() != i)
                    std::this_thread::yield();
                message.store(bell.Notify() == coop::detail::WakeTier::Cold);
                phase.store(-i);
            }
        });
    for (int i = 1; i <= 20000; ++i)
    {
        auto expected = bell.Snapshot();
        phase.store(i);
        bool parked = bell.Enter(expected, coop::detail::WakeTier::Cold);
        while (phase.load() != -i)
            std::this_thread::yield();
        if (parked)
            EXPECT_TRUE(message.load());
        bell.Hot();
    }
    producer.join();
    EXPECT_EQ(bell.Snapshot(), 80000u);
}

namespace
{
struct RunningTiered
{
    coop::Cooperator co;
    coop::Thread thread;
    explicit RunningTiered(uint32_t hot = 1, uint32_t semi = 10)
        : co(Config(hot, semi)), thread(&co)
    {
    }
    ~RunningTiered() { co.Shutdown(); }
    static coop::CooperatorConfiguration Config(uint32_t hot, uint32_t semi)
    {
        auto config = coop::s_defaultCooperatorConfiguration;
        config.tieredWake = true;
        config.wakeHotUs = hot;
        config.wakeSemiColdUs = semi;
        return config;
    }
};

bool AwaitCold(coop::Cooperator& co)
{
    auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < end)
    {
        if (co.WakeState() == coop::detail::WakeTier::Cold)
            return true;
        std::this_thread::yield();
    }
    return false;
}
} // namespace

TEST(TieredWakeTest, PrelaunchAndRepeatedColdSubmit)
{
    alarm(20);
    auto config = RunningTiered::Config(0, 0);
    coop::Cooperator co(config);
    int count = 0;
    ASSERT_TRUE(co.Submit([&](coop::Context*) { ++count; }));
    {
        coop::Thread thread(&co);
        for (int i = 0; i < 500; ++i)
        {
            EXPECT_TRUE(AwaitCold(co));
            EXPECT_TRUE(co.SubmitSync([&](coop::Context*) { ++count; }));
        }
        co.Shutdown();
    }
    EXPECT_EQ(count, 501);
    EXPECT_FALSE(co.SubmitSync([](coop::Context*) {}));
    alarm(0);
}

TEST(TieredWakeTest, ConcurrentProducersAndShutdown)
{
    alarm(20);
    std::atomic<int> count{0};
    {
        RunningTiered running;
        std::vector<std::thread> producers;
        for (int p = 0; p < 4; ++p)
            producers.emplace_back(
                [&]
                {
                    for (int i = 0; i < 250; ++i)
                        EXPECT_TRUE(running.co.SubmitSync([&](coop::Context*) { ++count; }));
                });
        for (auto& producer : producers)
            producer.join();
    }
    EXPECT_EQ(count.load(), 1000);
    alarm(0);
}

TEST(TieredWakeTest, CrossThreadKillAndShutdownDrainCancellation)
{
    alarm(20);
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    for (bool shutdown : {false, true})
    {
        coop::Context::Handle handle;
        std::atomic<int> result{0};
        {
            RunningTiered running(0, 0);
            ASSERT_TRUE(running.co.SubmitSync(
                [&](coop::Context*)
                {
                    running.co.Spawn(
                        [&](coop::Context* child)
                        {
                            // Keep the read alive after the submitting parent returns.
                            child->Detach();
                            coop::io::Descriptor desc(coop::io::borrowed, fds[0]);
                            char byte;
                            result.store(coop::io::ReadKill(desc, &byte, 1));
                        },
                        &handle);
                }));
            EXPECT_TRUE(AwaitCold(running.co));
            EXPECT_EQ(result.load(), 0);
            if (shutdown)
                running.co.Shutdown();
            else
                handle.Kill();
            // Observe completion before scope exit can provide a shutdown wake.
            auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (result.load() == 0 && std::chrono::steady_clock::now() < end)
                std::this_thread::yield();
            EXPECT_EQ(result.load(), -ECANCELED);
        }
        EXPECT_EQ(result.load(), -ECANCELED);
    }
    close(fds[0]);
    close(fds[1]);
    alarm(0);
}

TEST(TieredWakeTest, CooperateReplyAcrossColdOwners)
{
    alarm(20);
    RunningTiered target(0, 0);
    RunningTiered caller(0, 0);
    std::atomic<bool> ran{false};
    EXPECT_TRUE(caller.co.SubmitSync(
        [&](coop::Context* ctx)
        {
            coop::CooperateHandle handle(ctx);
            EXPECT_TRUE(target.co.Cooperate([&](coop::Context*) { ran.store(true); }, &handle));
            EXPECT_TRUE(handle.Wait(ctx));
        }));
    EXPECT_TRUE(ran.load());
    alarm(0);
}

TEST(TieredWakeTest, ShutdownCleanupCanStillParkInKernel)
{
    alarm(20);
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    std::atomic<bool> cleanup{false};
    std::atomic<int> result{0};
    {
        RunningTiered running(0, 0);
        ASSERT_TRUE(running.co.Submit(
            [&](coop::Context* ctx)
            {
                ctx->GetKilledSignal()->Wait(ctx);
                cleanup.store(true);
                coop::io::Descriptor desc(coop::io::borrowed, fds[0]);
                char byte;
                result.store(coop::io::Read(desc, &byte, 1));
            }));
        EXPECT_TRUE(AwaitCold(running.co));
        running.co.Shutdown();
        while (!cleanup.load())
            std::this_thread::yield();
        EXPECT_TRUE(AwaitCold(running.co));
        char byte = 1;
        EXPECT_EQ(write(fds[1], &byte, 1), 1);
    }
    EXPECT_EQ(result.load(), 1);
    close(fds[0]);
    close(fds[1]);
    alarm(0);
}

TEST(TieredWakeTest, ProducersRaceShutdownAndLateSubmissionsAreRejected)
{
    alarm(20);
    for (int round = 0; round < 25; ++round)
    {
        RunningTiered running(0, 0);
        std::atomic<int> attempts{0};
        std::vector<std::thread> producers;
        for (int p = 0; p < 4; ++p)
            producers.emplace_back(
                [&]
                {
                    for (int i = 0; i < 1000; ++i)
                    {
                        ++attempts;
                        if (!running.co.SubmitSync([](coop::Context*) {}))
                            break;
                    }
                });
        while (attempts.load() < 16)
            std::this_thread::yield();
        running.co.Shutdown();
        for (auto& producer : producers)
            producer.join();
        EXPECT_FALSE(running.co.SubmitSync([](coop::Context*) {}));
    }
    alarm(0);
}

// Exercise the scheduler idle boundary directly so the obsolete CQE cannot be consumed by
// an earlier outer-loop poll. The only test seam is private scheduler access; real timers,
// the real ring, and the ordinary tiered polling/blocking implementation remain in use.
namespace coop
{
struct TieredWakeTestAccess
{
    static Context* SubmissionDrainer(Cooperator& co)
    {
        Context* drainer = nullptr;
        co.m_contexts.Visit(
            [&](Context* ctx)
            {
                if (strcmp(ctx->GetName(), "SubmissionDrainer") == 0)
                    drainer = ctx;
                return true;
            });
        return drainer;
    }
    static void FailNextStackAllocation(Cooperator& co)
    {
        co.m_stackPool.FailNextAllocationForTesting();
    }
    static void Arm(Cooperator& co) { co.ArmNearestTimer(); }
    static void Wait(Cooperator& co)
    {
        Context::Handle drainer;
        co.WaitTiered(false, drainer);
    }
    static void WaitDuringShutdown(Cooperator& co)
    {
        Context::Handle drainer;
        co.WaitTiered(true, drainer);
    }
    static void Service(Cooperator& co) { co.ServiceExpiredTimers(); }
    static uint64_t EventfdWakeWrites(Cooperator const& co)
    {
        return co.m_eventfdWakeWrites.load(std::memory_order_relaxed);
    }
    static bool IsEventfdParked(Cooperator const& co)
    {
        return co.m_eventfdParked.load(std::memory_order_seq_cst);
    }
    static void SetEventfdParkedForTesting(Cooperator& co, bool parked)
    {
        co.m_eventfdParked.store(parked, std::memory_order_seq_cst);
    }
    static SubmissionEntry* SubmissionStackHead(Cooperator const& co)
    {
        return co.m_submissionStack.load(std::memory_order_acquire);
    }
    static uint64_t WakeRingAuxiliarySends(Cooperator const& co)
    {
        return co.m_wakeRing.AuxiliarySendCount();
    }
};
} // namespace coop

TEST(TieredWakeTest, CancelledEarliestTimerRearmsBeforeCold)
{
    alarm(10);
    auto config = RunningTiered::Config(100, 0);
    config.timerMode = coop::TimerMode::UserspaceQueue;
    coop::Cooperator co(config);
    std::atomic<bool> finished{false};
    std::atomic<bool> rescued{false};
    {
        coop::Thread thread(&co);
        ASSERT_TRUE(co.Submit(
            [&](coop::Context* ctx)
            {
                co.GetUring()->Poll(); // Drain the submission wake before creating either timer.
                coop::time::Sleeper later(ctx, std::chrono::seconds(1));
                ASSERT_TRUE(later.Arm());
                {
                    coop::time::Sleeper earlier(ctx, std::chrono::milliseconds(1));
                    ASSERT_TRUE(earlier.Arm());
                    coop::TieredWakeTestAccess::Arm(co);
                    co.GetUring()->Submit(); // Submit A without dispatching its expiry.
                }
                // No sleeper is due when this obsolete CQE arrives. Make it pending immediately
                // before the idle boundary so ready() consumes it, rather than the outer loop.
                while (!co.GetUring()->HasPendingCompletions())
                    std::this_thread::yield();
                coop::TieredWakeTestAccess::Wait(co);
                EXPECT_FALSE(rescued.load());
                EXPECT_TRUE(later.Wait());
                finished.store(true);
                co.Shutdown();
            }));
        auto end = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!finished.load() && std::chrono::steady_clock::now() < end)
            std::this_thread::yield();
        if (!finished.load())
        {
            rescued.store(true);
            co.Shutdown(); // Bound the broken implementation's hang and join safely.
        }
    }
    EXPECT_TRUE(finished.load());
    EXPECT_FALSE(rescued.load());
    alarm(0);
}

namespace
{
bool denyMsgRingProbe = false; // Set only while constructing a test cooperator.
}

extern "C" int __real_io_uring_register_probe(io_uring*, io_uring_probe*, unsigned);
__attribute__((no_sanitize("thread")))
extern "C" int __wrap_io_uring_register_probe(io_uring* ring, io_uring_probe* probe, unsigned count)
{
    if (denyMsgRingProbe)
    {
        probe->ops_len = 0;
        return 0;
    }
    return __real_io_uring_register_probe(ring, probe, count);
}

TEST(TieredWakeTest, UnsupportedMsgRingUsesEventfdForColdSubmitCancelAndShutdown)
{
    alarm(20);
    int before = Eventfds();
    ASSERT_GE(before, 0);
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    {
        auto config = RunningTiered::Config(0, 0);
        config.wakeDiagnostics = true;
        denyMsgRingProbe = true;
        coop::Cooperator co(config);
        denyMsgRingProbe = false;
        EXPECT_FALSE(co.WakeUsesMsgRing());
        EXPECT_EQ(Eventfds(), before + 1);
        int count = 0;
        EXPECT_TRUE(co.Submit([&](coop::Context*) { ++count; }));
        {
            coop::Context::Handle handles[2];
            coop::Thread thread(&co);
            for (int i = 0; i < 128; ++i)
            {
                EXPECT_TRUE(AwaitCold(co));
                auto cold = co.WakeCount(coop::detail::WakeTier::Cold);
                EXPECT_TRUE(co.SubmitSync([&](coop::Context*) { ++count; }));
                EXPECT_GT(co.WakeCount(coop::detail::WakeTier::Cold), cold);
            }
            for (int pass = 0; pass < 2; ++pass)
            {
                bool const shutdown = pass == 1;
                auto& handle = handles[pass];
                std::atomic<int> result{0};
                EXPECT_TRUE(co.SubmitSync(
                    [&](coop::Context*)
                    {
                        co.Spawn(
                            [&](coop::Context* child)
                            {
                                child->Detach(); // Keep the read alive after its submitting parent.
                                coop::io::Descriptor desc(coop::io::borrowed, fds[0]);
                                char byte;
                                result.store(coop::io::ReadKill(desc, &byte, 1));
                            },
                            &handle);
                    }));
                EXPECT_TRUE(AwaitCold(co));
                auto cold = co.WakeCount(coop::detail::WakeTier::Cold);
                EXPECT_EQ(result.load(), 0);
                if (shutdown)
                    co.Shutdown();
                else
                    handle.Kill();
                auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
                while (result.load() == 0 && std::chrono::steady_clock::now() < end)
                    std::this_thread::yield();
                EXPECT_EQ(result.load(), -ECANCELED);
                EXPECT_GT(co.WakeCount(coop::detail::WakeTier::Cold), cold);
                if (!shutdown)
                    EXPECT_TRUE(co.SubmitSync([](coop::Context*) {}));
            }
        }
        EXPECT_EQ(count, 129);
        EXPECT_FALSE(co.SubmitSync([](coop::Context*) {}));
    }
    EXPECT_EQ(Eventfds(), before);
    close(fds[0]);
    close(fds[1]);
    alarm(0);
}

TEST(TieredWakeDeathTest, EventfdReplyRemainsWakeableDuringShutdown)
{
    // Isolate a lost-wake hang without introducing unrelated rescue IO. Success
    // requires ordinary teardown before the process alarm.
    ASSERT_EXIT(
        {
            alarm(5);
            for (int backend : {0, 1, 2}) // Legacy eventfd, forced fallback, normal tiered.
                for (bool nativeCleanup : {false, true})
                {
                    auto config = RunningTiered::Config(0, 0);
                    config.tieredWake = backend != 0;
                    config.timerMode = coop::TimerMode::UserspaceQueue;
                    denyMsgRingProbe = backend == 1;
                    coop::Cooperator caller(config);
                    denyMsgRingProbe = false;
                    coop::Cooperator target;
                    std::atomic<bool> started{false};
                    std::atomic<bool> dispatched{false};
                    std::atomic<bool> killed{false};
                    std::atomic<bool> finished{false};
                    {
                        coop::Thread callerThread(&caller);
                        EXPECT_TRUE(caller.Submit(
                            [&](coop::Context* ctx)
                            {
                                coop::CooperateHandle handle(ctx);
                                started.store(true);
                                if (nativeCleanup)
                                {
                                    ctx->GetKilledSignal()->Wait(ctx);
                                    // Counted IO may finish before cleanup dispatches.
                                    coop::Coordinator delay;
                                    coop::io::Handle cleanup(ctx, caller.GetUring(), &delay);
                                    EXPECT_TRUE(coop::io::Timeout(
                                        cleanup, std::chrono::milliseconds(50)));
                                    EXPECT_EQ(cleanup.Wait(), -ETIME);
                                }
                                EXPECT_TRUE(target.Cooperate([](coop::Context*) {}, &handle));
                                dispatched.store(true);
                                if (!nativeCleanup)
                                    ctx->GetKilledSignal()->Wait(ctx);
                                killed.store(true);
                                EXPECT_TRUE(handle.Wait(ctx));
                                finished.store(true);
                            }));
                        while (!started.load())
                            std::this_thread::yield();
                        caller.Shutdown();
                        while (!dispatched.load() || !killed.load())
                            std::this_thread::yield();
                        // Let the killed drainer retire on the broken implementation.
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                        coop::Thread targetThread(&target);
                        auto end =
                            std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
                        while (!finished.load() && std::chrono::steady_clock::now() < end)
                            std::this_thread::yield();
                        EXPECT_TRUE(finished.load());
                        target.Shutdown();
                    }
                    EXPECT_TRUE(finished.load());
                }
            std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

TEST(TieredWakeDeathTest, PassiveTimersDoNotHoldShutdownOpen)
{
    ASSERT_EXIT(
        {
            alarm(5);
            for (int backend : {0, 1, 2})
            {
                auto config = RunningTiered::Config(0, 0);
                config.tieredWake = backend != 0;
                config.timerMode = coop::TimerMode::UserspaceQueue;
                denyMsgRingProbe = backend == 1;
                coop::Cooperator co(config);
                denyMsgRingProbe = false;
                coop::time::TimerNode timer;
                coop::Coordinator expiry;
                {
                    coop::Thread thread(&co);
                    EXPECT_TRUE(co.SubmitSync(
                        [&](coop::Context*)
                        {
                            EXPECT_TRUE(expiry.TryAcquire());
                            co.RegisterTimer(&timer, co.NowUs() + INT64_C(3600000000), &expiry);
                        }));
                    co.Shutdown();
                }
                // Metadata owners cancel their passive registrations after join.
                co.CancelTimer(&timer);
            }
            std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

TEST(TieredWakeTest, PreparedTimerKeepsDeadlineAcrossBusyWork)
{
    alarm(10);
    auto config = RunningTiered::Config(100, 0);
    config.timerMode = coop::TimerMode::UserspaceQueue;
    coop::Cooperator co(config);
    {
        coop::Thread thread(&co);
        ASSERT_TRUE(co.Submit(
            [&](coop::Context* ctx)
            {
                auto start = std::chrono::steady_clock::now();
                coop::time::Sleeper sleeper(ctx, std::chrono::milliseconds(500));
                ASSERT_TRUE(sleeper.Arm());
                coop::TieredWakeTestAccess::Service(co);
                // Hold the prepared SQE for 300 ms of ordinary non-yielding application work.
                while (std::chrono::steady_clock::now() - start < std::chrono::milliseconds(300))
                    std::this_thread::yield();
                EXPECT_TRUE(sleeper.Wait());
                auto elapsed = std::chrono::steady_clock::now() - start;
                EXPECT_GE(elapsed, std::chrono::milliseconds(500));
                EXPECT_LT(elapsed, std::chrono::milliseconds(700));
                co.Shutdown();
            }));
    }
    alarm(0);
}


namespace
{
bool AwaitKernelPark(coop::Cooperator& co)
{
    auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < end)
    {
        char path[128], wait[128] = {};
        snprintf(path, sizeof(path), "/proc/self/task/%d/wchan", co.Tid());
        if (FILE* file = fopen(path, "r"))
        {
            bool read = fgets(wait, sizeof(wait), file) != nullptr;
            fclose(file);
            if (read && strstr(wait, "io_cqring_wait"))
                return true;
        }
        std::this_thread::yield();
    }
    return false;
}

void QueueCleanup(coop::Coordinator& coord, int& remaining)
{
    EXPECT_TRUE(coord.TryAcquire());
    coord.ContinueDetached(
        [&](coop::Coordinator*)
        {
            if (--remaining)
                QueueCleanup(coord, remaining);
        });
    coord.Release(nullptr, false);
}

class ParkedShutdownDeathTest : public ::testing::TestWithParam<int>
{
};

TEST_P(ParkedShutdownDeathTest, QueuedDetachedCleanup)
{
    const int backend = GetParam();
    ASSERT_EXIT(
        {
            alarm(6);
            auto config = RunningTiered::Config(0, 0);
            config.tieredWake = backend != 0;
            denyMsgRingProbe = backend == 1;
            coop::Cooperator co(config);
            denyMsgRingProbe = false;
            coop::Coordinator cleanup;
            int remaining = 64;
            std::atomic<bool> queued{false};
            std::atomic<bool> shutdownRequested{false};
            {
                coop::Thread thread(&co);
                EXPECT_TRUE(co.SubmitSync([](coop::Context*) {}));
                EXPECT_TRUE(AwaitKernelPark(co));
                EXPECT_TRUE(co.Submit(
                    [&](coop::Context*)
                    {
                        co.m_drainBudget = 1;
                        // Publish cleanup before requesting shutdown, then leave it runnable
                        // across loop boundaries. Its final drain wakes no application context.
                        QueueCleanup(cleanup, remaining);
                        queued.store(true);
                        while (!shutdownRequested.load())
                            std::this_thread::yield();
                    }));
                while (!queued.load())
                    std::this_thread::yield();
                co.Shutdown();
                shutdownRequested.store(true);
            }
            EXPECT_EQ(remaining, 0);
            std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

TEST_P(ParkedShutdownDeathTest, FinalCompletionOnlyWakesDetachedCleanup)
{
    const int backend = GetParam();
    // Both eventfd modes exercise retirement. The native MSG_RING backend has no drainer.
    if (backend == 2)
        GTEST_SKIP() << "MSG_RING has no eventfd read to retire";
    ASSERT_EXIT(
        {
            alarm(6);
            int fds[2];
            EXPECT_EQ(pipe(fds), 0);
            auto config = RunningTiered::Config(0, 0);
            config.tieredWake = backend != 0;
            denyMsgRingProbe = backend == 1;
            coop::Cooperator co(config);
            denyMsgRingProbe = false;
            coop::Coordinator completion;
            std::optional<coop::io::Handle> read;
            std::atomic<bool> killed{false};
            std::atomic<bool> finished{false};
            char byte = 0;
            {
                coop::Thread thread(&co);
                EXPECT_TRUE(co.SubmitSync(
                    [&](coop::Context*)
                    {
                        co.Spawn(
                            [&](coop::Context* ctx)
                            {
                                ctx->Detach();
                                ctx->GetKilledSignal()->Wait(ctx);
                                killed.store(true);
                            });
                        // Attribute the operation to the live drainer, which is retained while
                        // counted IO remains. No application context waits for this completion.
                        auto* owner = coop::TieredWakeTestAccess::SubmissionDrainer(co);
                        EXPECT_NE(owner, nullptr);
                        read.emplace(owner, co.GetUring(), &completion);
                        auto* sqe = co.GetUring()->GetSqe();
                        io_uring_prep_read(sqe, fds[0], &byte, 1, 0);
                        read->Submit(sqe);
                        completion.ContinueDetached(
                            [&](coop::Coordinator*)
                            {
                                EXPECT_EQ(read->Result(), 1);
                                finished.store(true);
                            });
                    }));
                EXPECT_TRUE(AwaitKernelPark(co));
                co.Shutdown();
                while (!killed.load())
                    std::this_thread::yield();
                // The cooperator must really park again during shutdown, with only the
                // native read and its own eventfd read outstanding. This write supplies the
                // final external CQE; there is no rescue Submit or second shutdown wake.
                EXPECT_TRUE(AwaitKernelPark(co));
                EXPECT_EQ(write(fds[1], "x", 1), 1);
            }
            EXPECT_TRUE(finished.load());
            EXPECT_EQ(byte, 'x');
            read.reset();
            close(fds[0]);
            close(fds[1]);
            std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

INSTANTIATE_TEST_SUITE_P(AllWakeBackends, ParkedShutdownDeathTest, ::testing::Values(0, 1, 2));
} // namespace

TEST(TieredWakeDeathTest, DrainerSpawnFailureRejectsQueuedWorkAndJoins)
{
    EXPECT_EXIT(
        {
            alarm(5);
            for (bool tiered : {false, true})
            {
                auto config = RunningTiered::Config(1, 10);
                config.tieredWake = tiered;
                denyMsgRingProbe = true;
                coop::Cooperator co(config);
                denyMsgRingProbe = false;
                EXPECT_FALSE(co.WakeUsesMsgRing());
                coop::TieredWakeTestAccess::FailNextStackAllocation(co);
                bool ran = false;
                EXPECT_TRUE(co.Submit([&](coop::Context*) { ran = true; }));
                {
                    coop::Thread thread(&co);
                    EXPECT_FALSE(co.SubmitSync([](coop::Context*) {}));
                    EXPECT_TRUE(co.IsShuttingDown());
                    co.Shutdown();
                }
                EXPECT_FALSE(ran);
                EXPECT_FALSE(co.Submit([](coop::Context*) {}));
            }
            _Exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

TEST_P(ParkedShutdownDeathTest, CountdownArrivalUsesRetainedWakeTransport)
{
    int const mode = GetParam();
    EXPECT_EXIT(
        {
            alarm(10);
            for (bool cancel : {false, true})
            {
                auto config = RunningTiered::Config(1, 10);
                config.tieredWake = mode != 0;
                config.wakeDiagnostics = true;
                denyMsgRingProbe = mode == 2;
                coop::Cooperator co(config);
                denyMsgRingProbe = false;
                coop::CountdownLatch latch(1);
                std::atomic<bool> registered{false};
                std::atomic<bool> cancelled{false};
                std::atomic<bool> finished{false};
                struct State
                {
                    std::atomic<bool>& registered;
                    std::atomic<bool>& cancelled;
                } state(registered, cancelled);
                EXPECT_TRUE(co.Submit(
                    [&](coop::Context* ctx)
                    {
                        auto status = latch.WaitKill(
                            ctx,
                            [](void* p, coop::CountdownLatch::WaitStatus)
                            { static_cast<State*>(p)->cancelled.store(true); },
                            &state,
                            [](void* p) { static_cast<State*>(p)->registered.store(true); });
                        EXPECT_EQ(status, cancel ? coop::CountdownLatch::WaitStatus::Killed
                                                 : coop::CountdownLatch::WaitStatus::Completed);
                        finished.store(true);
                        co.Shutdown();
                    }));
                {
                    coop::Thread thread(&co);
                    while (!registered.load())
                        std::this_thread::yield();
                    EXPECT_TRUE(AwaitKernelPark(co));
                    if (cancel)
                    {
                        co.Shutdown();
                        while (!cancelled.load())
                            std::this_thread::yield();
                        EXPECT_TRUE(AwaitKernelPark(co));
                    }
                    auto const cold = co.WakeCount(coop::detail::WakeTier::Cold);
                    latch.Arrive();
                    if (mode)
                        EXPECT_GT(co.WakeCount(coop::detail::WakeTier::Cold), cold);
                }
                EXPECT_TRUE(finished.load());
            }
            _Exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

namespace
{
// A timeout's teardown can suspend after coordination has selected completion.
// Inject the kill at its return boundary so the ordering is deterministic.
coop::Context* killAfterHandleCleanup = nullptr;
}
extern "C" void __real__ZN4coop2io6HandleD1Ev(coop::io::Handle*);
extern "C" void __wrap__ZN4coop2io6HandleD1Ev(coop::io::Handle* handle)
{
    __real__ZN4coop2io6HandleD1Ev(handle);
    if (killAfterHandleCleanup && coop::Self() == killAfterHandleCleanup)
    {
        auto* ctx = killAfterHandleCleanup;
        killAfterHandleCleanup = nullptr;
        ctx->KillSelf(coop::KillCause::Kill);
    }
}

TEST(CountdownLatchCancellationTest, KillAfterCompletionDuringTimeoutCleanup)
{
    coop::Cooperator co;
    {
        coop::Thread thread(&co);
        EXPECT_TRUE(co.SubmitSync(
            [&](coop::Context* ctx)
            {
                coop::CountdownLatch latch(1);
                uint32_t cancellations = 0;
                struct State
                {
                    coop::CountdownLatch& latch;
                    uint32_t& cancellations;
                } state{latch, cancellations};
                ctx->SetDeadlineIn(std::chrono::seconds(5));
                killAfterHandleCleanup = ctx;
                auto status = latch.WaitKill(
                    ctx,
                    [](void* p, coop::CountdownLatch::WaitStatus status)
                    {
                        EXPECT_EQ(status, coop::CountdownLatch::WaitStatus::Killed);
                        ++static_cast<State*>(p)->cancellations;
                    },
                    &state, [](void* p) { static_cast<State*>(p)->latch.Arrive(); });
                EXPECT_EQ(killAfterHandleCleanup, nullptr); // the destructor hook ran
                EXPECT_TRUE(ctx->IsKilled());
                EXPECT_EQ(status, coop::CountdownLatch::WaitStatus::Killed);
                EXPECT_EQ(cancellations, 1u);
                EXPECT_TRUE(latch.IsReady());
                killAfterHandleCleanup = nullptr;
            }));
        co.Shutdown();
    }
}

TEST_P(ParkedShutdownDeathTest, ShutdownDoesNotNeedAHelperStack)
{
    int const mode = GetParam();
    EXPECT_EXIT(
        {
            alarm(5);
            auto config = RunningTiered::Config(1, 10);
            config.tieredWake = mode != 0;
            denyMsgRingProbe = mode == 2;
            coop::Cooperator co(config);
            denyMsgRingProbe = false;
            coop::CountdownLatch latch(1);
            std::atomic<bool> cancelled{false};
            std::thread arrival(
                [&]
                {
                    while (!cancelled.load())
                        std::this_thread::yield();
                    latch.Arrive();
                });
            {
                coop::Thread thread(&co);
                EXPECT_TRUE(co.SubmitSync(
                    [&](coop::Context* ctx)
                    {
                        coop::TieredWakeTestAccess::FailNextStackAllocation(co);
                        co.Shutdown();
                        EXPECT_EQ(latch.WaitKill(
                                      ctx,
                                      [](void* p, coop::CountdownLatch::WaitStatus)
                                      { static_cast<std::atomic<bool>*>(p)->store(true); },
                                      &cancelled),
                                  coop::CountdownLatch::WaitStatus::Killed);
                    }));
            }
            arrival.join();
            _Exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

TEST(TieredWakeDeathTest, ShutdownQuiescenceDoesNotReparkWithoutPendingIO)
{
    {
        auto config = RunningTiered::Config(0, 0);
        coop::Cooperator probe(config);
        if (!probe.WakeUsesMsgRing())
            GTEST_SKIP() << "MSG_RING unavailable; eventfd retains a counted reader";
    }

    EXPECT_EXIT(
        {
            alarm(5);
            auto config = RunningTiered::Config(0, 0);
            coop::Cooperator co(config);
            if (co.WakeUsesMsgRing())
            {
                coop::Thread thread(&co);
                EXPECT_TRUE(co.SubmitSync(
                    [&](coop::Context*)
                    {
                        EXPECT_EQ(co.GetUring()->PendingOps(), 0u);
                        coop::TieredWakeTestAccess::WaitDuringShutdown(co);
                    }));
                co.Shutdown();
            }
            _Exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

TEST(TieredWakeTest, RuntimeContextCensusMatchesSelectedTransport)
{
    alarm(10);
    for (int mode : {0, 1, 2})
    {
        auto config = RunningTiered::Config(1, 10);
        config.tieredWake = mode != 0;
        denyMsgRingProbe = mode == 2;
        coop::Cooperator co(config);
        denyMsgRingProbe = false;
        {
            coop::Thread thread(&co);
            EXPECT_TRUE(co.SubmitSync(
                [&](coop::Context*)
                {
                    // The eventfd reader is a daemon runtime service: it exists exactly
                    // for that transport and is never counted as application work.
                    EXPECT_EQ(co.NonDaemonContexts(), 1u);
                    EXPECT_EQ(co.WakeContextCount(), co.WakeUsesMsgRing() ? 0u : 1u);
                }));
            co.Shutdown();
        }
        EXPECT_EQ(co.WakeContextCount(), 0u);
    }
    alarm(0);
}

TEST(EventfdParkWakeTest, BusyCooperatorElidesEventfdWrites)
{
    alarm(15);
    coop::Cooperator co;
    std::atomic<bool> spinnerRunning{false};
    std::atomic<bool> stopSpinner{false};
    std::atomic<uint32_t> notifications{0};

    struct ProbeNotification : coop::SubmissionEntry
    {
        std::atomic<uint32_t>* counter;
        explicit ProbeNotification(std::atomic<uint32_t>* c) : counter(c)
        {
            m_inline = true;
            m_invoke = [](coop::SubmissionEntry* e, coop::Context*)
            {
                static_cast<ProbeNotification*>(e)->counter->fetch_add(
                    1, std::memory_order_release);
            };
            m_destroy = [](coop::SubmissionEntry*) {};
        }
    };

    {
        coop::Thread thread(&co);
        ASSERT_TRUE(co.Submit([&](coop::Context* ctx)
        {
            spinnerRunning.store(true, std::memory_order_release);
            while (!stopSpinner.load(std::memory_order_acquire) && !ctx->IsKilled())
            {
                ctx->Yield(true);
            }
        }));

        while (!spinnerRunning.load(std::memory_order_acquire))
        {
            std::this_thread::yield();
        }
        EXPECT_FALSE(coop::TieredWakeTestAccess::IsEventfdParked(co));

        uint64_t const writesBefore = coop::TieredWakeTestAccess::EventfdWakeWrites(co);
        constexpr uint32_t kRounds = 256;
        for (uint32_t i = 0; i < kRounds; ++i)
        {
            ProbeNotification note(&notifications);
            uint32_t const expected = i + 1;
            ASSERT_TRUE(co.PostNotification(&note));
            while (notifications.load(std::memory_order_acquire) != expected)
            {
                std::this_thread::yield();
            }
        }
        uint64_t const writesAfter = coop::TieredWakeTestAccess::EventfdWakeWrites(co);
        EXPECT_EQ(writesAfter - writesBefore, 0u);

        stopSpinner.store(true, std::memory_order_release);
        co.Shutdown();
    }
    alarm(0);
}

TEST(EventfdParkWakeTest, PreLaunchSubmissionsDrainWithoutPreLaunchWakeWrite)
{
    alarm(10);
    coop::Cooperator co;
    std::atomic<int> executed{0};
    constexpr int kTasks = 16;
    for (int i = 0; i < kTasks; ++i)
    {
        ASSERT_TRUE(co.Submit([&](coop::Context*)
        {
            executed.fetch_add(1, std::memory_order_release);
        }));
    }
    EXPECT_EQ(coop::TieredWakeTestAccess::EventfdWakeWrites(co), 0u);

    {
        coop::Thread thread(&co);
        while (executed.load(std::memory_order_acquire) != kTasks)
        {
            std::this_thread::yield();
        }
        co.Shutdown();
    }
    EXPECT_EQ(executed.load(), kTasks);
    alarm(0);
}

TEST(EventfdParkWakeTest, ParkedCooperatorCoalescesConcurrentBatchToSingleEventfdWrite)
{
    alarm(10);
    coop::Cooperator co;
    coop::TieredWakeTestAccess::SetEventfdParkedForTesting(co, true);

    struct BatchNotification : coop::SubmissionEntry
    {
        std::atomic<int>* executed{nullptr};
        void Init(std::atomic<int>* counter)
        {
            executed = counter;
            m_inline = true;
            m_invoke = [](coop::SubmissionEntry* e, coop::Context*)
            {
                static_cast<BatchNotification*>(e)->executed->fetch_add(
                    1, std::memory_order_release);
            };
            m_destroy = [](coop::SubmissionEntry*) {};
        }
    };

    constexpr int kProducers = 4;
    constexpr int kPerProducer = 8;
    constexpr int kTotal = kProducers * kPerProducer;
    std::array<BatchNotification, kTotal> notes;
    std::atomic<int> executed{0};
    for (auto& note : notes)
    {
        note.Init(&executed);
    }

    std::vector<std::thread> threads;
    for (int p = 0; p < kProducers; ++p)
    {
        threads.emplace_back([&, p]
        {
            for (int i = 0; i < kPerProducer; ++i)
            {
                EXPECT_TRUE(co.PostNotification(&notes[p * kPerProducer + i]));
            }
        });
    }
    for (auto& t : threads)
    {
        t.join();
    }

    // All 32 concurrent notifications landed in one undrained parked batch -> 1 eventfd write.
    //
    EXPECT_EQ(coop::TieredWakeTestAccess::EventfdWakeWrites(co), 1u);
    coop::TieredWakeTestAccess::SetEventfdParkedForTesting(co, false);

    {
        coop::Thread thread(&co);
        while (executed.load(std::memory_order_acquire) != kTotal)
        {
            std::this_thread::yield();
        }
        EXPECT_TRUE(AwaitKernelPark(co));
        uint64_t const beforeSecondParkWake = coop::TieredWakeTestAccess::EventfdWakeWrites(co);

        // Verify DrainSubmissions cleared m_eventfdNotified so the next parked round wakes again.
        //
        EXPECT_TRUE(co.SubmitSync([](coop::Context*) {}));
        EXPECT_EQ(coop::TieredWakeTestAccess::EventfdWakeWrites(co), beforeSecondParkWake + 1);
        co.Shutdown();
    }
    alarm(0);
}

TEST(EventfdParkWakeTest, MultiProducerParkUnparkStressHasNoLostWakes)
{
    alarm(20);
    coop::Cooperator co;
    coop::Thread thread(&co);

    constexpr int kProducers = 4;
    constexpr int kPerProducer = 300;
    std::atomic<int> completed{0};

    struct SyncNotification : coop::SubmissionEntry
    {
        std::atomic<int>* completed;
        std::binary_semaphore done{0};
        explicit SyncNotification(std::atomic<int>* c) : completed(c)
        {
            m_inline = true;
            m_invoke = [](coop::SubmissionEntry* e, coop::Context*)
            {
                auto* self = static_cast<SyncNotification*>(e);
                self->completed->fetch_add(1, std::memory_order_relaxed);
                self->done.release();
            };
            m_destroy = [](coop::SubmissionEntry*) {};
        }
    };

    std::vector<std::thread> producers;
    for (int p = 0; p < kProducers; ++p)
    {
        producers.emplace_back([&, p]
        {
            for (int i = 0; i < kPerProducer; ++i)
            {
                if ((i + p) % 17 == 0)
                {
                    std::this_thread::sleep_for(std::chrono::microseconds(25));
                }
                SyncNotification note(&completed);
                ASSERT_TRUE(co.PostNotification(&note));
                note.done.acquire();
            }
        });
    }

    for (auto& producer : producers)
    {
        producer.join();
    }
    EXPECT_EQ(completed.load(std::memory_order_relaxed), kProducers * kPerProducer);
    co.Shutdown();
    alarm(0);
}

#include <array>
#include <memory>
#include <semaphore>
#include "coop/chan/passage.h"
#include "coop/cooperate_submission.h"
#include "coop/dispatch.h"

TEST(LockFreeSubmissionTest, SingleProducerPreservesExactFifoOrderAcrossPreLaunchAndLiveBatches)
{
    alarm(15);
    coop::Cooperator co;
    std::vector<int> observed;
    observed.reserve(256);

    struct OrderedNote : coop::SubmissionEntry
    {
        std::vector<int>* log{nullptr};
        int seq{-1};
        void Init(std::vector<int>* targetLog, int s)
        {
            log = targetLog;
            seq = s;
            m_inline = true;
            m_invoke = [](coop::SubmissionEntry* e, coop::Context*)
            {
                auto* self = static_cast<OrderedNote*>(e);
                self->log->push_back(self->seq);
            };
            m_destroy = [](coop::SubmissionEntry*) {};
        }
    };

    constexpr int kHalf = 64;
    std::array<OrderedNote, kHalf> preNotes;
    for (int i = 0; i < kHalf; ++i)
    {
        int const noteSeq = 2 * i;
        int const submitSeq = 2 * i + 1;
        preNotes[i].Init(&observed, noteSeq);
        ASSERT_TRUE(co.PostNotification(&preNotes[i]));
        ASSERT_TRUE(co.Submit([&observed, submitSeq](coop::Context*)
        {
            observed.push_back(submitSeq);
        }));
    }

    std::binary_semaphore holdGateEntered(0);
    std::binary_semaphore releaseHoldGate(0);
    std::binary_semaphore liveBatchDone(0);
    std::array<OrderedNote, kHalf> liveNotes;

    {
        coop::Thread thread(&co);
        ASSERT_TRUE(co.Submit([&](coop::Context*)
        {
            holdGateEntered.release();
            releaseHoldGate.acquire();
        }));
        holdGateEntered.acquire();

        for (int i = 0; i < kHalf; ++i)
        {
            int const base = 2 * kHalf;
            int const noteSeq = base + 2 * i;
            int const submitSeq = base + 2 * i + 1;
            liveNotes[i].Init(&observed, noteSeq);
            ASSERT_TRUE(co.PostNotification(&liveNotes[i]));
            ASSERT_TRUE(co.Submit([&observed, submitSeq, &liveBatchDone](coop::Context*)
            {
                observed.push_back(submitSeq);
                if (submitSeq == 255)
                {
                    liveBatchDone.release();
                }
            }));
        }

        releaseHoldGate.release();
        liveBatchDone.acquire();
        co.Shutdown();
    }

    ASSERT_EQ(observed.size(), 256u);
    for (int i = 0; i < 256; ++i)
    {
        EXPECT_EQ(observed[i], i) << "FIFO mismatch at index " << i;
    }
    alarm(0);
}

TEST(LockFreeSubmissionTest, MultiProducerContentionPreservesPerProducerFifoAndDeliversAll)
{
    alarm(25);
    for (bool tiered : {false, true})
    {
        auto config = coop::s_defaultCooperatorConfiguration;
        config.tieredWake = tiered;
        config.wakeHotUs = 10;
        config.wakeSemiColdUs = 20;

        coop::Cooperator co(config);
        coop::Thread thread(&co);

        constexpr int kProducers = 8;
        constexpr int kPerProducer = 512;
        constexpr int kTotal = kProducers * kPerProducer;

        struct ProducerNote : coop::SubmissionEntry
        {
            int producer{0};
            int seq{0};
            std::array<int, kProducers>* nextExpected{nullptr};
            std::atomic<int>* delivered{nullptr};
            std::atomic<int>* orderViolations{nullptr};

            void Init(int p,
                      int s,
                      std::array<int, kProducers>* expected,
                      std::atomic<int>* count,
                      std::atomic<int>* violations)
            {
                producer = p;
                seq = s;
                nextExpected = expected;
                delivered = count;
                orderViolations = violations;
                m_inline = true;
                m_invoke = [](coop::SubmissionEntry* e, coop::Context*)
                {
                    auto* self = static_cast<ProducerNote*>(e);
                    int& exp = (*self->nextExpected)[self->producer];
                    if (self->seq != exp)
                    {
                        self->orderViolations->fetch_add(1, std::memory_order_relaxed);
                    }
                    exp = self->seq + 1;
                    self->delivered->fetch_add(1, std::memory_order_release);
                };
                m_destroy = [](coop::SubmissionEntry*) {};
            }
        };

        std::vector<ProducerNote> notes(kTotal);
        std::array<int, kProducers> nextExpected{};
        nextExpected.fill(0);
        std::atomic<int> delivered{0};
        std::atomic<int> orderViolations{0};

        for (int p = 0; p < kProducers; ++p)
        {
            for (int i = 0; i < kPerProducer; ++i)
            {
                notes[p * kPerProducer + i].Init(
                    p, i, &nextExpected, &delivered, &orderViolations);
            }
        }

        std::atomic<int> readyProducers{0};
        std::atomic<bool> startGun{false};
        std::vector<std::thread> producers;
        producers.reserve(kProducers);
        for (int p = 0; p < kProducers; ++p)
        {
            producers.emplace_back([&, p]
            {
                readyProducers.fetch_add(1, std::memory_order_acq_rel);
                while (!startGun.load(std::memory_order_acquire))
                {
                    coop::detail::WakePause();
                }
                for (int i = 0; i < kPerProducer; ++i)
                {
                    ASSERT_TRUE(co.PostNotification(&notes[p * kPerProducer + i]));
                }
            });
        }

        while (readyProducers.load(std::memory_order_acquire) != kProducers)
        {
            std::this_thread::yield();
        }
        startGun.store(true, std::memory_order_release);

        for (auto& producer : producers)
        {
            producer.join();
        }
        while (delivered.load(std::memory_order_acquire) != kTotal)
        {
            std::this_thread::yield();
        }

        co.Shutdown();
        EXPECT_EQ(delivered.load(), kTotal);
        EXPECT_EQ(orderViolations.load(), 0);
        for (int p = 0; p < kProducers; ++p)
        {
            EXPECT_EQ(nextExpected[p], kPerProducer);
        }
    }
    alarm(0);
}

TEST(LockFreeSubmissionTest, InlineNotificationUnblockingImmediateCooperatorDestructionIsSafe)
{
    alarm(25);
    struct OneShotWake : coop::SubmissionEntry
    {
        std::binary_semaphore* trigger;
        explicit OneShotWake(std::binary_semaphore* sem) : trigger(sem)
        {
            m_inline = true;
            m_invoke = [](coop::SubmissionEntry* e, coop::Context*)
            {
                static_cast<OneShotWake*>(e)->trigger->release();
            };
            m_destroy = [](coop::SubmissionEntry*) {};
        }
    };

    for (bool tiered : {false, true})
    {
        for (int round = 0; round < 64; ++round)
        {
            auto config = coop::s_defaultCooperatorConfiguration;
            config.tieredWake = tiered;
            config.wakeHotUs = 0;
            config.wakeSemiColdUs = 0;

            auto* co = new coop::Cooperator(config);
            auto* thread = new coop::Thread(co);

            ASSERT_TRUE(co->SubmitSync([](coop::Context*) {}));
            if (tiered && (round & 1) == 0)
            {
                EXPECT_TRUE(AwaitCold(*co));
            }

            std::binary_semaphore consumed(0);
            OneShotWake note(&consumed);
            std::thread producer([co, &note]
            {
                EXPECT_TRUE(co->PostNotification(&note));
            });

            // Destroy the heap-allocated Cooperator immediately upon consumption, racing the
            // producer's post-CAS wake tail to verify m_inFlightPushes prevents use-after-free.
            //
            consumed.acquire();
            co->Shutdown();
            delete thread;
            delete co;
            producer.join();
        }
    }
    alarm(0);
}

TEST(LockFreeSubmissionTest, UnlaunchedTeardownDrainsInlineAndRefusesWorkInFifoOrder)
{
    alarm(10);
    std::vector<int> teardownOrder;
    std::atomic<int> bodiesExecuted{0};

    struct InlineOrderNote : coop::SubmissionEntry
    {
        std::vector<int>* order;
        int id;
        InlineOrderNote(std::vector<int>* o, int i) : order(o), id(i)
        {
            m_inline = true;
            m_invoke = [](coop::SubmissionEntry* e, coop::Context*)
            {
                auto* self = static_cast<InlineOrderNote*>(e);
                self->order->push_back(self->id);
            };
            m_destroy = [](coop::SubmissionEntry*) {};
        }
    };

    struct RefusalTracker
    {
        std::vector<int>* order{nullptr};
        int id{-1};
        RefusalTracker(std::vector<int>* o, int i) : order(o), id(i) {}
        RefusalTracker(RefusalTracker&& other) noexcept
        : order(std::exchange(other.order, nullptr))
        , id(other.id)
        {
        }
        ~RefusalTracker()
        {
            if (order)
            {
                order->push_back(id);
            }
        }
    };

    struct OwnedState
    {
        std::vector<int>* order;
        std::atomic<int>* bodies;
        coop::CooperateSubmission::Status observedStatus{coop::CooperateSubmission::Status::Idle};
    } ownedState{&teardownOrder, &bodiesExecuted};

    coop::CooperateSubmission ownedSub(
        [](coop::Context*, void* s)
        {
            static_cast<OwnedState*>(s)->bodies->fetch_add(1, std::memory_order_relaxed);
        },
        &ownedState,
        [](void* s, coop::CooperateSubmission::Status status)
        {
            auto* st = static_cast<OwnedState*>(s);
            st->observedStatus = status;
            st->order->push_back(3);
        });

    InlineOrderNote note0(&teardownOrder, 0);
    InlineOrderNote note2(&teardownOrder, 2);
    InlineOrderNote note5(&teardownOrder, 5);
    bool syncResult = true;
    std::thread syncCaller;

    {
        coop::Cooperator unlaunched;
        ASSERT_TRUE(unlaunched.PostNotification(&note0));
        ASSERT_TRUE(unlaunched.Submit(
            [tracker = RefusalTracker(&teardownOrder, 1), &bodiesExecuted](coop::Context*)
            {
                (void)tracker;
                bodiesExecuted.fetch_add(1, std::memory_order_relaxed);
            }));
        ASSERT_TRUE(unlaunched.PostNotification(&note2));
        ASSERT_TRUE(unlaunched.Cooperate(ownedSub));

        auto* const headBeforeSync = coop::TieredWakeTestAccess::SubmissionStackHead(unlaunched);
        syncCaller = std::thread([&]
        {
            syncResult = unlaunched.SubmitSync(
                [tracker = RefusalTracker(&teardownOrder, 4), &bodiesExecuted](coop::Context*)
                {
                    (void)tracker;
                    bodiesExecuted.fetch_add(1, std::memory_order_relaxed);
                });
        });

        while (coop::TieredWakeTestAccess::SubmissionStackHead(unlaunched) == headBeforeSync)
        {
            std::this_thread::yield();
        }
        ASSERT_TRUE(unlaunched.PostNotification(&note5));
    }

    syncCaller.join();
    EXPECT_FALSE(syncResult);
    EXPECT_EQ(bodiesExecuted.load(), 0);
    EXPECT_EQ(ownedState.observedStatus, coop::CooperateSubmission::Status::Refused);
    EXPECT_TRUE(ownedSub.IsRetired());
    ASSERT_EQ(teardownOrder.size(), 6u);
    for (int i = 0; i < 6; ++i)
    {
        EXPECT_EQ(teardownOrder[i], i);
    }
    alarm(0);
}

TEST(LockFreeSubmissionTest, MultiProducerMixedSubmissionsAndDispatchRaceShutdownCleanly)
{
    alarm(25);
    struct HeapNote : coop::SubmissionEntry
    {
        std::atomic<int>* invoked;
        explicit HeapNote(std::atomic<int>* counter) : invoked(counter)
        {
            m_inline = true;
            m_invoke = [](coop::SubmissionEntry* e, coop::Context*)
            {
                static_cast<HeapNote*>(e)->invoked->fetch_add(1, std::memory_order_relaxed);
            };
            m_destroy = [](coop::SubmissionEntry* e)
            {
                delete static_cast<HeapNote*>(e);
            };
        }
    };

    for (bool tiered : {false, true})
    {
        for (int round = 0; round < 16; ++round)
        {
            auto config = coop::s_defaultCooperatorConfiguration;
            config.tieredWake = tiered;
            config.wakeHotUs = 0;
            config.wakeSemiColdUs = 0;

            coop::Cooperator co(config);
            std::thread owner([&] { co.Launch(); });

            std::atomic<int> acceptedNotes{0};
            std::atomic<int> invokedNotes{0};
            std::atomic<int> startedProducers{0};

            constexpr int kProducers = 6;
            std::vector<std::thread> producers;
            producers.reserve(kProducers);
            for (int p = 0; p < kProducers; ++p)
            {
                producers.emplace_back([&, p]
                {
                    startedProducers.fetch_add(1, std::memory_order_release);
                    for (int i = 0; i < 128; ++i)
                    {
                        int const kind = (i + p) % 4;
                        if (kind == 0)
                        {
                            auto* note = new HeapNote(&invokedNotes);
                            if (co.PostNotification(note))
                            {
                                acceptedNotes.fetch_add(1, std::memory_order_relaxed);
                            }
                            else
                            {
                                delete note;
                                break;
                            }
                        }
                        else if (kind == 1)
                        {
                            bool observedOnTarget = false;
                            bool ok = coop::Dispatch(&co, [&]() noexcept
                            {
                                observedOnTarget = (coop::GetCooperator() == &co);
                            });
                            if (ok)
                            {
                                EXPECT_TRUE(observedOnTarget);
                            }
                            else
                            {
                                break;
                            }
                        }
                        else if (kind == 2)
                        {
                            if (!co.SubmitSync([](coop::Context* ctx)
                                {
                                    if (!ctx->IsKilled())
                                    {
                                        ctx->Yield(true);
                                    }
                                }))
                            {
                                break;
                            }
                        }
                        else
                        {
                            if (!co.Submit([](coop::Context* ctx)
                                {
                                    if (!ctx->IsKilled())
                                    {
                                        ctx->Yield(true);
                                    }
                                }))
                            {
                                break;
                            }
                        }
                    }
                });
            }

            while (startedProducers.load(std::memory_order_acquire) < kProducers)
            {
                std::this_thread::yield();
            }
            std::this_thread::sleep_for(std::chrono::microseconds(150));
            co.Shutdown();

            for (auto& producer : producers)
            {
                producer.join();
            }

            HeapNote lateNote(&invokedNotes);
            EXPECT_FALSE(co.PostNotification(&lateNote));
            EXPECT_FALSE(co.Submit([](coop::Context*) {}));
            EXPECT_FALSE(co.SubmitSync([](coop::Context*) {}));
            EXPECT_FALSE(coop::Dispatch(&co, []() noexcept {}));

            // A producer can exit with an accepted notification still in the queue.
            // Join the owner's final drain before reading or destroying the counters.
            //
            owner.join();
            EXPECT_EQ(invokedNotes.load(std::memory_order_relaxed),
                      acceptedNotes.load(std::memory_order_relaxed));
        }
    }
    alarm(0);
}

TEST(LockFreeSubmissionTest, HighContentionParkedBurstCoalescesToSingleEventfdWrite)
{
    alarm(15);
    coop::Cooperator co;
    coop::TieredWakeTestAccess::SetEventfdParkedForTesting(co, true);

    struct ContendedNote : coop::SubmissionEntry
    {
        std::atomic<int>* count{nullptr};
        void Init(std::atomic<int>* c)
        {
            count = c;
            m_inline = true;
            m_invoke = [](coop::SubmissionEntry* e, coop::Context*)
            {
                static_cast<ContendedNote*>(e)->count->fetch_add(1, std::memory_order_release);
            };
            m_destroy = [](coop::SubmissionEntry*) {};
        }
    };

    constexpr int kProducers = 8;
    constexpr int kPerProducer = 16;
    constexpr int kTotal = kProducers * kPerProducer;
    std::array<ContendedNote, kTotal> notes;
    std::atomic<int> executed{0};
    for (auto& note : notes)
    {
        note.Init(&executed);
    }

    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> producers;
    for (int p = 0; p < kProducers; ++p)
    {
        producers.emplace_back([&, p]
        {
            ready.fetch_add(1, std::memory_order_acq_rel);
            while (!go.load(std::memory_order_acquire))
            {
                coop::detail::WakePause();
            }
            for (int i = 0; i < kPerProducer; ++i)
            {
                EXPECT_TRUE(co.PostNotification(&notes[p * kPerProducer + i]));
            }
        });
    }
    while (ready.load(std::memory_order_acquire) != kProducers)
    {
        std::this_thread::yield();
    }
    go.store(true, std::memory_order_release);
    for (auto& t : producers)
    {
        t.join();
    }

    EXPECT_EQ(coop::TieredWakeTestAccess::EventfdWakeWrites(co), 1u);
    coop::TieredWakeTestAccess::SetEventfdParkedForTesting(co, false);

    {
        coop::Thread thread(&co);
        while (executed.load(std::memory_order_acquire) != kTotal)
        {
            std::this_thread::yield();
        }
        co.Shutdown();
    }
    EXPECT_EQ(executed.load(), kTotal);
    alarm(0);
}

TEST(TieredWakeTest, CooperatorToCooperatorColdWakeUsesSenderUringAcrossPrimitives)
{
    alarm(25);
    auto config = RunningTiered::Config(0, 0);
    config.wakeDiagnostics = true;

    coop::Cooperator target(config);
    coop::Cooperator sender(config);
    coop::Thread targetThread(&target);
    coop::Thread senderThread(&sender);

    // 1. Cross-cooperator Dispatch into a Cold target (and Cold reply back to sender).
    constexpr int kDispatchRounds = 96;
    std::atomic<int> dispatchExecuted{0};
    ASSERT_TRUE(sender.SubmitSync([&](coop::Context* ctx)
    {
        uint64_t const targetAuxBefore = coop::TieredWakeTestAccess::WakeRingAuxiliarySends(target);
        uint64_t const senderAuxBefore = coop::TieredWakeTestAccess::WakeRingAuxiliarySends(sender);
        for (int i = 0; i < kDispatchRounds; ++i)
        {
            EXPECT_TRUE(AwaitCold(target));
            uint64_t const beforeCold = target.WakeCount(coop::detail::WakeTier::Cold);
            auto res = coop::Dispatch(ctx, &target, [&]() noexcept
            {
                return dispatchExecuted.fetch_add(1, std::memory_order_relaxed) + 1;
            });
            ASSERT_TRUE(res.Ok());
            EXPECT_EQ(res.Value(), i + 1);
            EXPECT_GT(target.WakeCount(coop::detail::WakeTier::Cold), beforeCold);
        }
        if (target.WakeUsesMsgRing() && sender.WakeUsesMsgRing())
        {
            EXPECT_EQ(coop::TieredWakeTestAccess::WakeRingAuxiliarySends(target), targetAuxBefore);
            EXPECT_EQ(coop::TieredWakeTestAccess::WakeRingAuxiliarySends(sender), senderAuxBefore);
        }
    }));
    EXPECT_EQ(dispatchExecuted.load(std::memory_order_relaxed), kDispatchRounds);

    // 2. Cross-cooperator Submit + CountdownLatch reply across Cold cooperators.
    constexpr int kSubmitRounds = 48;
    std::atomic<int> submitExecuted{0};
    ASSERT_TRUE(sender.SubmitSync([&](coop::Context* ctx)
    {
        uint64_t const targetAuxBefore = coop::TieredWakeTestAccess::WakeRingAuxiliarySends(target);
        uint64_t const senderAuxBefore = coop::TieredWakeTestAccess::WakeRingAuxiliarySends(sender);
        for (int i = 0; i < kSubmitRounds; ++i)
        {
            EXPECT_TRUE(AwaitCold(target));
            uint64_t const beforeCold = target.WakeCount(coop::detail::WakeTier::Cold);
            coop::CountdownLatch done(1);
            ASSERT_TRUE(target.Submit([&](coop::Context*)
            {
                submitExecuted.fetch_add(1, std::memory_order_relaxed);
                done.Arrive();
            }));
            done.Wait(ctx);
            EXPECT_GT(target.WakeCount(coop::detail::WakeTier::Cold), beforeCold);
        }
        if (target.WakeUsesMsgRing() && sender.WakeUsesMsgRing())
        {
            EXPECT_EQ(coop::TieredWakeTestAccess::WakeRingAuxiliarySends(target), targetAuxBefore);
            EXPECT_EQ(coop::TieredWakeTestAccess::WakeRingAuxiliarySends(sender), senderAuxBefore);
        }
    }));
    EXPECT_EQ(submitExecuted.load(std::memory_order_relaxed), kSubmitRounds);

    // 3. Cross-cooperator Passage::Send waking a Cold receiver context on target.
    constexpr int kPassageItems = 64;
    using TestPassage = coop::chan::Passage<int, 32>;
    std::optional<TestPassage> passage;
    TestPassage::RecvTuning parkImmediatelyTuning{
        .yieldThreshold = 0,
        .timeoutInitialUs = 1000000,
        .timeoutMaxUs = 1000000,
        .timeoutBackoff = 2,
    };

    std::binary_semaphore receiverReady(0);
    std::binary_semaphore itemConsumed(0);
    std::binary_semaphore receiverDone(0);
    std::vector<int> received;
    received.reserve(kPassageItems);

    ASSERT_TRUE(target.Submit([&](coop::Context* ctx)
    {
        passage.emplace(ctx, &target, parkImmediatelyTuning);
        receiverReady.release();
        int value = -1;
        while (passage->Recv(value))
        {
            received.push_back(value);
            itemConsumed.release();
        }
        receiverDone.release();
    }));
    receiverReady.acquire();

    ASSERT_TRUE(sender.SubmitSync([&](coop::Context*)
    {
        uint64_t const targetAuxBefore = coop::TieredWakeTestAccess::WakeRingAuxiliarySends(target);
        uint64_t const senderAuxBefore = coop::TieredWakeTestAccess::WakeRingAuxiliarySends(sender);
        for (int i = 0; i < kPassageItems; ++i)
        {
            EXPECT_TRUE(AwaitCold(target));
            uint64_t const beforeCold = target.WakeCount(coop::detail::WakeTier::Cold);
            ASSERT_TRUE(passage->Send(i));
            itemConsumed.acquire();
            EXPECT_GT(target.WakeCount(coop::detail::WakeTier::Cold), beforeCold);
        }
        EXPECT_TRUE(AwaitCold(target));
        passage->Shutdown();
        if (target.WakeUsesMsgRing() && sender.WakeUsesMsgRing())
        {
            EXPECT_EQ(coop::TieredWakeTestAccess::WakeRingAuxiliarySends(target), targetAuxBefore);
            EXPECT_EQ(coop::TieredWakeTestAccess::WakeRingAuxiliarySends(sender), senderAuxBefore);
        }
    }));
    receiverDone.acquire();

    ASSERT_EQ(received.size(), static_cast<size_t>(kPassageItems));
    for (int i = 0; i < kPassageItems; ++i)
    {
        EXPECT_EQ(received[i], i);
    }

    passage.reset();
    sender.Shutdown();
    target.Shutdown();
    alarm(0);
}

TEST(TieredWakeTest, ConcurrentCooperatorSendersWakeColdTargetAndRaceShutdown)
{
    alarm(30);
    constexpr int kRounds = 12;
    constexpr int kSenders = 4;

    for (int round = 0; round < kRounds; ++round)
    {
        auto config = RunningTiered::Config(0, 0);
        config.wakeDiagnostics = true;

        coop::Cooperator target(config);
        coop::Thread targetThread(&target);

        std::vector<std::unique_ptr<RunningTiered>> senders;
        senders.reserve(kSenders);
        for (int s = 0; s < kSenders; ++s)
        {
            senders.push_back(std::make_unique<RunningTiered>(0, 0));
        }

        // First phase: all N sender cooperators wake a parked Cold target cleanly.
        for (int wave = 0; wave < 12; ++wave)
        {
            EXPECT_TRUE(AwaitCold(target));
            uint64_t const beforeCold = target.WakeCount(coop::detail::WakeTier::Cold);
            std::atomic<int> waveDone{0};
            std::binary_semaphore waveComplete(0);
            for (int s = 0; s < kSenders; ++s)
            {
                ASSERT_TRUE(senders[s]->co.Submit([&, s](coop::Context* ctx)
                {
                    bool ok = coop::Dispatch(ctx, &target, [&]() noexcept
                    {
                        EXPECT_EQ(coop::GetCooperator(), &target);
                    });
                    EXPECT_TRUE(ok);
                    (void)s;
                    if (waveDone.fetch_add(1, std::memory_order_acq_rel) + 1 == kSenders)
                    {
                        waveComplete.release();
                    }
                }));
            }
            waveComplete.acquire();
            EXPECT_GT(target.WakeCount(coop::detail::WakeTier::Cold), beforeCold);
        }

        if (target.WakeUsesMsgRing())
        {
            EXPECT_EQ(coop::TieredWakeTestAccess::WakeRingAuxiliarySends(target), 0u);
        }

        // Second phase: N cooperator senders hammer target while target.Shutdown() races them.
        std::atomic<int> activeSenders{0};
        std::atomic<int> finishedSenders{0};
        std::binary_semaphore allSendersJoined(0);
        for (int s = 0; s < kSenders; ++s)
        {
            ASSERT_TRUE(senders[s]->co.Submit([&, s](coop::Context* ctx)
            {
                activeSenders.fetch_add(1, std::memory_order_release);
                for (int i = 0; i < 160; ++i)
                {
                    if ((i + s) % 9 == 0)
                    {
                        std::this_thread::sleep_for(std::chrono::microseconds(10));
                    }
                    if ((i & 1) == 0)
                    {
                        if (!coop::Dispatch(ctx, &target, []() noexcept {}))
                        {
                            break;
                        }
                    }
                    else
                    {
                        if (!target.Submit([](coop::Context*) {}))
                        {
                            break;
                        }
                    }
                }
                if (finishedSenders.fetch_add(1, std::memory_order_acq_rel) + 1 == kSenders)
                {
                    allSendersJoined.release();
                }
            }));
        }

        while (activeSenders.load(std::memory_order_acquire) < kSenders)
        {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(std::chrono::microseconds(100));
        target.Shutdown();
        allSendersJoined.acquire();

        if (target.WakeUsesMsgRing())
        {
            // Every Dispatch/Submit wake came from a running sender cooperator; only the
            // external-thread target.Shutdown() call could use the auxiliary m_sender ring.
            EXPECT_LE(coop::TieredWakeTestAccess::WakeRingAuxiliarySends(target), 1u);
        }

        senders.clear();
    }
    alarm(0);
}

TEST(TieredWakeTest, ExternalMultiThreadColdWakeStorm)
{
    alarm(30);
    auto config = RunningTiered::Config(0, 0);
    config.wakeDiagnostics = true;

    constexpr int kTargets = 2;
    constexpr int kThreads = 8;
    std::array<std::unique_ptr<coop::Cooperator>, kTargets> targets;
    std::array<std::unique_ptr<coop::Thread>, kTargets> targetThreads;
    for (int t = 0; t < kTargets; ++t)
    {
        targets[t] = std::make_unique<coop::Cooperator>(config);
        targetThreads[t] = std::make_unique<coop::Thread>(targets[t].get());
    }

    // Phase 1: Repeatedly park both targets in Cold and unleash 8 external OS threads at once
    // across 96 waves (far exceeding the 32-entry auxiliary m_sender ring capacity) to verify
    // 1-syscall IOSQE_CQE_SKIP_SUCCESS sends never overflow or stall m_sender.
    constexpr int kColdWaves = 96;
    std::atomic<int> phase1Completed{0};
    for (int wave = 0; wave < kColdWaves; ++wave)
    {
        auto& target = *targets[wave % kTargets];
        EXPECT_TRUE(AwaitCold(target));

        std::atomic<int> ready{0};
        std::atomic<bool> go{false};
        std::vector<std::thread> workers;
        workers.reserve(kThreads);
        for (int p = 0; p < kThreads; ++p)
        {
            workers.emplace_back([&]
            {
                ready.fetch_add(1, std::memory_order_acq_rel);
                while (!go.load(std::memory_order_acquire))
                {
                    coop::detail::WakePause();
                }
                EXPECT_TRUE(coop::Dispatch(&target, [&]() noexcept
                {
                    phase1Completed.fetch_add(1, std::memory_order_relaxed);
                }));
            });
        }
        while (ready.load(std::memory_order_acquire) != kThreads)
        {
            coop::detail::WakePause();
        }
        go.store(true, std::memory_order_release);
        for (auto& w : workers)
        {
            w.join();
        }
    }
    EXPECT_EQ(phase1Completed.load(std::memory_order_relaxed), kColdWaves * kThreads);

    // Phase 2: Sustained 8-thread external storm mixing Dispatch, SubmitSync, and paused Cold dips.
    constexpr int kItersPerThread = 200;
    std::atomic<int> phase2Completed{0};
    std::vector<std::thread> storm;
    storm.reserve(kThreads);
    for (int p = 0; p < kThreads; ++p)
    {
        storm.emplace_back([&, p]
        {
            for (int i = 0; i < kItersPerThread; ++i)
            {
                auto& target = *targets[(p + i) % kTargets];
                if ((i + p) % 11 == 0)
                {
                    std::this_thread::sleep_for(std::chrono::microseconds(25));
                }
                if ((i & 1) == 0)
                {
                    ASSERT_TRUE(coop::Dispatch(&target, [&]() noexcept
                    {
                        phase2Completed.fetch_add(1, std::memory_order_relaxed);
                    }));
                }
                else
                {
                    ASSERT_TRUE(target.SubmitSync([&](coop::Context*)
                    {
                        phase2Completed.fetch_add(1, std::memory_order_relaxed);
                    }));
                }
            }
        });
    }
    for (auto& w : storm)
    {
        w.join();
    }
    EXPECT_EQ(phase2Completed.load(std::memory_order_relaxed), kThreads * kItersPerThread);

    for (int t = 0; t < kTargets; ++t)
    {
        uint64_t const coldWakes = targets[t]->WakeCount(coop::detail::WakeTier::Cold);
        EXPECT_GT(coldWakes, 40u);
        if (targets[t]->WakeUsesMsgRing())
        {
            EXPECT_EQ(coop::TieredWakeTestAccess::WakeRingAuxiliarySends(*targets[t]), coldWakes);
        }
        targets[t]->Shutdown();
        targetThreads[t].reset();
    }
    alarm(0);
}

#include <array>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <unordered_set>

// ---------------------------------------------------------------------------
// Dekker Wake Elision & Coalescing Litmus Model + Two-Thread Store-Buffer Stress
// ---------------------------------------------------------------------------
//
// Factors the PushSubmission vs Launch() IdlePark + DrainSubmissions protocol into:
//   1. A parameterized atomic template DekkerWakeChannel<OrderPolicy>, and
//   2. An exhaustive per-thread FIFO store-buffer schedule explorer modeling TSO and weak-memory
//      StoreLoad reordering across producer(s) and consumer.
//
// Proves deterministically that omitting the StoreLoad (seq_cst) barrier on both sides, on the
// consumer alone (even under x86-64 TSO locked producer RMW), or on the producer alone (ARMv8
// release/acquire without StoreLoad barrier) produces reachable lost-wake terminal states, while
// SeqCstDekkerPolicy yields zero lost wakes across 100% of 1-producer and 2-producer schedules.

namespace
{

struct SeqCstDekkerPolicy
{
    static constexpr std::memory_order kPushOrder          = std::memory_order_seq_cst;
    static constexpr std::memory_order kParkedLoadOrder    = std::memory_order_seq_cst;
    static constexpr std::memory_order kNotifiedRmwOrder   = std::memory_order_seq_cst;
    static constexpr std::memory_order kParkStoreOrder     = std::memory_order_seq_cst;
    static constexpr std::memory_order kStackCheckOrder    = std::memory_order_seq_cst;
    static constexpr std::memory_order kNotifiedClearOrder = std::memory_order_seq_cst;
    static constexpr std::memory_order kPopAllOrder        = std::memory_order_seq_cst;

    static void StoreLoadFence() noexcept
    {
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    static constexpr bool kPushFlushesStoreBuffer     = true;
    static constexpr bool kProducerStoreLoadFence     = true;
    static constexpr bool kConsumerStoreLoadFence     = true;
    static constexpr bool kNotifiedClearStoreLoadFence = true;
};

struct WeakNoStoreLoadFencePolicy
{
    static constexpr std::memory_order kPushOrder          = std::memory_order_release;
    static constexpr std::memory_order kParkedLoadOrder    = std::memory_order_acquire;
    static constexpr std::memory_order kNotifiedRmwOrder   = std::memory_order_acq_rel;
    static constexpr std::memory_order kParkStoreOrder     = std::memory_order_release;
    static constexpr std::memory_order kStackCheckOrder    = std::memory_order_acquire;
    static constexpr std::memory_order kNotifiedClearOrder = std::memory_order_release;
    static constexpr std::memory_order kPopAllOrder        = std::memory_order_acq_rel;

    static void StoreLoadFence() noexcept
    {
        std::atomic_signal_fence(std::memory_order_acq_rel);
    }

    static constexpr bool kPushFlushesStoreBuffer     = false;
    static constexpr bool kProducerStoreLoadFence     = false;
    static constexpr bool kConsumerStoreLoadFence     = false;
    static constexpr bool kNotifiedClearStoreLoadFence = false;
};

struct WeakMissingConsumerFenceTsoPolicy : SeqCstDekkerPolicy
{
    static constexpr std::memory_order kParkStoreOrder  = std::memory_order_release;
    static constexpr std::memory_order kStackCheckOrder = std::memory_order_acquire;
    static constexpr bool kConsumerStoreLoadFence       = false;
};

struct WeakMissingProducerFenceArmPolicy : SeqCstDekkerPolicy
{
    static constexpr std::memory_order kPushOrder       = std::memory_order_release;
    static constexpr std::memory_order kParkedLoadOrder = std::memory_order_acquire;
    static constexpr bool kPushFlushesStoreBuffer       = false;
    static constexpr bool kProducerStoreLoadFence       = false;
};

template<typename OrderPolicy>
struct DekkerWakeChannel
{
    struct Node
    {
        Node*    next{nullptr};
        uint64_t round{0};
    };

    alignas(64) std::atomic<Node*>    m_stack{nullptr};
    alignas(64) std::atomic<bool>     m_parked{false};
    alignas(64) std::atomic<bool>     m_notified{false};
    alignas(64) std::atomic<uint64_t> m_wakeWrites{0};

    // Mirrors Cooperator::PushSubmission: publish node -> fence(Order) -> load(parked) ->
    // coalesce on notified.exchange(true). Returns true iff a kernel wake write was issued.
    //
    bool PushSubmission(Node* node) noexcept
    {
        Node* head = m_stack.load(std::memory_order_relaxed);
        do
        {
            node->next = head;
        } while (!m_stack.compare_exchange_weak(
            head, node, OrderPolicy::kPushOrder, std::memory_order_relaxed));

        OrderPolicy::StoreLoadFence();
        if (!m_parked.load(OrderPolicy::kParkedLoadOrder))
        {
            return false;
        }
        if (m_notified.exchange(true, OrderPolicy::kNotifiedRmwOrder))
        {
            return false;
        }
        m_wakeWrites.fetch_add(1, std::memory_order_release);
        return true;
    }

    // Mirrors Launch() idle park boundary: parked.store(true) -> fence(Order) -> load(stack).
    // Returns true iff the consumer commits to sleeping in WaitAndPoll(), or false if pending
    // submissions were observed and park was aborted.
    //
    bool IdlePark() noexcept
    {
        m_parked.store(true, OrderPolicy::kParkStoreOrder);
        OrderPolicy::StoreLoadFence();
        if (m_stack.load(OrderPolicy::kStackCheckOrder) != nullptr)
        {
            m_parked.store(false, std::memory_order_relaxed);
            return false;
        }
        return true;
    }

    void CompleteKernelWake() noexcept
    {
        m_parked.store(false, std::memory_order_relaxed);
    }

    // Mirrors Cooperator::DrainSubmissions: clear notified strictly ahead of PopAllSubmissions.
    //
    size_t DrainSubmissions() noexcept
    {
        if (m_stack.load(std::memory_order_acquire) == nullptr &&
            !m_notified.load(std::memory_order_acquire))
        {
            return 0;
        }

        m_notified.store(false, OrderPolicy::kNotifiedClearOrder);
        OrderPolicy::StoreLoadFence();
        Node* head = m_stack.exchange(nullptr, OrderPolicy::kPopAllOrder);

        size_t count = 0;
        while (head != nullptr)
        {
            Node* next = head->next;
            head->next = nullptr;
            head = next;
            ++count;
        }
        return count;
    }
};

struct DekkerModelStats
{
    size_t exploredStates{0};
    size_t terminalStates{0};
    size_t lostWakeStates{0};
    size_t elidedWakeTerminalStates{0};
    size_t coalescedSingleWakeStates{0};
};

template<typename OrderPolicy>
DekkerModelStats ExploreDekkerStoreBufferModel(int numProducers)
{
    assert(numProducers == 1 || numProducers == 2);
    uint8_t const allProducersMask = static_cast<uint8_t>((1u << numProducers) - 1u);

    enum VarId : uint8_t
    {
        kVarStackBit = 0, // Commutative bit-OR into coherent stack occupancy mask.
        kVarParked   = 1,
        kVarNotified = 2,
    };

    struct SbEntry
    {
        uint8_t var{0};
        uint8_t val{0};
    };

    struct SimState
    {
        uint8_t memStackMask{0};
        uint8_t memParked{0};
        uint8_t memNotified{0};
        uint8_t wakeSignals{0};
        uint8_t totalWakes{0};
        uint8_t drainedMask{0};
        uint8_t cpc{0}; // 0: store parked=1, 1: check stack, 2: asleep, 3: clear notified, 4: pop, 5: done
        std::array<uint8_t, 2> ppc{0, 0}; // 0: push, 1: read parked, 2: exchange notified, 3: done
        std::array<std::array<SbEntry, 3>, 3> sb{}; // 0: consumer (up to 3), 1..2: producers (up to 1)
        std::array<uint8_t, 3> sbLen{0, 0, 0};

        uint64_t PackKey(int nProd) const noexcept
        {
            uint64_t k = 0;
            auto pushBits = [&](uint64_t v, unsigned bits)
            {
                k = (k << bits) | (v & ((uint64_t(1) << bits) - 1u));
            };
            // Total bits (nProd == 2): 17 + 14 (consumer sb) + 2 * 5 (producer sbs) = 41 bits.
            //
            pushBits(memStackMask, 2);
            pushBits(memParked, 1);
            pushBits(memNotified, 1);
            pushBits(wakeSignals, 2);
            pushBits(totalWakes, 2);
            pushBits(drainedMask, 2);
            pushBits(cpc, 3);
            for (int p = 0; p < nProd; ++p)
            {
                pushBits(ppc[static_cast<size_t>(p)], 2);
            }
            {
                uint8_t const cLen = sbLen[0];
                pushBits(cLen, 2);
                for (int i = 0; i < 3; ++i)
                {
                    uint8_t const var = (i < cLen) ? sb[0][static_cast<size_t>(i)].var : 0;
                    uint8_t const val = (i < cLen) ? sb[0][static_cast<size_t>(i)].val : 0;
                    pushBits(var, 2);
                    pushBits(val, 2);
                }
            }
            for (int p = 0; p < nProd; ++p)
            {
                size_t const t = static_cast<size_t>(p + 1);
                uint8_t const pLen = sbLen[t];
                pushBits(pLen, 1);
                uint8_t const var = (pLen > 0) ? sb[t][0].var : 0;
                uint8_t const val = (pLen > 0) ? sb[t][0].val : 0;
                pushBits(var, 2);
                pushBits(val, 2);
            }
            return k;
        }
    };

    auto flushOne = [](SimState& st, int tid)
    {
        uint8_t& len = st.sbLen[static_cast<size_t>(tid)];
        assert(len > 0);
        SbEntry const e = st.sb[static_cast<size_t>(tid)][0];
        if (e.var == kVarStackBit)
        {
            st.memStackMask |= e.val;
        }
        else if (e.var == kVarParked)
        {
            st.memParked = e.val;
        }
        else
        {
            st.memNotified = e.val;
        }
        for (uint8_t i = 1; i < len; ++i)
        {
            st.sb[static_cast<size_t>(tid)][i - 1] = st.sb[static_cast<size_t>(tid)][i];
        }
        --len;
    };

    auto flushAll = [&](SimState& st, int tid)
    {
        while (st.sbLen[static_cast<size_t>(tid)] > 0)
        {
            flushOne(st, tid);
        }
    };

    auto writeBuf = [](SimState& st, int tid, uint8_t var, uint8_t val)
    {
        uint8_t& len = st.sbLen[static_cast<size_t>(tid)];
        assert(len < (tid == 0 ? 3 : 1));
        st.sb[static_cast<size_t>(tid)][len++] = SbEntry{var, val};
    };

    auto readVar = [](SimState const& st, int tid, uint8_t var) -> uint8_t
    {
        uint8_t const len = st.sbLen[static_cast<size_t>(tid)];
        if (var == kVarStackBit)
        {
            uint8_t mask = st.memStackMask;
            for (uint8_t i = 0; i < len; ++i)
            {
                if (st.sb[static_cast<size_t>(tid)][i].var == kVarStackBit)
                {
                    mask |= st.sb[static_cast<size_t>(tid)][i].val;
                }
            }
            return mask;
        }
        for (int i = static_cast<int>(len) - 1; i >= 0; --i)
        {
            if (st.sb[static_cast<size_t>(tid)][static_cast<size_t>(i)].var == var)
            {
                return st.sb[static_cast<size_t>(tid)][static_cast<size_t>(i)].val;
            }
        }
        return (var == kVarParked) ? st.memParked : st.memNotified;
    };

    DekkerModelStats stats{};
    std::unordered_set<uint64_t> visited;
    std::deque<SimState> queue;

    SimState init{};
    visited.insert(init.PackKey(numProducers));
    queue.push_back(init);

    auto enqueue = [&](SimState const& next)
    {
        uint64_t const key = next.PackKey(numProducers);
        if (visited.insert(key).second)
        {
            queue.push_back(next);
        }
    };

    while (!queue.empty())
    {
        SimState const cur = queue.front();
        queue.pop_front();
        ++stats.exploredStates;

        bool anyTransition = false;

        // Background store-buffer drain transitions (any thread with buffered stores may retire FIFO).
        //
        for (int t = 0; t <= numProducers; ++t)
        {
            if (cur.sbLen[static_cast<size_t>(t)] > 0)
            {
                SimState next = cur;
                flushOne(next, t);
                enqueue(next);
                anyTransition = true;
            }
        }

        // Producer transitions.
        //
        for (int p = 0; p < numProducers; ++p)
        {
            int const tid = p + 1;
            uint8_t const pc = cur.ppc[static_cast<size_t>(p)];
            if (pc == 0)
            {
                SimState next = cur;
                writeBuf(next, tid, kVarStackBit, static_cast<uint8_t>(1u << p));
                if (OrderPolicy::kPushFlushesStoreBuffer)
                {
                    flushAll(next, tid);
                }
                next.ppc[static_cast<size_t>(p)] = 1;
                enqueue(next);
                anyTransition = true;
            }
            else if (pc == 1)
            {
                SimState next = cur;
                if (OrderPolicy::kProducerStoreLoadFence)
                {
                    flushAll(next, tid);
                }
                uint8_t const parked = readVar(next, tid, kVarParked);
                next.ppc[static_cast<size_t>(p)] = (parked != 0) ? 2 : 3;
                enqueue(next);
                anyTransition = true;
            }
            else if (pc == 2)
            {
                SimState next = cur;
                if (OrderPolicy::kProducerStoreLoadFence)
                {
                    flushAll(next, tid);
                }
                uint8_t const prevNotified = next.memNotified;
                next.memNotified = 1;
                if (prevNotified == 0)
                {
                    ++next.wakeSignals;
                    ++next.totalWakes;
                }
                next.ppc[static_cast<size_t>(p)] = 3;
                enqueue(next);
                anyTransition = true;
            }
        }

        // Consumer transitions (tid == 0).
        //
        if (cur.cpc == 0)
        {
            SimState next = cur;
            writeBuf(next, 0, kVarParked, 1);
            next.cpc = 1;
            enqueue(next);
            anyTransition = true;
        }
        else if (cur.cpc == 1)
        {
            SimState next = cur;
            if (OrderPolicy::kConsumerStoreLoadFence)
            {
                flushAll(next, 0);
            }
            if (readVar(next, 0, kVarStackBit) != 0)
            {
                // Observed pending submissions before sleeping: abort park and enter DrainSubmissions.
                //
                writeBuf(next, 0, kVarParked, 0);
                next.cpc = 3;
            }
            else
            {
                // Committed to WaitAndPoll().
                //
                next.cpc = 2;
            }
            enqueue(next);
            anyTransition = true;
        }
        else if (cur.cpc == 2)
        {
            // Parked inside WaitAndPoll(): only an eventfd wake signal can wake the consumer.
            //
            if (cur.wakeSignals > 0)
            {
                SimState next = cur;
                next.wakeSignals = 0;
                writeBuf(next, 0, kVarParked, 0);
                next.cpc = 3;
                enqueue(next);
                anyTransition = true;
            }
        }
        else if (cur.cpc == 3)
        {
            // DrainSubmissions step 1: clear notified before popping stack.
            //
            SimState next = cur;
            writeBuf(next, 0, kVarNotified, 0);
            if (OrderPolicy::kNotifiedClearStoreLoadFence)
            {
                flushAll(next, 0);
            }
            next.cpc = 4;
            enqueue(next);
            anyTransition = true;
        }
        else if (cur.cpc == 4)
        {
            // DrainSubmissions step 2: atomic exchange(stack, nullptr).
            //
            SimState next = cur;
            flushAll(next, 0);
            next.drainedMask |= next.memStackMask;
            next.memStackMask = 0;
            next.cpc = (next.drainedMask == allProducersMask) ? 5 : 0;
            enqueue(next);
            anyTransition = true;
        }

        if (!anyTransition)
        {
            ++stats.terminalStates;
            if (cur.drainedMask != allProducersMask)
            {
                ++stats.lostWakeStates;
            }
            else
            {
                if (cur.totalWakes == 0)
                {
                    ++stats.elidedWakeTerminalStates;
                }
                if (numProducers == 2 && cur.totalWakes == 1)
                {
                    ++stats.coalescedSingleWakeStates;
                }
            }
        }
    }

    return stats;
}

template<typename OrderPolicy>
void VerifySequentialChannelMechanics()
{
    DekkerWakeChannel<OrderPolicy> ch;
    typename DekkerWakeChannel<OrderPolicy>::Node n1{}, n2{};
    EXPECT_FALSE(ch.PushSubmission(&n1)); // Unparked: wake elided.
    EXPECT_FALSE(ch.IdlePark());          // Pending item on stack: park aborted.
    EXPECT_EQ(ch.DrainSubmissions(), 1u);
    EXPECT_TRUE(ch.IdlePark());           // Empty stack: park committed.
    EXPECT_TRUE(ch.PushSubmission(&n1));  // Parked: first producer issues wake.
    EXPECT_FALSE(ch.PushSubmission(&n2)); // Parked + notified: second producer coalesces.
    ch.CompleteKernelWake();
    EXPECT_EQ(ch.DrainSubmissions(), 2u);
    EXPECT_EQ(ch.m_wakeWrites.load(std::memory_order_relaxed), 1u);
}

} // namespace

TEST(DekkerWakeLitmusTest, StoreBufferModelProvesMissingStoreLoadFenceLosesWakes)
{
    // Instantiate DekkerWakeChannel<Policy> across every policy so both the real C++20 atomic
    // template and the store-buffer explorer share identical policy types without dead constants.
    //
    VerifySequentialChannelMechanics<WeakNoStoreLoadFencePolicy>();
    VerifySequentialChannelMechanics<WeakMissingConsumerFenceTsoPolicy>();
    VerifySequentialChannelMechanics<WeakMissingProducerFenceArmPolicy>();
    VerifySequentialChannelMechanics<SeqCstDekkerPolicy>();

    // 1. Omitting StoreLoad barriers on both sides loses wakes when store buffers delay visibility.
    //
    auto const weakBoth = ExploreDekkerStoreBufferModel<WeakNoStoreLoadFencePolicy>(1);
    EXPECT_GT(weakBoth.exploredStates, 0u);
    EXPECT_GT(weakBoth.lostWakeStates, 0u)
        << "expected lost wake when neither PushSubmission nor IdlePark issues a StoreLoad fence";

    // 2. Even under x86-64 TSO (where PushSubmission's locked RMW drains the producer store buffer),
    //    omitting seq_cst on the consumer's m_eventfdParked store -> m_submissionStack load loses wakes.
    //
    auto const weakConsumerTso =
        ExploreDekkerStoreBufferModel<WeakMissingConsumerFenceTsoPolicy>(1);
    EXPECT_GT(weakConsumerTso.lostWakeStates, 0u)
        << "expected TSO lost wake when IdlePark uses release-store + acquire-load without seq_cst";

    // 3. On weak-memory architectures (ARMv8), omitting seq_cst on PushSubmission's push -> parked
    //    load loses wakes even when IdlePark executes a full seq_cst StoreLoad barrier.
    //
    auto const weakProducerArm =
        ExploreDekkerStoreBufferModel<WeakMissingProducerFenceArmPolicy>(1);
    EXPECT_GT(weakProducerArm.lostWakeStates, 0u)
        << "expected weak-memory lost wake when PushSubmission omits seq_cst StoreLoad ordering";

    // 4. Production SeqCstDekkerPolicy has zero reachable lost wakes across all 1-producer and
    //    2-producer (notified coalescing + drain + re-park) schedules, while still eliding wakes
    //    when unparked and coalescing concurrent parked wakes down to a single kernel write.
    //
    auto const seqCst1P = ExploreDekkerStoreBufferModel<SeqCstDekkerPolicy>(1);
    EXPECT_GT(seqCst1P.terminalStates, 0u);
    EXPECT_EQ(seqCst1P.lostWakeStates, 0u);
    EXPECT_GT(seqCst1P.elidedWakeTerminalStates, 0u);

    auto const seqCst2P = ExploreDekkerStoreBufferModel<SeqCstDekkerPolicy>(2);
    EXPECT_GT(seqCst2P.terminalStates, 0u);
    EXPECT_EQ(seqCst2P.lostWakeStates, 0u);
    EXPECT_GT(seqCst2P.elidedWakeTerminalStates, 0u);
    EXPECT_GT(seqCst2P.coalescedSingleWakeStates, 0u);
}

// Two-thread hardware store-buffer litmus stress modeled after EntryHandshakeSeenByConcurrentReclaimer:
// a producer thread and consumer thread leave a lockstep barrier with asymmetric LCG spin jitter on
// every round so PushSubmission and IdlePark collide at every store-buffer timing offset.
//
TEST(DekkerWakeLitmusTest, HardwareTwoThreadStoreBufferStress)
{
    if (std::thread::hardware_concurrency() < 2)
    {
        GTEST_SKIP() << "needs at least two CPUs";
    }

#if COOP_HAVE_TSAN
    int const kRounds = std::getenv("COOP_WAKE_HANDSHAKE_STRESS") ? 200'000 : 30'000;
#else
    int const kRounds = std::getenv("COOP_WAKE_HANDSHAKE_STRESS") ? 2'000'000 : 200'000;
#endif

    using Channel = DekkerWakeChannel<SeqCstDekkerPolicy>;
    Channel channel;
    Channel::Node node{};

    std::atomic<int> startPhase{0};
    std::atomic<int> donePhase{0};
    std::vector<uint8_t> producerIssuedWake(static_cast<size_t>(kRounds), 0);
    std::vector<uint8_t> consumerCommittedPark(static_cast<size_t>(kRounds), 0);
    std::atomic<size_t> totalDrained{0};

    auto syncBarrier = [](std::atomic<int>& counter, int round, uint64_t& rng)
    {
        int const target = 2 * (round + 1);
        counter.fetch_add(1, std::memory_order_acq_rel);
        uint32_t spins = 0;
        while (counter.load(std::memory_order_acquire) < target)
        {
            if ((++spins & 4095u) == 0u)
            {
                std::this_thread::yield();
            }
            else
            {
                coop::detail::WakePause();
            }
        }
        rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
        for (volatile uint32_t jitter = static_cast<uint32_t>(rng >> 59); jitter; jitter = jitter - 1)
        {
        }
    };

    std::thread producer([&]
    {
        uint64_t rng = 0x13579bdf2468ace1ULL;
        for (int round = 0; round < kRounds; ++round)
        {
            // Keep m_parked shared in L1 before the barrier so consumer's store must traverse
            // the coherent interconnect / store buffer to become visible.
            //
            (void)channel.m_parked.load(std::memory_order_relaxed);
            syncBarrier(startPhase, round, rng);

            node.round = static_cast<uint64_t>(round + 1);
            producerIssuedWake[static_cast<size_t>(round)] =
                channel.PushSubmission(&node) ? 1u : 0u;

            uint64_t dummyRng = 0;
            syncBarrier(donePhase, round, dummyRng);
        }
    });

    uint64_t consumerRng = 0x2468ace013579bdfULL;
    for (int round = 0; round < kRounds; ++round)
    {
        // Keep m_stack shared in L1 before the barrier so producer's push must traverse the
        // coherent interconnect / store buffer to become visible.
        //
        (void)channel.m_stack.load(std::memory_order_relaxed);
        syncBarrier(startPhase, round, consumerRng);

        bool const parked = channel.IdlePark();
        consumerCommittedPark[static_cast<size_t>(round)] = parked ? 1u : 0u;

        uint64_t dummyRng = 0;
        syncBarrier(donePhase, round, dummyRng);

        if (parked)
        {
            channel.CompleteKernelWake();
        }
        size_t const drained = channel.DrainSubmissions();
        EXPECT_EQ(drained, 1u) << "round " << round;
        totalDrained.fetch_add(drained, std::memory_order_relaxed);
    }

    producer.join();

    int lostWakes = 0;
    for (int i = 0; i < kRounds; ++i)
    {
        if (consumerCommittedPark[static_cast<size_t>(i)] != 0 &&
            producerIssuedWake[static_cast<size_t>(i)] == 0)
        {
            ++lostWakes;
        }
    }
    EXPECT_EQ(lostWakes, 0)
        << "consumer committed to WaitAndPoll while producer elided the wake";
    EXPECT_EQ(totalDrained.load(std::memory_order_relaxed), static_cast<size_t>(kRounds));
}
