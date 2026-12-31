#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <optional>
#include <stdexcept>
#include <cstdlib>
#include <memory>
#include <new>
#include <thread>
#include <utility>
#include <sys/syscall.h>
#include <sys/socket.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include "coop/alloc.h"
#include "coop/cooperator.h"
#include "coop/http/connection.h"
#include "coop/http/transport.h"
#include "coop/cooperate.h"
#include "coop/cooperate_submission.h"
#include "coop/coordinate_with.h"
#include "test_helpers.h"
#include "coop/context.h"
#include "coop/context_var.h"
#include "coop/self.h"
#include "coop/signal.h"
#include "coop/thread.h"

namespace
{
std::array<std::atomic<pid_t>, 8> allocationProbeThreads{};
std::array<std::atomic<unsigned>, 8> allocationProbeCounts{};

#if !COOP_HAVE_TSAN
std::atomic<pid_t> refuseNothrowNew{0};

__attribute__((no_sanitize("thread")))
void RecordSubmissionAllocation()
{
    for (size_t i = 0; i != allocationProbeThreads.size(); ++i)
    {
        pid_t const tracked = allocationProbeThreads[i].load(std::memory_order_relaxed);
        if (tracked != 0 && tracked == syscall(SYS_gettid))
            allocationProbeCounts[i].fetch_add(1, std::memory_order_relaxed);
    }
}
#endif

struct SubmissionAllocationProbe
{
    size_t index;
    explicit SubmissionAllocationProbe(size_t i) : index(i)
    {
        allocationProbeCounts[i].store(0);
        allocationProbeThreads[i].store(syscall(SYS_gettid));
    }
    ~SubmissionAllocationProbe() { allocationProbeThreads[index].store(0); }
    unsigned Count() const { return allocationProbeCounts[index].load(); }
};
}

namespace test
{

void BeginThreadAllocationProbe(size_t slot)
{
    assert(slot < allocationProbeThreads.size());
    allocationProbeCounts[slot].store(0, std::memory_order_relaxed);
    allocationProbeThreads[slot].store(static_cast<pid_t>(syscall(SYS_gettid)),
                                       std::memory_order_release);
}

unsigned EndThreadAllocationProbe(size_t slot)
{
    assert(slot < allocationProbeThreads.size());
    allocationProbeThreads[slot].store(0, std::memory_order_release);
    return allocationProbeCounts[slot].load(std::memory_order_acquire);
}

unsigned ReadThreadAllocationProbe(size_t slot)
{
    assert(slot < allocationProbeThreads.size());
    return allocationProbeCounts[slot].load(std::memory_order_acquire);
}

} // namespace test

void CoopTestBeginAllocationProbe(size_t index, pid_t tid)
{
    assert(index < allocationProbeThreads.size());
    allocationProbeCounts[index].store(0, std::memory_order_relaxed);
    allocationProbeThreads[index].store(tid, std::memory_order_release);
}

unsigned CoopTestReadAllocationProbe(size_t index)
{
    assert(index < allocationProbeThreads.size());
    return allocationProbeCounts[index].load(std::memory_order_acquire);
}

void CoopTestEndAllocationProbe(size_t index)
{
    assert(index < allocationProbeThreads.size());
    allocationProbeThreads[index].store(0, std::memory_order_release);
}
#if !COOP_HAVE_TSAN
extern "C" void* __real_malloc(size_t);
extern "C" __attribute__((no_sanitize("thread"))) void* __wrap_malloc(size_t size)
{
    RecordSubmissionAllocation();
    return __real_malloc(size);
}
extern "C" void* __real_aligned_alloc(size_t, size_t);
extern "C" __attribute__((no_sanitize("thread"))) void* __wrap_aligned_alloc(size_t alignment, size_t size)
{
    RecordSubmissionAllocation();
    return __real_aligned_alloc(alignment, size);
}
extern "C" int __real_posix_memalign(void**, size_t, size_t);
extern "C" __attribute__((no_sanitize("thread"))) int __wrap_posix_memalign(void** pointer, size_t alignment, size_t size)
{
    RecordSubmissionAllocation();
    return __real_posix_memalign(pointer, alignment, size);
}

