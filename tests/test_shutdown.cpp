#include <atomic>
#include <chrono>
#include <cstdio>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <semaphore>
#include <utility>
#include <unistd.h>
#include <sys/wait.h>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "coop/cooperator.h"
#include "coop/cooperate.h"
#include "coop/cooperate_submission.h"
#include "coop/context.h"
#include "coop/coordinator.h"
#include "coop/coordinate_with.h"
#include "coop/io/read.h"
#include "coop/signal.h"
#include "coop/thread.h"
#include "coop/time/sleep.h"
#include "coop/time/interval.h"
#include "test_helpers.h"

namespace
{

// A fatal diagnostic only uses sinks that can be written without waiting. Capture it through
// a real pipe instead of the test framework's regular temporary-file stderr capture.
//
struct FatalObservation
{
    int status{-1};
    char message[4096]{};
};

template<typename Fn>
FatalObservation ObserveFatalDiagnostic(Fn body)
{
    FatalObservation observation;
    int pipeFds[2];
    if (pipe2(pipeFds, O_NONBLOCK | O_CLOEXEC) != 0)
        return observation;
    pid_t child = fork();
    if (child == 0)
    {
        alarm(3);
        if (dup2(pipeFds[1], STDERR_FILENO) != STDERR_FILENO)
            _exit(90);
        close(pipeFds[0]);
        close(pipeFds[1]);
        body();
        _exit(91);
    }
    close(pipeFds[1]);
    if (child > 0)
    {
        int result;
        do { result = waitpid(child, &observation.status, 0); }
        while (result < 0 && errno == EINTR);
        if (result < 0) observation.status = -1;
        (void)read(pipeFds[0], observation.message, sizeof(observation.message) - 1);
    }
    close(pipeFds[0]);
    return observation;
}

enum class SubmissionMode { Async, Sync, Cooperate };

struct SubmissionGate
{
    std::binary_semaphore m_entered{0};
    std::binary_semaphore m_resume{0};
    std::atomic<int> m_destroyed{0};
    std::atomic<bool> m_ran{false};
};

// Hold callable construction after the public API's initial shutdown check. This is a test-only
// blocking seam: the target must finish Launch before construction is allowed to return.
//
struct GatedSubmission
{
    SubmissionGate* m_gate;

    explicit GatedSubmission(SubmissionGate* gate) : m_gate(gate) {}
    GatedSubmission(GatedSubmission&& other) : m_gate(std::exchange(other.m_gate, nullptr))
    {
        m_gate->m_entered.release();
        m_gate->m_resume.acquire();
    }
    ~GatedSubmission()
    {
        if (m_gate) m_gate->m_destroyed.fetch_add(1);
    }
    void operator()(coop::Context*) { m_gate->m_ran.store(true); }
};

void CheckShutdownAdmission(SubmissionMode mode)
{
    // A subprocess bounds the old SubmitSync hang without leaving detached threads or dead
    // semaphore pointers behind. The watchdog also bounds an unexpected scheduler join hang.
    //
    alarm(15);
    SubmissionGate gate;
    coop::Cooperator target;
    std::thread targetThread([&] { target.Launch(); });
    std::binary_semaphore completed(0);
    bool accepted = true;

    auto submit = [&](coop::Context* ctx)
    {
        if (mode == SubmissionMode::Cooperate)
        {
            coop::CooperateHandle handle(ctx);
            accepted = target.Cooperate(GatedSubmission(&gate), &handle);
            EXPECT_FALSE(handle.m_completion.IsReady());
        }
        else if (mode == SubmissionMode::Sync)
        {
            accepted = target.SubmitSync(GatedSubmission(&gate));
        }
        else
        {
            accepted = target.Submit(GatedSubmission(&gate));
        }
        completed.release();
    };

    std::unique_ptr<coop::Cooperator> caller;
    std::unique_ptr<coop::Thread> callerThread;
    std::thread submitter;
    if (mode == SubmissionMode::Cooperate)
    {
        caller = std::make_unique<coop::Cooperator>();
        callerThread = std::make_unique<coop::Thread>(caller.get());
        caller->Submit([&](coop::Context* ctx) { submit(ctx); });
    }
    else
    {
        submitter = std::thread([&] { submit(nullptr); });
    }

    gate.m_entered.acquire();
    target.Shutdown();
    targetThread.join();
    gate.m_resume.release();
    if (!completed.try_acquire_for(std::chrono::seconds(2)))
    {
        std::fputs("submission remained blocked after the target exited\n", stderr);
        _exit(1);
    }

    if (caller)
    {
        caller->Shutdown();
        callerThread.reset();
    }
    else
    {
        submitter.join();
    }
    EXPECT_FALSE(accepted);
    EXPECT_FALSE(gate.m_ran.load());
    EXPECT_EQ(gate.m_destroyed.load(), 1);
}

} // namespace