#define COOP_WRAP_NEW(name) \
    extern "C" void* __real_##name(size_t); \
    extern "C" __attribute__((no_sanitize("thread"))) void* __wrap_##name(size_t size) \
    { RecordSubmissionAllocation(); return __real_##name(size); }
COOP_WRAP_NEW(_Znwm)
COOP_WRAP_NEW(_Znam)
#undef COOP_WRAP_NEW

#define COOP_WRAP_NOTHROW_NEW(name) \
    extern "C" void* __real_##name(size_t, std::nothrow_t const&) noexcept; \
    extern "C" __attribute__((no_sanitize("thread"))) void* __wrap_##name(size_t size, std::nothrow_t const& tag) noexcept \
    { \
        RecordSubmissionAllocation(); \
        pid_t const tid = refuseNothrowNew.load(std::memory_order_relaxed); \
        if (tid && tid == syscall(SYS_gettid)) return nullptr; \
        return __real_##name(size, tag); \
    }
COOP_WRAP_NOTHROW_NEW(_ZnwmRKSt9nothrow_t)
COOP_WRAP_NOTHROW_NEW(_ZnamRKSt9nothrow_t)
#undef COOP_WRAP_NOTHROW_NEW

#define COOP_WRAP_ALIGNED_NEW(name) \
    extern "C" void* __real_##name(size_t, std::align_val_t); \
    extern "C" __attribute__((no_sanitize("thread"))) void* __wrap_##name(size_t size, std::align_val_t alignment) \
    { RecordSubmissionAllocation(); return __real_##name(size, alignment); }
COOP_WRAP_ALIGNED_NEW(_ZnwmSt11align_val_t)
COOP_WRAP_ALIGNED_NEW(_ZnamSt11align_val_t)
#undef COOP_WRAP_ALIGNED_NEW

#define COOP_WRAP_ALIGNED_NOTHROW_NEW(name) \
    extern "C" void* __real_##name(size_t, std::align_val_t, std::nothrow_t const&) noexcept; \
    extern "C" __attribute__((no_sanitize("thread"))) void* __wrap_##name(size_t size, std::align_val_t alignment, \
                                 std::nothrow_t const& tag) noexcept \
    { RecordSubmissionAllocation(); return __real_##name(size, alignment, tag); }
COOP_WRAP_ALIGNED_NOTHROW_NEW(_ZnwmSt11align_val_tRKSt9nothrow_t)
COOP_WRAP_ALIGNED_NOTHROW_NEW(_ZnamSt11align_val_tRKSt9nothrow_t)
#undef COOP_WRAP_ALIGNED_NOTHROW_NEW
#endif // !COOP_HAVE_TSAN

namespace coop
{
// Test-only access isolates the real completion path from stack allocation and unrelated
// scheduler work, and selects the final-drain branch without a wall-clock shutdown race.
struct CooperateSubmissionTestAccess
{
    static unsigned Borrowers(CooperateSubmission& submission)
    {
        std::lock_guard<std::mutex> lock(submission.m_lock);
        return submission.m_borrowers;
    }
    template<typename State>
    static void ObserveCancellation(CooperateSubmission& submission)
    {
        submission.m_cancellation.m_invoke = [](SubmissionEntry* entry, Context*)
        {
            auto* owner = static_cast<CooperateSubmission::Cancellation*>(entry)->owner;
            static_cast<State*>(owner->m_state)->inNotification = true;
            owner->DeliverCancellation();
        };
    }
    static bool Waiting(CooperateSubmission& submission)
    { return submission.m_waiting.load(std::memory_order_acquire); }
    static bool LatchReady(CooperateSubmission const& submission)
    { return submission.m_done.IsReady(); }
    static void FailNextStackAllocation(Cooperator& target)
    { target.m_stackPool.FailNextAllocationForTesting(); }
    static void DrainRemaining(Cooperator& target) { target.DrainRemainingSubmissions(); }
    static bool HasSubmissions(Cooperator& target)
    { return target.HasSubmissions(std::memory_order_acquire); }
    struct CompletionProbe : SubmissionEntry
    {
        CooperateSubmission* submission;
        unsigned allocations{99};
        CountdownLatch finished{1};
        explicit CompletionProbe(CooperateSubmission* slot) : submission(slot)
        {
            m_inline = true;
            m_invoke = [](SubmissionEntry* entry, Context*)
            {
                auto* probe = static_cast<CompletionProbe*>(entry);
                {
                    SubmissionAllocationProbe allocations(1);
                    probe->submission->Release();
                    probe->allocations = allocations.Count();
                }
                probe->finished.Arrive();
            };
            m_destroy = [](SubmissionEntry*) {};
        }
    };
    static void HoldCompletion(CooperateSubmission& submission)
    {
        std::lock_guard<std::mutex> lock(submission.m_lock);
        ++submission.m_borrowers;
    }
    static void QueueCompletionProbe(Cooperator& target, CompletionProbe& probe)
    { target.PushSubmission(&probe, true); }
};
}

TEST(CooperateTest, BasicCooperate)
{
    // Two cooperators on separate threads. Cooperate dispatches work from one to the other
    // and the handle confirms spawn success.
    //
    coop::Cooperator target;
    coop::Thread targetThread(&target);

    std::atomic<bool> workRan{false};

    {
        coop::Cooperator caller;
        coop::Thread callerThread(&caller);

        caller.Submit([&](coop::Context* ctx)
        {
            coop::CooperateHandle handle(ctx);

            bool enqueued = target.Cooperate([&workRan](coop::Context*)
            {
                workRan.store(true, std::memory_order_release);
            }, &handle);
            EXPECT_TRUE(enqueued);

            bool spawned = handle.Wait(ctx);
            EXPECT_TRUE(spawned);

            // Give the work time to complete (it runs on target cooperator).
            //
            auto deadline = std::chrono::steady_clock::now()
                + std::chrono::milliseconds(2000);
            while (!workRan.load(std::memory_order_acquire)
                   && std::chrono::steady_clock::now() < deadline)
            {
                ctx->Yield(true);
            }
            EXPECT_TRUE(workRan.load(std::memory_order_acquire));

            caller.Shutdown();
        });
    }
    // callerThread destructor joined above

    target.Shutdown();
}

TEST(CooperateTest, CooperateFireAndForget)
{
    // Cooperate with handle = nullptr — work should still execute.
    //
    coop::Cooperator target;
    coop::Thread targetThread(&target);

    std::atomic<bool> workRan{false};

    {
        coop::Cooperator caller;
        coop::Thread callerThread(&caller);

        caller.Submit([&](coop::Context* ctx)
        {
            bool enqueued = target.Cooperate([&workRan](coop::Context*)
            {
                workRan.store(true, std::memory_order_release);
            });
            EXPECT_TRUE(enqueued);

            // Give the work time to complete.
            //
            auto deadline = std::chrono::steady_clock::now()
                + std::chrono::milliseconds(2000);
            while (!workRan.load(std::memory_order_acquire)
                   && std::chrono::steady_clock::now() < deadline)
            {
                ctx->Yield(true);
            }
            EXPECT_TRUE(workRan.load(std::memory_order_acquire));

            caller.Shutdown();
        });
    }

    target.Shutdown();
}

TEST(CooperateTest, CooperateSelfFastPath)
{
    // Cooperate to own cooperator — inline spawn + immediate handle signal.
    //
    coop::Cooperator cooperator;
    coop::Thread t(&cooperator);

    cooperator.Submit([&](coop::Context* ctx)
    {
        bool workRan = false;
        coop::CooperateHandle handle(ctx);

        bool result = ctx->GetCooperator()->Cooperate([&workRan](coop::Context*)
        {
            workRan = true;
        }, &handle);

        EXPECT_TRUE(result);

        // Self-cooperator fast path: handle is signaled synchronously.
        //
        EXPECT_TRUE(handle.m_completion.IsReady());
        EXPECT_TRUE(handle.m_spawnOk);
        EXPECT_TRUE(workRan);

        cooperator.Shutdown();
    });
}

TEST(CooperateTest, CooperateTargetShutdown)
{
    // Target is shutting down — Cooperate returns false, handle is NOT signaled.
    //
    coop::Cooperator target;
    {
        coop::Thread targetThread(&target);
        target.Shutdown();
    }

    coop::Cooperator caller;
    coop::Thread callerThread(&caller);

    caller.Submit([&](coop::Context* ctx)
    {
        coop::CooperateHandle handle(ctx);

        bool enqueued = target.Cooperate([](coop::Context*) {}, &handle);
        EXPECT_FALSE(enqueued);

        // Handle should NOT have been signaled since we returned false immediately.
        //
        EXPECT_FALSE(handle.m_completion.IsReady());

        caller.Shutdown();
    });
}

TEST(CooperateTest, CooperateSpawnBeforeWorkCompletes)
{
    // The handle signals spawn success, not work completion. Verify by holding the work
    // open with a gate that the caller controls — the handle fires while work is blocked.
    //
    coop::Cooperator target;
    coop::Thread targetThread(&target);

    std::atomic<bool> workStarted{false};
    std::atomic<bool> workDone{false};
    std::atomic<bool> releaseGate{false};

    {
        coop::Cooperator caller;
        coop::Thread callerThread(&caller);

        caller.Submit([&](coop::Context* ctx)
        {
            coop::CooperateHandle handle(ctx);

            bool enqueued = target.Cooperate(
                [&workStarted, &workDone, &releaseGate](coop::Context* wCtx)
                {
                    workStarted.store(true, std::memory_order_release);

                    // Spin-yield until the caller releases us. This ensures the work is
                    // still running when the handle fires.
                    //
                    while (!releaseGate.load(std::memory_order_acquire))
                        wCtx->Yield(true);

                    workDone.store(true, std::memory_order_release);
                }, &handle);
            EXPECT_TRUE(enqueued);

            bool spawned = handle.Wait(ctx);
            EXPECT_TRUE(spawned);

            // The work should have started (spawned) but not completed (gate is closed).
            //
            // Wait for the work to confirm it started.
            //
            auto deadline = std::chrono::steady_clock::now()
                + std::chrono::milliseconds(2000);
            while (!workStarted.load(std::memory_order_acquire)
                   && std::chrono::steady_clock::now() < deadline)
            {
                ctx->Yield(true);
            }
            EXPECT_TRUE(workStarted.load(std::memory_order_acquire));
            EXPECT_FALSE(workDone.load(std::memory_order_acquire));

            // Release the gate so the work can complete.
            //
            releaseGate.store(true, std::memory_order_release);

            deadline = std::chrono::steady_clock::now()
                + std::chrono::milliseconds(2000);
            while (!workDone.load(std::memory_order_acquire)
                   && std::chrono::steady_clock::now() < deadline)
            {
                ctx->Yield(true);
            }
            EXPECT_TRUE(workDone.load(std::memory_order_acquire));

            caller.Shutdown();
        });
    }

    target.Shutdown();
}

namespace
{
struct OwnedWork
{
    std::atomic<unsigned> bodies{0};
    std::atomic<unsigned> completions{0};
    coop::CountdownLatch started{1};
    coop::CountdownLatch childCleanup{1};
    coop::CountdownLatch releaseChild{1};
    std::atomic<bool> childFinished{false};

    static void Body(coop::Context*, void* state)
    {
        ++static_cast<OwnedWork*>(state)->bodies;
    }

    static void Complete(void* state, coop::CooperateSubmission::Status)
    {
        ++static_cast<OwnedWork*>(state)->completions;
    }

    static void WithChild(coop::Context* ctx, void* state)
    {
        auto* work = static_cast<OwnedWork*>(state);
        ++work->bodies;
        EXPECT_TRUE(ctx->GetCooperator()->Spawn([work](coop::Context* child)
        {
            child->GetKilledSignal()->Wait(child);
            work->childCleanup.Arrive();
            work->releaseChild.Wait(child);
            work->childFinished.store(true, std::memory_order_release);
        }));
        work->started.Arrive();
        ctx->GetKilledSignal()->Wait(ctx);
    }
};
} // namespace

namespace
{
struct OwnedContextCleanup
{
    bool* finished{nullptr};
    void (*cleanup)(void*){nullptr};
    void* state{nullptr};
    ~OwnedContextCleanup()
    {
        if (finished) *finished = true;
        if (cleanup) cleanup(state);
    }
};
coop::ContextVar<OwnedContextCleanup> ownedContextCleanup;
}

TEST(CooperateTest, OwnedQueuedCancellationNeverInvokesBody)
{
    coop::Cooperator target;
    OwnedWork work;
    test::RunInCooperator([&](coop::Context* ctx)
    {
        coop::CooperateSubmission submission(OwnedWork::Body, &work, OwnedWork::Complete);
        ASSERT_TRUE(target.Cooperate(submission));
        submission.Cancel();
        {
            coop::Thread targetThread(&target);
            EXPECT_EQ(submission.Wait(ctx), coop::CooperateSubmission::Status::Cancelled);
            target.Shutdown();
        }
        EXPECT_EQ(work.bodies.load(), 0u);
        EXPECT_EQ(work.completions.load(), 1u);
    });
}

TEST(CooperateTest, OwnedRunningCancellationJoinsEveryAttachedBorrower)
{
    coop::Cooperator target;
    coop::Thread targetThread(&target);
    OwnedWork work;
    test::RunInCooperator([&](coop::Context* ctx)
    {
        coop::CooperateSubmission submission(OwnedWork::WithChild, &work, OwnedWork::Complete);
        ASSERT_TRUE(target.Cooperate(submission));
        work.started.Wait(ctx);
        EXPECT_FALSE(target.Cooperate(submission));
        EXPECT_EQ(submission.GetStatus(), coop::CooperateSubmission::Status::Running);
        bool returned = false;
        coop::CountdownLatch joined(1);
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            unsigned allocations;
            {
                SubmissionAllocationProbe probe(0);
                submission.Cancel();
                allocations = probe.Count();
            }
            EXPECT_EQ(allocations, 0u);
            EXPECT_EQ(submission.CancelAndWait(child),
                      coop::CooperateSubmission::Status::Killed);
            returned = true;
            joined.Arrive();
        }));
        work.childCleanup.Wait(ctx);
        EXPECT_FALSE(returned);
        EXPECT_FALSE(work.childFinished.load(std::memory_order_acquire));
        work.releaseChild.Arrive();
        joined.Wait(ctx);
        EXPECT_TRUE(work.childFinished.load(std::memory_order_acquire));
        EXPECT_EQ(work.bodies.load(), 1u);
        EXPECT_EQ(work.completions.load(), 1u);
    });
    target.Shutdown();
}

TEST(CooperateTest, OwnedClosedTargetRefusesAndCompletesExactlyOnce)
{
    coop::Cooperator target;
    target.Shutdown();
    OwnedWork work;
    test::RunInCooperator([&](coop::Context* ctx)
    {
        coop::CooperateSubmission submission(OwnedWork::Body, &work, OwnedWork::Complete);
        EXPECT_FALSE(target.Cooperate(submission));
        EXPECT_EQ(submission.Wait(ctx), coop::CooperateSubmission::Status::Refused);
        submission.Cancel();
        EXPECT_EQ(work.bodies.load(), 0u);
        EXPECT_EQ(work.completions.load(), 1u);
    });
}

TEST(CooperateTest, OwnedShutdownReturnsEveryQueuedSubmission)
{
    coop::Cooperator target;
    OwnedWork work;
    test::RunInCooperator([&](coop::Context* ctx)
    {
        constexpr size_t count = 64;
        std::array<std::optional<coop::CooperateSubmission>, count> submissions;
        for (auto& submission : submissions)
        {
            submission.emplace(OwnedWork::Body, &work, OwnedWork::Complete);
            ASSERT_TRUE(target.Cooperate(*submission));
        }
        target.Shutdown();
        {
            coop::Thread targetThread(&target);
            for (auto& submission : submissions)
                EXPECT_EQ(submission->Wait(ctx), coop::CooperateSubmission::Status::Refused);
        }
        EXPECT_EQ(work.bodies.load(), 0u);
        EXPECT_EQ(work.completions.load(), count);
    }, {.priority = 0, .stackSize = 65536});
}

TEST(CooperateTest, OwnedKilledWaitCancelsAndJoinsWork)
{
    coop::Cooperator target;
    coop::Thread targetThread(&target);
    OwnedWork work;
    test::RunInCooperator([&](coop::Context* ctx)
    {
        coop::CooperateSubmission submission([](coop::Context* worker, void* state)
        {
            auto* work = static_cast<OwnedWork*>(state);
            ++work->bodies;
            work->started.Arrive();
            worker->GetKilledSignal()->Wait(worker);
        }, &work, OwnedWork::Complete);
        ASSERT_TRUE(target.Cooperate(submission));
        work.started.Wait(ctx);
        ctx->KillSelf(coop::KillCause::Kill);
        EXPECT_EQ(submission.Wait(ctx), coop::CooperateSubmission::Status::Killed);
        EXPECT_EQ(work.bodies.load(), 1u);
        EXPECT_EQ(work.completions.load(), 1u);
    });
    target.Shutdown();
}

TEST(CooperateTest, OwnedCancellationRaceCompletesOnce)
{
    coop::Cooperator target;
    coop::Thread targetThread(&target);
    test::RunInCooperator([&](coop::Context* ctx)
    {
        for (unsigned round = 0; round != 128; ++round)
        {
            OwnedWork work;
            coop::CooperateSubmission submission(OwnedWork::Body, &work, OwnedWork::Complete);
            ASSERT_TRUE(target.Cooperate(submission));
            std::thread cancel([&] { submission.Cancel(); });
            auto const status = submission.Wait(ctx);
            cancel.join();
            EXPECT_TRUE(status == coop::CooperateSubmission::Status::Completed ||
                        status == coop::CooperateSubmission::Status::Cancelled ||
                        status == coop::CooperateSubmission::Status::Killed);
            EXPECT_LE(work.bodies.load(), 1u);
            EXPECT_EQ(work.completions.load(), 1u);
        }
    });
    target.Shutdown();
}

TEST(CooperateTest, OwnedSubmissionAndCompletionDoNotAllocate)
{
    coop::Cooperator target;
    struct State
    {
        coop::CooperateSubmissionTestAccess::CompletionProbe* probe{nullptr};
        unsigned completions{0};
    } state;
    coop::CooperateSubmission submission([](coop::Context*, void* borrowed)
    {
        ownedContextCleanup->state = borrowed;
        ownedContextCleanup->cleanup = [](void* borrowed)
        {
            auto* state = static_cast<State*>(borrowed);
            coop::CooperateSubmissionTestAccess::QueueCompletionProbe(
                *coop::Self()->GetCooperator(), *state->probe);
        };
    }, &state, [](void* borrowed, coop::CooperateSubmission::Status)
    { ++static_cast<State*>(borrowed)->completions; });
    // Retain one extra notification borrower, exactly as running cancellation does.
    // Its inline entry is queued during ContextVar teardown, after which the worker
    // retires before the entry can run. The probe scopes only the real final Release,
    // callback and latch arrival on the target owner; scheduler/logging/stack work is outside.
    coop::CooperateSubmissionTestAccess::CompletionProbe completionProbe(&submission);
    state.probe = &completionProbe;
    coop::CooperateSubmissionTestAccess::HoldCompletion(submission);
    unsigned submitAllocations;
    bool accepted;
    {
        SubmissionAllocationProbe probe(0);
        accepted = target.Cooperate(submission);
        submitAllocations = probe.Count();
    }
    EXPECT_TRUE(accepted);
    EXPECT_EQ(submitAllocations, 0u);
    {
        coop::Thread targetThread(&target);
        test::RunInCooperator([&](coop::Context* ctx)
        {
            EXPECT_EQ(submission.Wait(ctx), coop::CooperateSubmission::Status::Completed);
            completionProbe.finished.Wait(ctx);
            EXPECT_EQ(completionProbe.allocations, 0u);
        });
        target.Shutdown();
    }
    EXPECT_EQ(state.completions, 1u);
}


TEST(HttpSendPolicyTest, ImmediatePlaintextPolicySendDoesNotAllocate)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        int fds[2];
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds), 0);
        coop::io::Descriptor client(fds[0]);
        coop::io::Descriptor server(fds[1]);
        using Connection = coop::http::Connection<coop::http::PlaintextTransport>;
        auto conn = ctx->Allocate<Connection>(Connection::ExtraBytes(),
            coop::http::PlaintextTransport(server), ctx, ctx->GetCooperator());
        const char payload[] = "x";
        struct Counters
        {
            size_t calls = 0;
            size_t accepted = 0;
            static coop::io::SendPolicy::Decision Update(void* user, size_t bytes, int64_t)
            {
                auto& counters = *static_cast<Counters*>(user);
                ++counters.calls;
                counters.accepted += bytes;
                return {};
            }
        } counters;
        coop::io::SendPolicy policy{Counters::Update, &counters};
        // Warm the ordinary socket path before measuring the policy's first use.
        ASSERT_TRUE(conn->SendRawBytes(payload, sizeof(payload) - 1));
        char received;
        ASSERT_EQ(recv(client.m_fd, &received, 1, MSG_DONTWAIT), 1);
        bool installed = false, sent = false, cleared = false;
        unsigned allocations;
        {
            SubmissionAllocationProbe probe(0);
            installed = conn->SetSendPolicy(&policy);
            sent = conn->SendRawBytes(payload, sizeof(payload) - 1);
            cleared = conn->SetSendPolicy(nullptr);
            allocations = probe.Count();
        }
        EXPECT_TRUE(installed);
        EXPECT_TRUE(sent);
        EXPECT_TRUE(cleared);
        EXPECT_EQ(allocations, 0u);
        EXPECT_GE(counters.calls, 2u);
        EXPECT_EQ(counters.accepted, 1u);
        EXPECT_EQ(recv(client.m_fd, &received, 1, MSG_DONTWAIT), 1);
        EXPECT_EQ(received, payload[0]);
    });
}