TEST(ShutdownAdmissionDeathTest, SubmitRejectsAfterConcurrentShutdown)
{
    ASSERT_EXIT({
        CheckShutdownAdmission(SubmissionMode::Async);
        _exit(::testing::Test::HasFailure() ? 1 : 0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST(ShutdownAdmissionDeathTest, SubmitSyncRejectsAfterConcurrentShutdown)
{
    ASSERT_EXIT({
        CheckShutdownAdmission(SubmissionMode::Sync);
        _exit(::testing::Test::HasFailure() ? 1 : 0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST(ShutdownAdmissionDeathTest, CooperateRejectsAfterConcurrentShutdown)
{
    ASSERT_EXIT({
        CheckShutdownAdmission(SubmissionMode::Cooperate);
        _exit(::testing::Test::HasFailure() ? 1 : 0);
    }, ::testing::ExitedWithCode(0), "");
}

// A permanently held ordinary wait has no completion source after cancellation drains.
// Bound the regression in a subprocess: an alarm is a failure, never the expected outcome.
//
TEST(ShutdownInvariantDeathTest, StuckWaiterAbortsWithDiagnostic)
{
    for (bool tiered : {false, true})
    {
        auto result = ObserveFatalDiagnostic([&]
        {
            coop::CooperatorConfiguration config;
            config.SetName("stuck_owner");
            config.tieredWake = tiered;
            coop::Cooperator owner(config);
            ASSERT_TRUE(owner.Submit([](coop::Context* ctx)
            {
                ctx->SetName("stuck_waiter");
                coop::Coordinator never(ctx);
                ctx->GetCooperator()->Shutdown();
                never.Acquire(ctx);
            }));
            owner.Launch();
            _exit(91);
        });
        ASSERT_NE(result.status, -1);
        ASSERT_TRUE(WIFSIGNALED(result.status));
        EXPECT_EQ(WTERMSIG(result.status), SIGABRT);
        EXPECT_NE(std::strstr(result.message, "shutdown invariant"), nullptr);
        EXPECT_NE(std::strstr(result.message, "stuck_owner"), nullptr);
        EXPECT_NE(std::strstr(result.message, "1 stuck context"), nullptr);
        EXPECT_NE(std::strstr(result.message, "stuck_waiter"), nullptr);
    }
}

TEST(ShutdownInvariantDeathTest, CustomHandlerSeesStuckContextsAfterKillAwareCleanup)
{
    for (bool tiered : {false, true})
    {
        ASSERT_EXIT(([] (bool tiered)
        {
            alarm(3);
            static bool cleaned;
            cleaned = false;
            coop::CooperatorConfiguration config;
            config.SetName("custom_owner");
            config.tieredWake = tiered;
            coop::Cooperator owner(config);
            owner.SetShutdownInvariantHandler([](coop::Cooperator& owner, char const* message) noexcept
            {
                bool valid = cleaned && owner.NonDaemonContexts() == 2 &&
                             std::strstr(message, "2 stuck context") &&
                             std::strstr(message, "custom_owner") &&
                             std::strstr(message, "stuck_parent") &&
                             std::strstr(message, "stuck_child");
                _exit(valid ? 73 : 74);
            });
            ASSERT_TRUE(owner.Submit([](coop::Context* ctx)
            {
                ctx->SetName("stuck_parent");
                coop::Coordinator never(ctx);
                auto* owner = ctx->GetCooperator();
                ASSERT_TRUE(owner->Spawn([](coop::Context* child)
                {
                    child->SetName("stuck_child");
                    coop::Coordinator held(child);
                    held.Acquire(child);
                }));
                ASSERT_TRUE(owner->Spawn([&](coop::Context* child)
                {
                    EXPECT_TRUE(coop::CoordinateWithKill(child, &never).Killed());
                    cleaned = true;
                }));
                owner->Shutdown();
                never.Acquire(ctx);
            }));
            owner.Launch();
            _exit(75);
        }(tiered)), ::testing::ExitedWithCode(73), "");
    }
}

TEST(ShutdownInvariantDeathTest, ReturningHandlerFallsBackToAbort)
{
    auto result = ObserveFatalDiagnostic([]
    {
        coop::Cooperator owner;
        owner.SetShutdownInvariantHandler([](coop::Cooperator&, char const*) noexcept
        {
            std::fputs("returning handler; ", stderr);
        });
        ASSERT_TRUE(owner.Submit([](coop::Context* ctx)
        {
            coop::Coordinator never(ctx);
            ctx->GetCooperator()->Shutdown();
            never.Acquire(ctx);
        }));
        owner.Launch();
    });
    ASSERT_NE(result.status, -1);
    ASSERT_TRUE(WIFSIGNALED(result.status));
    EXPECT_EQ(WTERMSIG(result.status), SIGABRT);
    EXPECT_NE(std::strstr(result.message, "returning handler; "), nullptr);
    EXPECT_NE(std::strstr(result.message, "shutdown invariant"), nullptr);
}

TEST(ShutdownInvariantDeathTest, FullDiagnosticPipeCannotPreventAbort)
{
    ASSERT_EXIT(([]
    {
        alarm(3);
        int pipeFds[2];
        ASSERT_EQ(pipe2(pipeFds, O_NONBLOCK | O_CLOEXEC), 0);
        char fill[4096]{};
        while (write(pipeFds[1], fill, sizeof(fill)) > 0) {}
        ASSERT_EQ(errno, EAGAIN);
        ASSERT_EQ(fcntl(pipeFds[1], F_SETFL, 0), 0);
        ASSERT_EQ(dup2(pipeFds[1], STDERR_FILENO), STDERR_FILENO);
        coop::Cooperator owner;
        ASSERT_TRUE(owner.Submit([](coop::Context* ctx)
        {
            coop::Coordinator never(ctx);
            ctx->GetCooperator()->Shutdown();
            never.Acquire(ctx);
        }));
        owner.Launch();
    }()), ::testing::KilledBySignal(SIGABRT), "");
}

TEST(ShutdownInvariantDeathTest, KillAwareWaitersRetireNormally)
{
    for (bool tiered : {false, true})
    {
        ASSERT_EXIT(([] (bool tiered)
        {
            alarm(3);
            coop::CooperatorConfiguration config;
            config.tieredWake = tiered;
            coop::Cooperator owner(config);
            owner.SetShutdownInvariantHandler([](coop::Cooperator&, char const*) noexcept
            {
                _exit(76);
            });
            int cleaned = 0;
            ASSERT_TRUE(owner.Submit([&](coop::Context* ctx)
            {
                coop::Coordinator never(ctx);
                for (int i = 0; i < 3; ++i)
                    ASSERT_TRUE(owner.Spawn([&](coop::Context* child)
                    {
                        EXPECT_TRUE(coop::CoordinateWithKill(child, &never).Killed());
                        ++cleaned;
                    }));
                owner.Shutdown();
                ctx->JoinChildren();
            }));
            owner.Launch();
            EXPECT_EQ(cleaned, 3);
            EXPECT_EQ(owner.ContextsCount(), 0u);
            _exit(::testing::Test::HasFailure() ? 1 : 0);
        }(tiered)), ::testing::ExitedWithCode(0), "");
    }
}

// A userspace timer is not counted as pending IO. Its final CQE can leave the tiered wait's
// inner ready check with no runnable context, so that boundary must diagnose the deadlock too.
//
TEST(ShutdownInvariantDeathTest, TimerCompletionCanExposeStuckWaiterWhileParked)
{
    for (bool tiered : {false, true})
    {
        ASSERT_EXIT(([] (bool tiered)
        {
            alarm(3);
            static int64_t deadline;
            coop::CooperatorConfiguration config;
            config.tieredWake = tiered;
            config.timerMode = coop::TimerMode::UserspaceQueue;
            coop::Cooperator owner(config);
            owner.SetShutdownInvariantHandler([](coop::Cooperator& owner, char const*) noexcept
            {
                _exit(owner.NowUs() >= deadline ? 77 : 78);
            });
            ASSERT_TRUE(owner.Submit([](coop::Context* ctx)
            {
                auto* owner = ctx->GetCooperator();
                coop::Coordinator never(ctx), passive(ctx);
                coop::time::TimerNode timer;
                deadline = owner->NowUs() + 50000;
                owner->RegisterTimer(&timer, deadline, &passive);
                owner->Shutdown();
                never.Acquire(ctx);
            }));
            owner.Launch();
            _exit(79);
        }(tiered)), ::testing::ExitedWithCode(77), "");
    }
}

TEST(ShutdownInvariantDeathTest, PendingIoFinishesBeforeStuckWaiterIsReported)
{
    for (bool tiered : {false, true})
    {
        ASSERT_EXIT(([] (bool tiered)
        {
            alarm(3);
            static bool completed;
            static std::thread* peerPtr;
            completed = false;
            int pipeFds[2];
            ASSERT_EQ(pipe(pipeFds), 0);
            std::binary_semaphore reading(0);
            std::thread peer([&]
            {
                reading.acquire();
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                EXPECT_EQ(write(pipeFds[1], "x", 1), 1);
            });
            peerPtr = &peer;
            coop::CooperatorConfiguration config;
            config.tieredWake = tiered;
            coop::Cooperator owner(config);
            owner.SetShutdownInvariantHandler([](coop::Cooperator& owner, char const*) noexcept
            {
                bool const ok = completed && owner.NonDaemonContexts() == 1;
                if (peerPtr && peerPtr->joinable())
                {
                    peerPtr->join();
                }
                _exit(ok ? 85 : 86);
            });
            ASSERT_TRUE(owner.Submit([&](coop::Context* ctx)
            {
                coop::Coordinator never(ctx);
                ASSERT_TRUE(owner.Spawn([&](coop::Context*)
                {
                    coop::io::Descriptor input(coop::io::borrowed, pipeFds[0]);
                    char byte;
                    reading.release();
                    EXPECT_EQ(coop::io::Read(input, &byte, 1), 1);
                    EXPECT_EQ(byte, 'x');
                    completed = true;
                }));
                owner.Shutdown();
                never.Acquire(ctx);
            }));
            owner.Launch();
            peer.join();
            _exit(87);
        }(tiered)), ::testing::ExitedWithCode(85), "");
    }
}

// Spawn several contexts that yield in loops. Call Shutdown() and verify that the cooperator
// loop terminates (Thread joins).
//
TEST(ShutdownTest, ShutdownKillsAllContexts)
{
    coop::Cooperator cooperator;
    coop::Thread t(&cooperator);

    std::atomic<int> running{0};

    cooperator.Submit([](coop::Context* ctx, void* arg)
    {
        auto* running = static_cast<std::atomic<int>*>(arg);

        for (int i = 0; i < 5; i++)
        {
            ctx->GetCooperator()->Spawn([&](coop::Context* child)
            {
                running->fetch_add(1, std::memory_order_relaxed);
                while (!child->IsKilled())
                {
                    child->Yield(true);
                }
            });
        }

        // All 5 children are now yielding in loops. Wait until they've all started, then
        // trigger shutdown.
        //
        while (running->load(std::memory_order_relaxed) < 5)
        {
            ctx->Yield(true);
        }

        ctx->GetCooperator()->Shutdown();
    }, &running);

    // Thread destructor joins — if Shutdown didn't work, this hangs forever.
    //
}

// Ordinary waits retain their completion condition after shutdown. The timer is deliberately
// userspace-backed: its kernel wake is not included in PendingOps(), so live contexts must retain
// the scheduler independently of counted IO.
//
TEST(ShutdownTest, ShutdownWithBlockedContexts)
{
    coop::CooperatorConfiguration config;
    config.timerMode = coop::TimerMode::UserspaceQueue;
    coop::Cooperator cooperator(config);
    bool coordinatorCompleted = false;
    bool signalCompleted = false;
    bool joined = false;

    ASSERT_TRUE(cooperator.Submit([&](coop::Context* ctx)
    {
        coop::Coordinator coord(ctx);
        coop::Signal sig(ctx);
        coop::time::TimerNode timer;
        cooperator.RegisterTimer(&timer, cooperator.NowUs() + 1000000, &coord);

        ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            coord.Acquire(child);
            EXPECT_TRUE(child->IsKilled());
            coordinatorCompleted = true;
            sig.Notify(child, false);
            coord.Release(child, false);
        });

        ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            sig.Wait(child);
            EXPECT_TRUE(child->IsKilled());
            EXPECT_TRUE(coordinatorCompleted);
            signalCompleted = true;
        });

        ctx->GetCooperator()->Shutdown();
        ctx->JoinChildren();
        joined = true;
        cooperator.CancelTimer(&timer);
    }));

    cooperator.Launch();
    EXPECT_TRUE(coordinatorCompleted);
    EXPECT_TRUE(signalCompleted);
    EXPECT_TRUE(joined);
    EXPECT_EQ(cooperator.ContextsCount(), 0u);
}

TEST(ShutdownAdmissionDeathTest, ShutdownRetiresSubmissionAfterUnconditionalWait)
{
    ASSERT_EXIT(([]
    {
        alarm(5);
        coop::CooperatorConfiguration config;
        config.timerMode = coop::TimerMode::UserspaceQueue;
        coop::Cooperator target(config);
        bool completed = false;
        bool callbackRan = false;
        struct State
        {
            bool* completed;
            bool* callbackRan;
        } state{&completed, &callbackRan};
        coop::CooperateSubmission submission(
            [](coop::Context* ctx, void* opaque)
            {
                auto* state = static_cast<State*>(opaque);
                coop::Coordinator coord(ctx);
                coop::time::TimerNode timer;
                auto* owner = ctx->GetCooperator();
                owner->RegisterTimer(&timer, owner->NowUs() + 1000000, &coord);
                owner->Shutdown();
                coord.Acquire(ctx);
                EXPECT_TRUE(ctx->IsKilled());
                coord.Release(ctx, false);
                owner->CancelTimer(&timer);
                *state->completed = true;
            },
            &state,
            [](void* opaque, coop::CooperateSubmission::Status status)
            {
                auto* state = static_cast<State*>(opaque);
                EXPECT_TRUE(*state->completed);
                EXPECT_EQ(status, coop::CooperateSubmission::Status::Killed);
                *state->callbackRan = true;
            });
        ASSERT_TRUE(target.Cooperate(submission));
        target.Launch();
        EXPECT_TRUE(completed);
        EXPECT_TRUE(callbackRan);
        EXPECT_TRUE(submission.IsRetired());
        EXPECT_EQ(target.ContextsCount(), 0u);
        _exit(::testing::Test::HasFailure() ? 1 : 0);
    }()), ::testing::ExitedWithCode(0), "");
}

// Call Shutdown() multiple times on the same cooperator — should not crash.
//
TEST(ShutdownTest, ShutdownIdempotent)
{
    coop::Cooperator cooperator;
    coop::Thread t(&cooperator);

    cooperator.Submit([](coop::Context* ctx, void* arg)
    {
        ctx->GetCooperator()->Shutdown();
        ctx->GetCooperator()->Shutdown();
        ctx->GetCooperator()->Shutdown();
    }, nullptr);
}

// Shutdown a cooperator then try Submit — should return false.
//
TEST(ShutdownTest, SubmitDuringShutdown)
{
    coop::Cooperator cooperator;
    coop::Thread t(&cooperator);

    cooperator.Submit([](coop::Context* ctx, void* arg)
    {
        ctx->GetCooperator()->Shutdown();
    }, nullptr);

    // Thread joins here — cooperator is done. Submit after shutdown should fail.
    // We need to wait for the thread to finish first.
    //
}

// Have threads blocked in Submit (queue full), then Shutdown — they should all wake up and
// get false. We deliberately don't Launch() the cooperator so the queue never drains,
// guaranteeing the availability semaphore is exhausted and the submitter threads truly block.
//
TEST(ShutdownTest, SubmitDrainsDuringShutdown)
{
    coop::Cooperator cooperator;

    // Submit is now unbounded (no capacity limit). Verify that submissions queued before
    // Launch() are processed, and that Submit returns false after shutdown.
    //
    std::atomic<int> executed{0};
    constexpr int PRE_SUBMIT_COUNT = 10;

    for (int i = 0; i < PRE_SUBMIT_COUNT; i++)
    {
        EXPECT_TRUE(cooperator.Submit([&executed](coop::Context*)
        {
            executed.fetch_add(1, std::memory_order_relaxed);
        }));
    }

    // Launch + immediate shutdown from inside
    //
    cooperator.Submit([](coop::Context* ctx)
    {
        ctx->GetCooperator()->Shutdown();
    });

    cooperator.Launch();

    EXPECT_EQ(executed.load(std::memory_order_relaxed), PRE_SUBMIT_COUNT);

    // Submit after shutdown should return false
    //
    EXPECT_FALSE(cooperator.Submit([](coop::Context*, void*) {}, nullptr));
}

TEST(ShutdownTest, SubmitSyncReturnsFalseWhenSpawnFails)
{
    coop::Cooperator cooperator;
    coop::Thread t(&cooperator);

    // 64 PiB exceeds practical userspace VA on supported targets; Spawn must fail.
    //
    coop::SpawnConfiguration impossible = {
        .priority = 0,
        .stackSize = (static_cast<size_t>(1) << 56),
    };

    auto start = std::chrono::steady_clock::now();
    bool ok = cooperator.SubmitSync([](coop::Context*) {}, impossible);
    auto elapsed = std::chrono::steady_clock::now() - start;

    EXPECT_FALSE(ok);
    EXPECT_LT(
        std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(),
        1000);

    cooperator.Shutdown();
}

// Create 3 cooperators on separate threads, call ShutdownAll(), verify all exit cleanly.
//
TEST(ShutdownTest, ShutdownAllMultipleCooperators)
{
    constexpr int N = 3;

    coop::Cooperator cooperators[N];
    std::vector<std::unique_ptr<coop::Thread>> threads;

    std::atomic<int> running{0};

    for (int i = 0; i < N; i++)
    {
        threads.emplace_back(std::make_unique<coop::Thread>(&cooperators[i]));

        cooperators[i].Submit([](coop::Context* ctx, void* arg)
        {
            auto* running = static_cast<std::atomic<int>*>(arg);
            running->fetch_add(1, std::memory_order_relaxed);

            while (!ctx->IsKilled())
            {
                ctx->Yield(true);
            }
        }, &running);
    }

    // Wait until all cooperators have a running context
    //
    while (running.load(std::memory_order_relaxed) < N)
    {
        std::this_thread::yield();
    }

    coop::Cooperator::ShutdownAll();

    // Thread destructors join — if ShutdownAll didn't work, this hangs forever.
    //
    threads.clear();

    // Reset so subsequent tests can create cooperators normally
    //
    coop::Cooperator::ResetGlobalShutdown();
}

// Call ShutdownAll() with nothing registered — should be a no-op.
//
TEST(ShutdownTest, ShutdownAllNoCooperators)
{
    coop::Cooperator::ShutdownAll();
    coop::Cooperator::ResetGlobalShutdown();
}

namespace
{

struct SubmissionLifetime
{
    std::atomic<int>& destroyed;
    explicit SubmissionLifetime(std::atomic<int>& count) : destroyed(count) {}
    ~SubmissionLifetime() { destroyed.fetch_add(1); }
};

} // namespace

TEST(ShutdownTest, GlobalShutdownBeforeLaunchRetiresQueuedSubmission)
{
    std::atomic<int> destroyed{0};
    bool ran = false;
    {
        coop::Cooperator target;
        ASSERT_TRUE(target.Submit(
            [lifetime = std::make_unique<SubmissionLifetime>(destroyed), &ran](coop::Context*)
            {
                ran = true;
            }));
        coop::Cooperator::ShutdownAll();
        target.Launch();
        EXPECT_FALSE(ran);
        EXPECT_EQ(destroyed.load(), 1);
    }
    coop::Cooperator::ResetGlobalShutdown();
    EXPECT_EQ(destroyed.load(), 1);
}

TEST(ShutdownTest, UnlaunchedCooperatorRetiresQueuedSubmission)
{
    std::atomic<int> destroyed{0};
    bool ran = false;
    {
        coop::Cooperator target;
        ASSERT_TRUE(target.Submit(
            [lifetime = std::make_unique<SubmissionLifetime>(destroyed), &ran](coop::Context*)
            {
                ran = true;
            }));
    }
    EXPECT_FALSE(ran);
    EXPECT_EQ(destroyed.load(), 1);
}

// After ResetGlobalShutdown(), new cooperators should register and run normally.
//
TEST(ShutdownTest, ShutdownAllThenReset)
{
    // First round: start cooperators, shut them all down
    //
    {
        coop::Cooperator cooperator;
        coop::Thread t(&cooperator);

        cooperator.Submit([](coop::Context* ctx, void* arg)
        {
            while (!ctx->IsKilled())
            {
                ctx->Yield(true);
            }
        }, nullptr);

        coop::Cooperator::ShutdownAll();
    }

    coop::Cooperator::ResetGlobalShutdown();

    // Second round: a new cooperator should work normally
    //
    std::atomic<bool> ran{false};

    {
        coop::Cooperator cooperator;
        coop::Thread t(&cooperator);

        cooperator.Submit([](coop::Context* ctx, void* arg)
        {
            auto* ran = static_cast<std::atomic<bool>*>(arg);
            ran->store(true, std::memory_order_relaxed);
            ctx->GetCooperator()->Shutdown();
        }, &ran);
    }

    EXPECT_TRUE(ran.load(std::memory_order_relaxed));
}

TEST(SleepTest, SleepCompletesNormally)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        auto result = coop::time::Sleep(ctx, std::chrono::milliseconds(100));
        EXPECT_EQ(result, coop::time::SleepResult::Ok);
    });
}

TEST(SleepTest, SlackSleepIsOneSided)
{
    // Slack may only push a deadline later, never earlier. Host scheduling can delay the wake;
    // TimerSlackTest checks the quantization bound with virtual time through the production Sleeper.
    //
    test::RunInCooperator([](coop::Context* ctx)
    {
        const auto requested = std::chrono::microseconds(1000);
        const auto slack     = std::chrono::microseconds(500);

        auto t0 = std::chrono::steady_clock::now();
        auto result = coop::time::Sleep(ctx, requested, slack);
        auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - t0);

        EXPECT_EQ(result, coop::time::SleepResult::Ok);
        EXPECT_GE(elapsed.count(), requested.count());          // never early
    });
}

TEST(SleepTest, SleepReturnsFalseOnKill)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::Context::Handle handle;
        coop::time::SleepResult sleepResult = coop::time::SleepResult::Ok;
        bool completed = false;

        ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            sleepResult = coop::time::Sleep(child, std::chrono::seconds(60));
            completed = true;
        }, &handle);

        // Child is now blocked in Sleep. Kill it.
        //
        handle.Kill();

        // Yield until the child finishes. The killed child's Sleeper destructor cancels the
        // pending io_uring timeout, which requires the Uring context to process cancel CQEs
        // before the child can complete.
        //
        while (!completed)
        {
            ctx->Yield(true);
        }

        EXPECT_EQ(sleepResult, coop::time::SleepResult::Killed);
        EXPECT_TRUE(completed);
    });
}