TEST(CooperateTest, OwnedAllocationWitnessCoversEveryAllocatorShape)
{
#if COOP_HAVE_TSAN
    GTEST_SKIP() << "allocator --wrap disabled under TSan to preserve symbolizer allocator";
#endif
    auto witness = [](auto allocate)
    {
        unsigned allocations;
        {
            SubmissionAllocationProbe probe(0);
            allocate();
            allocations = probe.Count();
        }
        EXPECT_GE(allocations, 1u);
    };
    witness([] { void* (*volatile allocate)(size_t) = std::malloc;
                 auto* p = allocate(64); std::free(p); });
    witness([] { void* (*volatile allocate)(size_t, size_t) = std::aligned_alloc;
                 auto* p = allocate(64, 64); std::free(p); });
    witness([] { void* p; EXPECT_EQ(posix_memalign(&p, 64, 64), 0); std::free(p); });
    witness([] { auto* p = ::operator new(64); ::operator delete(p); });
    witness([] { auto* p = ::operator new[](64); ::operator delete[](p); });
    witness([] { auto* p = ::operator new(64, std::nothrow); ::operator delete(p); });
    witness([] { auto* p = ::operator new[](64, std::nothrow); ::operator delete[](p); });
    witness([] { auto* p = ::operator new(64, std::align_val_t(64));
                 ::operator delete(p, std::align_val_t(64)); });
    witness([] { auto* p = ::operator new[](64, std::align_val_t(64));
                 ::operator delete[](p, std::align_val_t(64)); });
    witness([] { auto* p = ::operator new(64, std::align_val_t(64), std::nothrow);
                 ::operator delete(p, std::align_val_t(64)); });
    witness([] { auto* p = ::operator new[](64, std::align_val_t(64), std::nothrow);
                 ::operator delete[](p, std::align_val_t(64)); });
}

TEST(CooperateTest, OwnedBodyReturnCancelsAndJoinsAttachedChildren)
{
    coop::Cooperator target;
    coop::Thread targetThread(&target);
    OwnedWork work;
    test::RunInCooperator([&](coop::Context* ctx)
    {
        coop::CooperateSubmission submission([](coop::Context* worker, void* state)
        {
            auto* work = static_cast<OwnedWork*>(state);
            EXPECT_TRUE(worker->GetCooperator()->Spawn([work](coop::Context* child)
            {
                child->GetKilledSignal()->Wait(child);
                work->childCleanup.Arrive();
                work->releaseChild.Wait(child);
                work->childFinished.store(true, std::memory_order_release);
            }));
            work->started.Arrive();
        }, &work, OwnedWork::Complete);
        ASSERT_TRUE(target.Cooperate(submission));
        work.started.Wait(ctx);
        work.childCleanup.Wait(ctx);
        EXPECT_EQ(work.completions.load(), 0u);
        submission.Cancel(); // Body outcome is frozen even while attached children retire.
        work.releaseChild.Arrive();
        EXPECT_EQ(submission.Wait(ctx), coop::CooperateSubmission::Status::Completed);
        EXPECT_TRUE(work.childFinished.load(std::memory_order_acquire));
        EXPECT_EQ(work.completions.load(), 1u);
    });
    target.Shutdown();
}

TEST(CooperateTest, OwnedShutdownAdmissionRaceRetiresEverySlot)
{
    coop::Cooperator target;
    coop::Thread targetThread(&target);
    OwnedWork work;
    test::RunInCooperator([&](coop::Context* ctx)
    {
        constexpr size_t count = 64;
        std::array<std::optional<coop::CooperateSubmission>, count> submissions;
        std::binary_semaphore startShutdown(0);
        std::thread shutdown([&]
        {
            startShutdown.acquire();
            target.Shutdown();
        });
        for (size_t i = 0; i != count; ++i)
        {
            submissions[i].emplace(OwnedWork::Body, &work, OwnedWork::Complete);
            target.Cooperate(*submissions[i]);
            if (i == 8)
                startShutdown.release();
        }
        shutdown.join();
        for (auto& submission : submissions)
        {
            auto const status = submission->Wait(ctx);
            EXPECT_TRUE(status == coop::CooperateSubmission::Status::Completed ||
                        status == coop::CooperateSubmission::Status::Cancelled ||
                        status == coop::CooperateSubmission::Status::Killed ||
                        status == coop::CooperateSubmission::Status::Refused);
        }
        EXPECT_LE(work.bodies.load(), count);
        EXPECT_EQ(work.completions.load(), count);
    }, {.priority = 0, .stackSize = 65536});
}

TEST(CooperateTest, OwnedDeadlineWaitCancelsAndJoinsWork)
{
    coop::Cooperator target;
    coop::Thread targetThread(&target);
    OwnedWork work;
    test::RunInCooperator([&](coop::Context* ctx)
    {
        coop::CooperateSubmission submission([](coop::Context* worker, void* state)
        {
            auto* work = static_cast<OwnedWork*>(state);
            work->started.Arrive();
            worker->GetKilledSignal()->Wait(worker);
        }, &work, OwnedWork::Complete);
        ASSERT_TRUE(target.Cooperate(submission));
        work.started.Wait(ctx);
        ctx->SetDeadline(1);
        EXPECT_EQ(submission.Wait(ctx), coop::CooperateSubmission::Status::Killed);
        EXPECT_EQ(ctx->WhyKilled(), coop::KillCause::Deadline);
        EXPECT_EQ(work.completions.load(), 1u);
    });
    target.Shutdown();
}

TEST(CooperateTest, OwnedSelfSubmissionJoinsCompletion)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        OwnedWork work;
        coop::CooperateSubmission submission(OwnedWork::Body, &work, OwnedWork::Complete);
        ASSERT_TRUE(ctx->GetCooperator()->Cooperate(submission));
        EXPECT_EQ(submission.Wait(ctx), coop::CooperateSubmission::Status::Completed);
        EXPECT_EQ(work.bodies.load(), 1u);
        EXPECT_EQ(work.completions.load(), 1u);
    });
}

TEST(CooperateTest, OwnedCompletionFollowsContextVariableRetirement)
{
    coop::Cooperator target;
    coop::Thread targetThread(&target);
    test::RunInCooperator([&](coop::Context* ctx)
    {
        struct State
        {
            bool cleaned{false};
            bool completeAfterCleanup{false};
            bool completedOnScheduler{false};
        } state;
        coop::CooperateSubmission submission([](coop::Context*, void* borrowed)
        {
            ownedContextCleanup->finished = &static_cast<State*>(borrowed)->cleaned;
        }, &state, [](void* borrowed, coop::CooperateSubmission::Status)
        {
            auto* state = static_cast<State*>(borrowed);
            state->completeAfterCleanup = state->cleaned;
            state->completedOnScheduler = coop::Self() == nullptr;
        });
        ASSERT_TRUE(target.Cooperate(submission));
        EXPECT_EQ(submission.Wait(ctx), coop::CooperateSubmission::Status::Completed);
        EXPECT_TRUE(state.completeAfterCleanup);
        EXPECT_TRUE(state.completedOnScheduler);
    });
    target.Shutdown();
}

TEST(CooperateTest, OwnedUnlaunchedTargetDestructionReturnsSubmission)
{
    OwnedWork work;
    coop::CooperateSubmission submission(OwnedWork::Body, &work, OwnedWork::Complete);
    {
        coop::Cooperator target;
        ASSERT_TRUE(target.Cooperate(submission));
    }
    EXPECT_EQ(work.bodies.load(), 0u);
    EXPECT_EQ(work.completions.load(), 1u);
    test::RunInCooperator([&](coop::Context* ctx)
    {
        EXPECT_EQ(submission.Wait(ctx), coop::CooperateSubmission::Status::Refused);
    });
}

TEST(CooperateTest, OwnedGlobalRegistrationRefusalReturnsSubmission)
{
    OwnedWork work;
    coop::CooperateSubmission submission(OwnedWork::Body, &work, OwnedWork::Complete);
    coop::Cooperator target;
    ASSERT_TRUE(target.Cooperate(submission));
    coop::Cooperator::ShutdownAll();
    target.Launch();
    coop::Cooperator::ResetGlobalShutdown();
    EXPECT_EQ(work.bodies.load(), 0u);
    EXPECT_EQ(work.completions.load(), 1u);
    test::RunInCooperator([&](coop::Context* ctx)
    {
        EXPECT_EQ(submission.Wait(ctx), coop::CooperateSubmission::Status::Refused);
    });
}

TEST(CooperateTest, OwnedLateCancellationPreservesReturnedBodyOutcome)
{
    coop::Cooperator target;
    coop::Thread targetThread(&target);
    struct State
    {
        coop::CountdownLatch cleanupRegistered{1};
        coop::CountdownLatch releaseCleanup{1};
    } state;
    test::RunInCooperator([&](coop::Context* ctx)
    {
        coop::CooperateSubmission submission([](coop::Context*, void* borrowed)
        {
            ownedContextCleanup->state = borrowed;
            ownedContextCleanup->cleanup = [](void* borrowed)
            {
                auto* state = static_cast<State*>(borrowed);
                state->releaseCleanup.WaitKill(coop::Self(), nullptr, state, [](void* borrowed)
                { static_cast<State*>(borrowed)->cleanupRegistered.Arrive(); });
            };
        }, &state);
        ASSERT_TRUE(target.Cooperate(submission));
        state.cleanupRegistered.Wait(ctx);
        // The body has returned and its ContextVar destructor registered a real wait.
        submission.Cancel();
        state.releaseCleanup.Arrive();
        EXPECT_EQ(submission.Wait(ctx), coop::CooperateSubmission::Status::Completed);
    });
    target.Shutdown();
}

TEST(CooperateTest, OwnedCancellationNotificationCanBeLastBorrower)
{
    coop::Cooperator target;
    coop::Thread targetThread(&target);
    struct State
    {
        coop::CooperateSubmission* submission{nullptr};
        bool sawTwoBorrowers{false};
        bool completedInNotification{false};
        bool inNotification{false};
        unsigned completions{0};
    } state;
    test::RunInCooperator([&](coop::Context* ctx)
    {
        coop::CooperateSubmission submission([](coop::Context*, void* borrowed)
        {
            ownedContextCleanup->state = borrowed;
            ownedContextCleanup->cleanup = [](void* borrowed)
            {
                auto* state = static_cast<State*>(borrowed);
                state->submission->Cancel();
                state->sawTwoBorrowers =
                    coop::CooperateSubmissionTestAccess::Borrowers(*state->submission) == 2;
                // No yield: the context retires and drops its borrower before this queued
                // cancellation can run. Its notification must release the final borrower.
            };
        }, &state, [](void* borrowed, coop::CooperateSubmission::Status result)
        {
            auto* state = static_cast<State*>(borrowed);
            state->completedInNotification = state->inNotification;
            ++state->completions;
            EXPECT_EQ(result, coop::CooperateSubmission::Status::Completed);
        });
        state.submission = &submission;
        coop::CooperateSubmissionTestAccess::ObserveCancellation<State>(submission);
        ASSERT_TRUE(target.Cooperate(submission));
        EXPECT_EQ(submission.Wait(ctx), coop::CooperateSubmission::Status::Completed);
        EXPECT_TRUE(state.sawTwoBorrowers);
        EXPECT_TRUE(state.completedInNotification);
        EXPECT_EQ(state.completions, 1u);
    });
    target.Shutdown();
}

TEST(CooperateTest, OwnedRunningCancellationSurvivesRefusedNotification)
{
    coop::Cooperator target;
    struct State
    {
        coop::CooperateSubmission* submission{nullptr};
        unsigned allocations{99};
        unsigned borrowers{0};
        unsigned completions{0};
    } state;
    coop::CooperateSubmission submission([](coop::Context* ctx, void* borrowed)
    {
        auto* state = static_cast<State*>(borrowed);
        ctx->GetCooperator()->Shutdown();
        {
            SubmissionAllocationProbe probe(1);
            state->submission->Cancel();
            state->allocations = probe.Count();
        }
        state->borrowers = coop::CooperateSubmissionTestAccess::Borrowers(*state->submission);
        // The cancel notification was refused after admission closed. The scheduler's
        // shutdown sweep must supply the kill, without retaining a phantom borrower.
        ctx->GetKilledSignal()->Wait(ctx);
    }, &state, [](void* borrowed, coop::CooperateSubmission::Status)
    { ++static_cast<State*>(borrowed)->completions; });
    state.submission = &submission;
    ASSERT_TRUE(target.Cooperate(submission));
    {
        coop::Thread targetThread(&target);
        test::RunInCooperator([&](coop::Context* ctx)
        { EXPECT_EQ(submission.Wait(ctx), coop::CooperateSubmission::Status::Killed); });
    }
    EXPECT_EQ(state.allocations, 0u);
    EXPECT_EQ(state.borrowers, 1u);
    EXPECT_EQ(state.completions, 1u);
}

TEST(CooperateTest, OwnedFinalDrainConsumesQueuedCancellationExactlyOnce)
{
    coop::Cooperator target;
    coop::Thread targetThread(&target);
    struct State
    {
        coop::CooperateSubmission* submission{nullptr};
        unsigned beforeDrain{0};
        unsigned afterDrain{0};
        unsigned completions{0};
    } state;
    test::RunInCooperator([&](coop::Context* ctx)
    {
        coop::CooperateSubmission submission([](coop::Context*, void* borrowed)
        {
            ownedContextCleanup->state = borrowed;
            ownedContextCleanup->cleanup = [](void* borrowed)
            {
                auto* state = static_cast<State*>(borrowed);
                state->submission->Cancel();
                state->beforeDrain =
                    coop::CooperateSubmissionTestAccess::Borrowers(*state->submission);
                // Force the real final-drain branch on the owner with a real queued
                // cancellation node; ordinary scheduler pickup cannot run before this.
                auto* target = coop::Self()->GetCooperator();
                coop::CooperateSubmissionTestAccess::DrainRemaining(*target);
                state->afterDrain =
                    coop::CooperateSubmissionTestAccess::Borrowers(*state->submission);
            };
        }, &state, [](void* borrowed, coop::CooperateSubmission::Status)
        { ++static_cast<State*>(borrowed)->completions; });
        state.submission = &submission;
        ASSERT_TRUE(target.Cooperate(submission));
        EXPECT_EQ(submission.Wait(ctx), coop::CooperateSubmission::Status::Completed);
        EXPECT_EQ(state.beforeDrain, 2u);
        EXPECT_EQ(state.afterDrain, 1u);
        EXPECT_EQ(state.completions, 1u);
    });
    target.Shutdown();
}

TEST(CooperateTest, OwnedPlainThreadSuccessorFreesOnlyAfterRetirement)
{
    coop::Cooperator target;
    coop::Thread targetThread(&target);
    struct Operation
    {
        std::atomic<bool> callbackPublished{false};
        bool effect{false};
        coop::CooperateSubmission submission{
            [](coop::Context*, void* borrowed)
            { static_cast<Operation*>(borrowed)->effect = true; }, this,
            [](void* borrowed, coop::CooperateSubmission::Status result)
            {
                auto* op = static_cast<Operation*>(borrowed);
                EXPECT_EQ(result, coop::CooperateSubmission::Status::Completed);
                EXPECT_FALSE(op->submission.IsRetired());
                op->callbackPublished.store(true, std::memory_order_release);
            }};
    };
    auto* op = new Operation;
    std::atomic<bool> submitReturned{false};
    // The successor is already alive when the callback publishes. It intentionally never
    // uses a cooperative Context or Wait, and must not treat callback delivery as retirement.
    std::thread successor([op, &submitReturned]
    {
        while (!op->callbackPublished.load(std::memory_order_acquire))
            std::this_thread::yield();
        while (!op->submission.IsRetired())
            std::this_thread::yield();
        while (!submitReturned.load(std::memory_order_acquire))
            std::this_thread::yield();
        EXPECT_TRUE(op->effect);
        delete op;
    });
    // Join publication as well as library retirement before the successor frees storage.
    EXPECT_TRUE(target.Cooperate(op->submission));
    submitReturned.store(true, std::memory_order_release);
    successor.join();
    target.Shutdown();
}

TEST(CooperateTest, OwnedIdleWaitAndRepeatedSubmissionAreRefusedSafely)
{
    coop::Cooperator target;
    OwnedWork work;
    coop::CooperateSubmission submission(OwnedWork::Body, &work, OwnedWork::Complete);
    test::RunInCooperator([&](coop::Context* ctx)
    {
        EXPECT_EQ(submission.Wait(ctx), coop::CooperateSubmission::Status::Idle);
        EXPECT_TRUE(submission.IsRetired());
        EXPECT_TRUE(target.Cooperate(submission));
        EXPECT_FALSE(target.Cooperate(submission));
        EXPECT_EQ(submission.GetStatus(), coop::CooperateSubmission::Status::Queued);
        {
            coop::Thread targetThread(&target);
            EXPECT_EQ(submission.Wait(ctx), coop::CooperateSubmission::Status::Completed);
            EXPECT_FALSE(target.Cooperate(submission));
            EXPECT_EQ(submission.GetStatus(), coop::CooperateSubmission::Status::Completed);
            EXPECT_TRUE(submission.IsRetired());
            target.Shutdown();
        }
    });
    EXPECT_EQ(work.bodies.load(), 1u);
    EXPECT_EQ(work.completions.load(), 1u);
}

TEST(CooperateDeathTest, OwnedQueuedDestructionTerminatesInEveryBuild)
{
    EXPECT_DEATH({
        coop::Cooperator target;
        auto* submission = new coop::CooperateSubmission([](coop::Context*, void*) {}, nullptr);
        target.Cooperate(*submission);
        delete submission;
        std::_Exit(0);
    }, "destroyed before retirement");
}

TEST(CooperateDeathTest, OwnedRunningDestructionTerminatesInEveryBuild)
{
    EXPECT_DEATH({
        coop::Cooperator target;
        std::binary_semaphore entered(0);
        auto* submission = new coop::CooperateSubmission([](coop::Context* ctx, void* state)
        {
            static_cast<std::binary_semaphore*>(state)->release();
            ctx->GetKilledSignal()->Wait(ctx);
        }, &entered);
        target.Cooperate(*submission);
        coop::Thread targetThread(&target);
        entered.acquire();
        delete submission;
        std::_Exit(0);
    }, "destroyed before retirement");
}

TEST(CooperateDeathTest, OwnedConcurrentWaitersTerminateInEveryBuild)
{
    EXPECT_DEATH({
        coop::Cooperator target;
        coop::CooperateSubmission submission([](coop::Context*, void*) {}, nullptr);
        target.Cooperate(submission);
        test::RunInCooperator([&](coop::Context* ctx)
        {
            ctx->GetCooperator()->Spawn([&](coop::Context* first)
            { submission.Wait(first); });
            // Spawn enters the child synchronously; it can return control only after
            // publishing its waiter and suspending on the still-unlaunched target.
            EXPECT_TRUE(coop::CooperateSubmissionTestAccess::Waiting(submission));
            EXPECT_FALSE(submission.IsRetired());
            submission.Wait(ctx);
        });
    }, "permits one cooperative waiter");
}

TEST(CooperateSubmissionDeathTest, ThrowingBodyRetiresWithFailure)
{
    EXPECT_EXIT(
    {
        alarm(5);
        bool retired = false;
        test::RunInCooperator([&](coop::Context* ctx)
        {
            struct Work
            {
                bool bodyRan = false;
                bool childCleaned = false;
                bool callbackRan = false;
            } work;
            coop::CooperateSubmission submission(
                [](coop::Context* body, void* opaque)
                {
                    auto* work = static_cast<Work*>(opaque);
                    work->bodyRan = true;
                    EXPECT_TRUE(body->GetCooperator()->Spawn([work](coop::Context* child)
                    {
                        child->GetKilledSignal()->Wait(child);
                        work->childCleaned = true;
                    }));
                    throw std::runtime_error("submission failed");
                }, &work,
                [](void* opaque, coop::CooperateSubmission::Status status)
                {
                    auto* work = static_cast<Work*>(opaque);
                    EXPECT_TRUE(work->childCleaned);
                    EXPECT_EQ(status, coop::CooperateSubmission::Status::Failed);
                    work->callbackRan = true;
                });
            if (!ctx->GetCooperator()->Cooperate(submission)) _exit(2);
            auto result = submission.Wait(ctx);
            retired = submission.IsRetired()
                && result == coop::CooperateSubmission::Status::Failed
                && work.bodyRan && work.childCleaned && work.callbackRan;
        });
        _exit(retired ? 0 : 1);
    }, testing::ExitedWithCode(0), "");
}


namespace
{

void CheckSubmittedChildLifetime(bool synchronous, bool throwing)
{
    alarm(5);
    struct State
    {
        std::atomic<bool> childCleaned{false};
        std::atomic<bool> grandchildCleaned{false};
        std::atomic<bool> destroyed{false};
        std::atomic<bool> destructionJoinedChildren{false};
        std::binary_semaphore destructionComplete{0};
    } state;
    struct Lifetime
    {
        State& state;
        ~Lifetime()
        {
            state.destructionJoinedChildren.store(
                state.childCleaned.load() && state.grandchildCleaned.load());
            state.destroyed.store(true);
            state.destructionComplete.release();
        }
    };
    coop::Cooperator target;
    {
        coop::Thread thread(&target);
        auto body = [&, lifetime = std::make_unique<Lifetime>(state)](coop::Context* ctx)
        {
            EXPECT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* child)
            {
                EXPECT_TRUE(child->GetCooperator()->Spawn([&](coop::Context* grandchild)
                {
                    grandchild->GetKilledSignal()->Wait(grandchild);
                    grandchild->Yield(true);
                    EXPECT_FALSE(state.destroyed.load());
                    state.grandchildCleaned.store(true);
                }));
                child->GetKilledSignal()->Wait(child);
                EXPECT_FALSE(state.destroyed.load());
                state.childCleaned.store(true);
            }));
            if (throwing) throw std::runtime_error("submitted body failed");
        };
        if (synchronous)
        {
            EXPECT_EQ(target.SubmitSync(std::move(body)), !throwing);
            EXPECT_TRUE(state.childCleaned.load());
            EXPECT_TRUE(state.grandchildCleaned.load());
            EXPECT_TRUE(state.destroyed.load());
        }
        else
        {
            EXPECT_TRUE(target.Submit(std::move(body)));
            state.destructionComplete.acquire();
        }
        EXPECT_TRUE(state.destructionJoinedChildren.load());
        EXPECT_TRUE(target.SubmitSync([](coop::Context*) {}));
        target.Shutdown();
    }
    _exit(::testing::Test::HasFailure() ? 1 : 0);
}

} // namespace

TEST(RuntimeExceptionDeathTest, SubmitSyncFailureJoinsChildrenBeforeCallableAndCaller)
{
    EXPECT_EXIT(CheckSubmittedChildLifetime(true, true), testing::ExitedWithCode(0), "");
}

TEST(RuntimeExceptionDeathTest, SubmitSyncSuccessJoinsChildrenBeforeCallableAndCaller)
{
    EXPECT_EXIT(CheckSubmittedChildLifetime(true, false), testing::ExitedWithCode(0), "");
}

TEST(RuntimeExceptionDeathTest, AsyncSubmitFailureJoinsChildrenBeforeCallableDestruction)
{
    EXPECT_EXIT(CheckSubmittedChildLifetime(false, true), testing::ExitedWithCode(0), "");
}

TEST(RuntimeExceptionDeathTest, AsyncSubmitSuccessJoinsChildrenBeforeCallableDestruction)
{
    EXPECT_EXIT(CheckSubmittedChildLifetime(false, false), testing::ExitedWithCode(0), "");
}

TEST(RuntimeExceptionDeathTest, SubmitSyncFailureReleasesCallableAndCaller)
{
    EXPECT_EXIT(([]
    {
        alarm(5);
        std::atomic<int> destroyed{0};
        struct Lifetime
        {
            std::atomic<int>& destroyed;
            ~Lifetime() { ++destroyed; }
        };
        coop::Cooperator target;
        {
            coop::Thread thread(&target);
            bool const completed = target.SubmitSync(
                [lifetime = std::make_unique<Lifetime>(destroyed)](coop::Context*)
                { throw std::runtime_error("synchronous submission failed"); });
            EXPECT_FALSE(completed);
            EXPECT_EQ(destroyed.load(), 1);
            EXPECT_TRUE(target.SubmitSync([](coop::Context*) {}));
            target.Shutdown();
        }
        _exit(::testing::Test::HasFailure() ? 1 : 0);
    }()), testing::ExitedWithCode(0), "");
}

TEST(RuntimeExceptionDeathTest, AsyncSubmissionFailureReleasesCallable)
{
    EXPECT_EXIT(([]
    {
        alarm(5);
        std::atomic<int> destroyed{0};
        struct Lifetime
        {
            std::atomic<int>& destroyed;
            ~Lifetime() { ++destroyed; }
        };
        coop::Cooperator target;
        {
            coop::Thread thread(&target);
            EXPECT_TRUE(target.Submit(
                [lifetime = std::make_unique<Lifetime>(destroyed)](coop::Context*)
                { throw std::runtime_error("asynchronous submission failed"); }));
            EXPECT_TRUE(target.SubmitSync([](coop::Context*) {}));
            EXPECT_EQ(destroyed.load(), 1);
            target.Shutdown();
        }
        _exit(::testing::Test::HasFailure() ? 1 : 0);
    }()), testing::ExitedWithCode(0), "");
}

TEST(RuntimeExceptionDeathTest, LegacyCooperateFailureReleasesCallable)
{
    EXPECT_EXIT(([]
    {
        alarm(5);
        std::atomic<int> destroyed{0};
        struct Lifetime
        {
            std::atomic<int>& destroyed;
            ~Lifetime() { ++destroyed; }
        };
        coop::Cooperator target;
        {
            coop::Thread thread(&target);
            test::RunInCooperator([&](coop::Context* ctx)
            {
                coop::CooperateHandle handle(ctx);
                EXPECT_TRUE(target.Cooperate(
                    [lifetime = std::make_unique<Lifetime>(destroyed)](coop::Context*)
                    { throw std::runtime_error("cooperative submission failed"); }, &handle));
                handle.m_completion.Wait(ctx);
                EXPECT_TRUE(handle.m_spawnOk);
                EXPECT_EQ(destroyed.load(), 1);
            });
            target.Shutdown();
        }
        _exit(::testing::Test::HasFailure() ? 1 : 0);
    }()), testing::ExitedWithCode(0), "");
}

namespace
{

struct FinalDrainState
{
    std::binary_semaphore destructorEntered{0};
    std::binary_semaphore finishDestructor{0};
    std::binary_semaphore callerReturned{0};
    std::atomic<bool> destroyed{false};
    std::atomic<bool> bodyRan{false};
};

struct FinalDrainCallable
{
    FinalDrainState* state;
    explicit FinalDrainCallable(FinalDrainState* s) : state(s) {}
    FinalDrainCallable(FinalDrainCallable&& other)
    : state(std::exchange(other.state, nullptr)) {}
    ~FinalDrainCallable()
    {
        if (!state) return;
        state->destructorEntered.release();
        state->finishDestructor.acquire();
        state->destroyed.store(true, std::memory_order_release);
    }
    void operator()(coop::Context*) { state->bodyRan.store(true); }
};

void CheckFinalDrainReply(bool cooperate)
{
    alarm(8);
    FinalDrainState state;
    coop::Cooperator target;
    bool result = true;
    bool callerSawDestruction = false;
    std::thread caller([&]
    {
        auto observe = [&]
        {
            callerSawDestruction = state.destroyed.load(std::memory_order_acquire);
            state.callerReturned.release();
        };
        if (cooperate)
        {
            test::RunInCooperator([&](coop::Context* ctx)
            {
                coop::CooperateHandle handle(ctx);
                EXPECT_TRUE(target.Cooperate(FinalDrainCallable(&state), &handle));
                result = handle.Wait(ctx);
                observe();
            });
        }
        else
        {
            result = target.SubmitSync(FinalDrainCallable(&state));
            observe();
        }
    });

    // Keep the unlaunched target alive while its accepted caller waits. Select its final-drain
    // path directly so shutdown cannot race ordinary execution of the queued body.
    auto const until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!coop::CooperateSubmissionTestAccess::HasSubmissions(target)
           && std::chrono::steady_clock::now() < until)
        std::this_thread::yield();
    if (!coop::CooperateSubmissionTestAccess::HasSubmissions(target)) _exit(2);
    target.Shutdown();
    std::thread drainer([&] { coop::CooperateSubmissionTestAccess::DrainRemaining(target); });
    if (!state.destructorEntered.try_acquire_for(std::chrono::seconds(2))) _exit(3);

    // A held destructor makes early completion observable without freeing borrowed test state.
    // Release it on either result so the regression fails without leaving blocked threads behind.
    bool const returnedEarly = state.callerReturned.try_acquire_for(std::chrono::seconds(1));
    state.finishDestructor.release();
    drainer.join();
    caller.join();
    EXPECT_FALSE(returnedEarly);
    EXPECT_FALSE(result);
    EXPECT_FALSE(state.bodyRan.load());
    EXPECT_TRUE(callerSawDestruction);
}

} // namespace

TEST(CooperateDeathTest, FinalDrainDestroysCallableBeforeSubmitSyncReply)
{
    EXPECT_EXIT({
        CheckFinalDrainReply(false);
        _exit(::testing::Test::HasFailure() ? 1 : 0);
    }, testing::ExitedWithCode(0), "");
}

TEST(CooperateDeathTest, FinalDrainDestroysCallableBeforeLegacyCooperateReply)
{
    EXPECT_EXIT({
        CheckFinalDrainReply(true);
        _exit(::testing::Test::HasFailure() ? 1 : 0);
    }, testing::ExitedWithCode(0), "");
}

namespace
{
// A one-entry pool. The producer keeps the owner alive past the target's last release.
// Recording the request also checks the alignment of the complete type-erased node.
//
struct SubmissionPool
{
    alignas(256) unsigned char slot[1024];
    size_t bytes = 0;
    size_t alignment = 0;
    pid_t producer = 0;
    pid_t consumer = 0;
    bool refuse = false;
    bool matched = true;
    unsigned requests = 0;
    unsigned returns = 0;

    coop::StorageAllocator allocator{
        this,
        [](void* state, size_t bytes, size_t alignment) noexcept -> void*
        {
            auto& pool = *static_cast<SubmissionPool*>(state);
            ++pool.requests;
            if (pool.refuse || bytes > sizeof(pool.slot) || alignment > alignof(SubmissionPool))
                return nullptr;
            pool.producer = syscall(SYS_gettid);
            pool.bytes = bytes;
            pool.alignment = alignment;
            return pool.slot;
        },
        [](void* state, void* ptr, size_t bytes, size_t alignment) noexcept
        {
            auto& pool = *static_cast<SubmissionPool*>(state);
            pool.consumer = syscall(SYS_gettid);
            pool.matched &= ptr == pool.slot && bytes == pool.bytes && alignment == pool.alignment;
            ++pool.returns;
        }};
};

struct alignas(256) AlignedBody
{
    unsigned* runs;
    void operator()(coop::Context*) { ++*runs; }
};
} // namespace

TEST(CooperateTest, AllocatorBackedCallsAvoidHeapOnBothThreads)
{
    SubmissionPool async, sync, withHandle, withoutHandle;
    unsigned runs = 0;
    unsigned externalAllocs, ownerAllocs = 0, callerAllocs = 0;
    coop::Cooperator target;
    {
        coop::Thread thread(&target);
        // Prime the target stack cache before measuring the complete enqueue-to-reply path.
        EXPECT_TRUE(target.SubmitSync([](coop::Context*) { test::BeginThreadAllocationProbe(1); }));
        auto const& config = coop::s_defaultConfiguration;
        bool queued, completed;
        {
            SubmissionAllocationProbe probe(0);
            queued = target.Submit(AlignedBody{&runs}, config, &async.allocator);
            completed = target.SubmitSync(AlignedBody{&runs}, config, &sync.allocator);
            externalAllocs = probe.Count();
        }
        EXPECT_TRUE(queued);
        EXPECT_TRUE(completed);
        EXPECT_EQ(sync.returns, 1u);
        test::RunInCooperator([&](coop::Context* ctx)
        {
            coop::CooperateHandle handle(ctx);
            SubmissionAllocationProbe probe(0);
            bool const sent = target.Cooperate(AlignedBody{&runs}, nullptr, config,
                                               &withoutHandle.allocator);
            bool const spawned = target.Cooperate(AlignedBody{&runs}, &handle, config,
                                                  &withHandle.allocator) && handle.Wait(ctx);
            callerAllocs = probe.Count();
            EXPECT_TRUE(sent);
            EXPECT_TRUE(spawned);
        });
        EXPECT_TRUE(target.SubmitSync([&](coop::Context*)
        {
            ownerAllocs = test::EndThreadAllocationProbe(1);
        }));
        target.Shutdown();
    }
    EXPECT_EQ(externalAllocs, 0u);
    EXPECT_EQ(ownerAllocs, 0u);
    EXPECT_EQ(callerAllocs, 0u);
    EXPECT_EQ(runs, 4u);
    for (auto* pool : {&async, &sync, &withHandle, &withoutHandle})
    {
        EXPECT_EQ(pool->requests, 1u);
        EXPECT_EQ(pool->returns, 1u);
        EXPECT_EQ(pool->alignment, alignof(AlignedBody));
        EXPECT_EQ(pool->bytes, sizeof(coop::TypedSubmission<AlignedBody>));
        EXPECT_TRUE(pool->matched);
        EXPECT_NE(pool->producer, pool->consumer);
    }
}

namespace
{
// Spawn enters the independent child immediately. By the synchronous reply the child
// is parked in a kill-aware wait and the external caller can safely use its handle.
//
void KillBlockedChild(bool refuseStack)
{
    coop::Context::Handle handle;
    coop::Cooperator target;
    coop::Thread thread(&target);
    if (!target.SubmitSync([&](coop::Context*)
    {
        auto config = coop::s_defaultConfiguration;
        config.detached = true;
        if (!target.Spawn(config, [](coop::Context* child)
        {
            coop::Coordinator held;
            held.TryAcquire(child);
            coop::CoordinateWithKill(child, &held);
        }, &handle))
            std::_Exit(1);
        if (refuseStack)
            coop::CooperateSubmissionTestAccess::FailNextStackAllocation(target);
    }))
        std::_Exit(1);

#if !COOP_HAVE_TSAN
    if (!refuseStack)
        refuseNothrowNew.store(syscall(SYS_gettid));
#endif
    handle.Kill();
    std::_Exit(0);
}
} // namespace

TEST(CooperateDeathTest, ExternalKillRefusedStack)
{
    EXPECT_EXIT(KillBlockedChild(true), testing::KilledBySignal(SIGABRT),
                "Handle::Kill lost cross-thread kill");
}

#if !COOP_HAVE_TSAN
TEST(CooperateDeathTest, ExternalKillRefusedNode)
{
    EXPECT_EXIT(KillBlockedChild(false), testing::KilledBySignal(SIGABRT),
                "Handle::Kill lost cross-thread kill");
}

TEST(CooperateTest, DefaultNodeAllocationFailureReturnsFalse)
{
    coop::Cooperator target;
    coop::Thread thread(&target);
    auto body = [](coop::Context*) { FAIL(); };
    refuseNothrowNew.store(syscall(SYS_gettid));
    bool const queued = target.Submit(body);
    bool const ran = target.SubmitSync(body);
    refuseNothrowNew.store(0);
    target.Shutdown();
    EXPECT_FALSE(queued);
    EXPECT_FALSE(ran);
}
#endif

TEST(CooperateTest, AllocatorRefusalDoesNotPublishOrMoveCapture)
{
    coop::Cooperator target;
    coop::Thread thread(&target);
    SubmissionPool pool;
    pool.refuse = true;
    struct Body
    {
        std::unique_ptr<int> hold = std::make_unique<int>(5);
        void operator()(coop::Context*) { FAIL(); }
    } body;
    auto const& config = coop::s_defaultConfiguration;
    EXPECT_FALSE(target.Submit(std::move(body), config, &pool.allocator));
    EXPECT_FALSE(target.SubmitSync(std::move(body), config, &pool.allocator));
    test::RunInCooperator([&](coop::Context* ctx)
    {
        coop::CooperateHandle handle(ctx);
        EXPECT_FALSE(target.Cooperate(std::move(body), &handle, config, &pool.allocator));
        EXPECT_FALSE(handle.m_completion.IsReady());
    });
    target.Shutdown();
    EXPECT_NE(body.hold, nullptr);
    EXPECT_EQ(pool.requests, 3u);
    EXPECT_EQ(pool.returns, 0u);
}

TEST(CooperateTest, AdmissionClosedAfterAllocationReturnsStorageToProducer)
{
    SubmissionPool pool;
    coop::Cooperator target;
    struct CloseOnMove
    {
        coop::Cooperator& target;
        explicit CloseOnMove(coop::Cooperator& co) : target(co) {}
        CloseOnMove(CloseOnMove&& other) : target(other.target) { target.Shutdown(); }
        void operator()(coop::Context*) { FAIL(); }
    };
    EXPECT_FALSE(target.Submit(CloseOnMove(target), coop::s_defaultConfiguration, &pool.allocator));
    EXPECT_EQ(pool.requests, 1u);
    EXPECT_EQ(pool.returns, 1u);
    EXPECT_TRUE(pool.matched);
    EXPECT_EQ(pool.consumer, pool.producer);
}

TEST(CooperateTest, AllocatorReturnsStorageOnCaptureExceptionAndShutdown)
{
    SubmissionPool pool;
    struct ThrowOnMove
    {
        ThrowOnMove() = default;
        ThrowOnMove(ThrowOnMove&&) { throw 1; }
        void operator()(coop::Context*) { FAIL(); }
    };
    unsigned runs = 0;
    {
        coop::Cooperator target;
        auto const& config = coop::s_defaultConfiguration;
        EXPECT_THROW(target.Submit(ThrowOnMove{}, config, &pool.allocator), int);
        EXPECT_EQ(pool.returns, 1u);
        EXPECT_TRUE(target.Submit(AlignedBody{&runs}, config, &pool.allocator));
        target.Shutdown();
    }
    EXPECT_EQ(runs, 0u);
    EXPECT_TRUE(pool.matched);
    EXPECT_EQ(pool.requests, 2u);
    EXPECT_EQ(pool.returns, 2u);
}

namespace
{
using Slot = coop::CooperateSubmission;

struct RecycledWork
{
    std::optional<Slot> slot;
    std::binary_semaphore returned{0};
    unsigned bodies = 0;
    unsigned completions = 0;
    unsigned retirements = 0;
    bool ordered = true;
    Slot::Status result = Slot::Status::Idle;

    Slot& Prepare()
    {
        return slot.emplace([](coop::Context*, void* state)
        {
            ++static_cast<RecycledWork*>(state)->bodies;
        }, this, [](void* state, Slot::Status status)
        {
            auto& work = *static_cast<RecycledWork*>(state);
            work.ordered &= !coop::CooperateSubmissionTestAccess::LatchReady(*work.slot);
            work.result = status;
            ++work.completions;
        });
    }

    static void Retire(void* state, Slot::Status status) noexcept
    {
        auto& work = *static_cast<RecycledWork*>(state);
        work.ordered &= coop::CooperateSubmissionTestAccess::LatchReady(*work.slot) &&
                        work.result == status && work.completions == work.retirements + 1;
        work.slot.reset();
        ++work.retirements;
        work.returned.release();
    }
};
} // namespace

#ifndef NDEBUG
TEST(CooperateDeathTest, DetachedSlotRequiresExclusiveTransfer)
{
    Slot slot([](coop::Context*, void*) {}, nullptr);
    coop::Cooperator target;
    auto retire = [](void*, Slot::Status) noexcept {};
    ASSERT_TRUE(slot.SubmitDetached(target, retire));
    EXPECT_DEATH(slot.SubmitDetached(target, retire), "cannot resubmit a detached slot");
    EXPECT_DEATH(slot.Cancel(), "cannot cancel a detached slot");
    EXPECT_DEATH(slot.IsRetired(), "cannot poll a detached slot");
}
#endif

TEST(CooperateTest, DetachedRetirementRecyclesImmediatelyWithoutHeap)
{
    RecycledWork work;
    coop::Cooperator target;
    constexpr unsigned rounds = 256;
    unsigned ownerAllocs = 0;
    {
        coop::Thread thread(&target);
        EXPECT_TRUE(target.SubmitSync([](coop::Context*) { test::BeginThreadAllocationProbe(1); }));
        unsigned submitAllocs;
        {
            SubmissionAllocationProbe probe(0);
            for (unsigned i = 0; i < rounds; ++i)
            {
                EXPECT_TRUE(work.Prepare().SubmitDetached(target, RecycledWork::Retire));
                work.returned.acquire();
            }
            submitAllocs = probe.Count();
        }
        EXPECT_TRUE(target.SubmitSync([&](coop::Context*)
        {
            ownerAllocs = test::EndThreadAllocationProbe(1);
        }));
        target.Shutdown();
        EXPECT_EQ(submitAllocs, 0u);
    }
    EXPECT_EQ(ownerAllocs, 0u);
    EXPECT_TRUE(work.ordered);
    EXPECT_EQ(work.result, Slot::Status::Completed);
    EXPECT_EQ(work.bodies, rounds);
    EXPECT_EQ(work.retirements, rounds);
}

TEST(CooperateTest, DetachedRetirementCanDeleteContainingRecord)
{
    // ASan can catch any further slot or state access, including on the submitter.
    struct Record
    {
        std::atomic<unsigned>* retired;
        Slot slot{[](coop::Context*, void*) {}, this};

        static void Retire(void* state, Slot::Status) noexcept
        {
            auto* record = static_cast<Record*>(state);
            ++*record->retired;
            delete record;
        }
    };
    std::atomic<unsigned> retired{0};
    {
        coop::Cooperator target;
        {
            coop::Thread thread(&target);
            for (int i = 0; i < 256; ++i)
                EXPECT_TRUE((new Record{&retired})->slot.SubmitDetached(target, Record::Retire));
            target.Shutdown();
        }
        EXPECT_FALSE((new Record{&retired})->slot.SubmitDetached(target, Record::Retire));
    }
    EXPECT_EQ(retired.load(), 257u);
}

TEST(CooperateTest, DetachedRetirementOnQueuedAndImmediateRefusal)
{
    RecycledWork queued, refused;
    {
        coop::Cooperator target;
        EXPECT_TRUE(queued.Prepare().SubmitDetached(target, RecycledWork::Retire));
        target.Shutdown();
        EXPECT_FALSE(refused.Prepare().SubmitDetached(target, RecycledWork::Retire));
        EXPECT_EQ(refused.retirements, 1u);
    }
    for (auto* work : {&queued, &refused})
    {
        EXPECT_TRUE(work->ordered);
        EXPECT_EQ(work->result, Slot::Status::Refused);
        EXPECT_EQ(work->bodies, 0u);
        EXPECT_EQ(work->retirements, 1u);
    }
}
