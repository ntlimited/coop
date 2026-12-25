#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <semaphore>
#include <span>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include <gtest/gtest.h>

#include "coop/chan/passage.h"
#include "coop/context.h"
#include "coop/cooperative_destructor.h"
#include "coop/cooperator.h"
#include "coop/countdown_latch.h"
#include "coop/dispatch.h"
#include "coop/io/descriptor.h"
#include "coop/perf/counters.h"
#include "coop/self.h"
#include "coop/signal.h"
#include "coop/thread.h"
#include "coop/thunk.h"
#include "test_helpers.h"

void CoopTestBeginAllocationProbe(size_t index, pid_t tid);
unsigned CoopTestReadAllocationProbe(size_t index);
void CoopTestEndAllocationProbe(size_t index);

namespace
{

struct ScopedAllocationProbe
{
    size_t m_index;

    explicit ScopedAllocationProbe(size_t index, pid_t tid = static_cast<pid_t>(syscall(SYS_gettid)))
    : m_index(index)
    {
        CoopTestBeginAllocationProbe(m_index, tid);
    }

    ~ScopedAllocationProbe()
    {
        CoopTestEndAllocationProbe(m_index);
    }

    unsigned Count() const
    {
        return CoopTestReadAllocationProbe(m_index);
    }
};

struct MoveOnlyPayload
{
    int m_value;

    explicit MoveOnlyPayload(int v) noexcept : m_value(v) {}
    MoveOnlyPayload(MoveOnlyPayload&& other) noexcept : m_value(other.m_value)
    {
        other.m_value = -1;
    }
    MoveOnlyPayload(MoveOnlyPayload const&) = delete;
    MoveOnlyPayload& operator=(MoveOnlyPayload const&) = delete;
    MoveOnlyPayload& operator=(MoveOnlyPayload&&) = delete;
};

} // end anonymous namespace

TEST(DispatchTest, SameCooperatorRunsInlineWithZeroAllocation)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        auto* co = ctx->GetCooperator();
        int counter = 0;

        ScopedAllocationProbe allocProbe(0);
        bool ok = coop::Dispatch(ctx, co, [&]() noexcept
        {
#ifndef NDEBUG
            EXPECT_TRUE(coop::detail::InThunk());
#endif
            EXPECT_EQ(coop::GetCooperator(), co);
            ++counter;
        });
        EXPECT_TRUE(ok);
        EXPECT_EQ(counter, 1);
#ifndef NDEBUG
        EXPECT_FALSE(coop::detail::InThunk());
#endif

        auto res = coop::Dispatch(co, [&]() noexcept
        {
            return MoveOnlyPayload(77);
        });
        ASSERT_TRUE(res);
        EXPECT_EQ(res->m_value, 77);
        EXPECT_EQ(allocProbe.Count(), 0u);
    });
}

TEST(DispatchTest, CrossCooperatorExecutesOnTargetWithZeroAllocationAndZeroContextSpawn)
{
    coop::Cooperator target;
    coop::Thread targetThread(&target);

    // Ensure target has bound its Tid and finished startup before arming allocation probes.
    //
    ASSERT_TRUE(target.SubmitSync([](coop::Context*) {}));
    pid_t const targetTid = static_cast<pid_t>(target.Tid());
    ASSERT_GT(targetTid, 0);

    test::RunInCooperator([&](coop::Context* ctx)
    {
        uint64_t const spawnsBefore =
            target.GetPerfCounters().Get(coop::perf::Counter::ContextSpawn);

        ScopedAllocationProbe callerProbe(0);
        ScopedAllocationProbe targetProbe(1, targetTid);

        coop::Cooperator* observedOwner = nullptr;
        bool ok = coop::Dispatch(ctx, &target, [&]() noexcept
        {
#ifndef NDEBUG
            EXPECT_TRUE(coop::detail::InThunk());
#endif
            observedOwner = coop::GetCooperator();
        });
        EXPECT_TRUE(ok);
        EXPECT_EQ(observedOwner, &target);

        auto res = coop::Dispatch(&target, [&]() noexcept
        {
            return MoveOnlyPayload(4242);
        });
        ASSERT_TRUE(res);
        EXPECT_EQ((*res).m_value, 4242);

        EXPECT_EQ(callerProbe.Count(), 0u);
        EXPECT_EQ(targetProbe.Count(), 0u);
        EXPECT_EQ(target.GetPerfCounters().Get(coop::perf::Counter::ContextSpawn), spawnsBefore);
    });

    target.Shutdown();
}

TEST(DispatchTest, PlainExternalThreadDispatchesWithZeroAllocationAndZeroContextSpawn)
{
    coop::Cooperator target;
    coop::Thread targetThread(&target);

    ASSERT_TRUE(target.SubmitSync([](coop::Context*) {}));
    pid_t const targetTid = static_cast<pid_t>(target.Tid());
    ASSERT_GT(targetTid, 0);

    uint64_t const spawnsBefore =
        target.GetPerfCounters().Get(coop::perf::Counter::ContextSpawn);

    ScopedAllocationProbe callerProbe(0);
    ScopedAllocationProbe targetProbe(1, targetTid);

    int observedTid = 0;
    bool ok = coop::Dispatch(&target, [&]() noexcept
    {
#ifndef NDEBUG
        EXPECT_TRUE(coop::detail::InThunk());
#endif
        observedTid = target.Tid();
    });
    EXPECT_TRUE(ok);
    EXPECT_EQ(observedTid, targetTid);

    auto res = coop::Dispatch(&target, [&]() noexcept
    {
        return MoveOnlyPayload(9001);
    });
    ASSERT_TRUE(res);
    EXPECT_EQ(res.Value().m_value, 9001);

    EXPECT_EQ(callerProbe.Count(), 0u);
    EXPECT_EQ(targetProbe.Count(), 0u);
    EXPECT_EQ(target.GetPerfCounters().Get(coop::perf::Counter::ContextSpawn), spawnsBefore);

    target.Shutdown();
}

TEST(DispatchTest, ShutdownTargetRefusesDispatch)
{
    coop::Cooperator target;
    {
        coop::Thread targetThread(&target);
        target.Shutdown();
    }

    bool invoked = false;
    EXPECT_FALSE(coop::Dispatch(&target, [&]() noexcept { invoked = true; }));
    EXPECT_FALSE(invoked);

    auto extVal = coop::Dispatch(&target, [&]() noexcept { return MoveOnlyPayload(1); });
    EXPECT_FALSE(extVal);

    test::RunInCooperator([&](coop::Context* ctx)
    {
        EXPECT_FALSE(coop::Dispatch(ctx, &target, [&]() noexcept { invoked = true; }));
        auto coopVal = coop::Dispatch(ctx, &target, [&]() noexcept { return MoveOnlyPayload(2); });
        EXPECT_FALSE(coopVal);
        EXPECT_FALSE(invoked);
    });
}

TEST(DispatchTest, ConcurrentTargetShutdownRaceNeverHangs)
{
    for (int round = 0; round < 24; ++round)
    {
        coop::Cooperator target;
        coop::Thread targetThread(&target);

        std::atomic<bool> started{false};
        std::atomic<uint32_t> executed{0};

        std::thread externalCaller([&]
        {
            started.store(true, std::memory_order_release);
            for (int i = 0; i < 512; ++i)
            {
                bool ok = coop::Dispatch(&target, [&]() noexcept
                {
                    executed.fetch_add(1, std::memory_order_relaxed);
                });
                if (!ok)
                {
                    break;
                }
            }
        });

        while (!started.load(std::memory_order_acquire))
        {
            std::this_thread::yield();
        }
        target.Shutdown();
        externalCaller.join();
    }
}

TEST(DispatchTest, DispatchKillCancelsPreKilledAndExpiredDeadlineWithoutInvokingThunk)
{
    coop::Cooperator target;
    coop::Thread targetThread(&target);

    test::RunInCooperator([&](coop::Context* ctx)
    {
        bool ran = false;

        // Child 1: pre-killed before DispatchKill.
        //
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            child->KillSelf(coop::KillCause::Kill);
            auto status = coop::DispatchKill(child, &target, [&]() noexcept { ran = true; });
            EXPECT_EQ(status, coop::DispatchStatus::Cancelled);

            auto res = coop::DispatchKill(child, &target, [&]() noexcept
            {
                ran = true;
                return MoveOnlyPayload(5);
            });
            EXPECT_FALSE(res);
            EXPECT_EQ(res.Status(), coop::DispatchStatus::Cancelled);
        }));
        EXPECT_FALSE(ran);

        // Child 2: expired deadline before DispatchKill.
        //
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            child->SetDeadline(1);
            auto status = coop::DispatchKill(child, &target, [&]() noexcept { ran = true; });
            EXPECT_EQ(status, coop::DispatchStatus::Cancelled);
            EXPECT_EQ(child->WhyKilled(), coop::KillCause::Deadline);
        }));
        EXPECT_FALSE(ran);
    });

    target.Shutdown();
}

TEST(DispatchTest, DispatchKillCancelsQueuedSlotAndDrainsBeforeUnwind)
{
    // Hold target busy in a non-yielding barrier so the DispatchKill notification sits queued in
    // target's submission list when the caller context is killed, then release target and verify
    // the cancelled thunk never runs and caller stack unwind is completely drained.
    //
    std::binary_semaphore targetEntered(0);
    std::binary_semaphore releaseTarget(0);
    coop::Cooperator target;
    coop::Thread targetThread(&target);

    ASSERT_TRUE(target.Submit([&](coop::Context*)
    {
        targetEntered.release();
        releaseTarget.acquire();
    }));
    targetEntered.acquire();

    test::RunInCooperator([&](coop::Context* ctx)
    {
        std::atomic<bool> thunkInvoked{false};
        std::atomic<bool> dispatchReturned{false};
        coop::Context::Handle callerHandle;

        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            std::array<uint64_t, 16> stackSentinel{};
            stackSentinel.fill(0xCAFEBABECAFEBABEULL);

            auto res = coop::DispatchKill(child, &target, [&]() noexcept
            {
                thunkInvoked.store(true, std::memory_order_release);
                return static_cast<int>(stackSentinel[0] & 0xFF);
            });
            EXPECT_FALSE(res);
            EXPECT_EQ(res.Status(), coop::DispatchStatus::Cancelled);
            dispatchReturned.store(true, std::memory_order_release);
        }, &callerHandle));

        // Child is now suspended waiting on target; kill child while target is still held.
        //
        callerHandle.Kill();
        ctx->Yield(true);
        EXPECT_FALSE(dispatchReturned.load(std::memory_order_acquire));

        // Release target so it drains the cancelled notification and signals the latch.
        //
        releaseTarget.release();
        while (!dispatchReturned.load(std::memory_order_acquire))
        {
            ctx->Yield(true);
        }
        EXPECT_FALSE(thunkInvoked.load(std::memory_order_acquire));
    });

    target.Shutdown();
}

TEST(DispatchTest, DispatchAllFansOutAcrossInlineAndBumpSlotCountsWithZeroAllocation)
{
    // Exercise both inline stack slots (4 partitions) and bump-heap slots (16 partitions > 8)
    // including the caller's own cooperator mixed into the partition span.
    //
    for (size_t partitionCount : {size_t{4}, size_t{16}})
    {
        SCOPED_TRACE(partitionCount);
        struct Peer
        {
            coop::Cooperator co;
            coop::Thread thread;
            Peer() : co(), thread(&co) {}
            ~Peer() { co.Shutdown(); }
        };

        std::vector<std::unique_ptr<Peer>> peers;
        peers.reserve(partitionCount - 1);
        for (size_t i = 0; i < partitionCount - 1; ++i)
        {
            peers.push_back(std::make_unique<Peer>());
            ASSERT_TRUE(peers.back()->co.SubmitSync([](coop::Context*) {}));
        }

        test::RunInCooperator([&](coop::Context* ctx)
        {
            std::vector<coop::Cooperator*> targets(partitionCount, nullptr);
            for (size_t i = 0; i < partitionCount; ++i)
            {
                if (i == partitionCount / 2)
                {
                    targets[i] = ctx->GetCooperator();
                }
                else
                {
                    size_t const peerIdx = i < (partitionCount / 2) ? i : (i - 1);
                    targets[i] = &peers[peerIdx]->co;
                }
            }

            std::vector<coop::Cooperator*> observedOwners(partitionCount, nullptr);
            std::vector<uint64_t> outputs(partitionCount, 0);

            ScopedAllocationProbe callerProbe(0);
            uint64_t const blocksBefore = ctx->m_statistics.blocks;

            bool allOk = coop::DispatchAll(
                ctx,
                std::span<coop::Cooperator* const>(targets),
                [&](size_t idx, coop::Cooperator* expectedTarget) noexcept
                {
#ifndef NDEBUG
                    EXPECT_TRUE(coop::detail::InThunk());
#endif
                    observedOwners[idx] = coop::GetCooperator();
                    EXPECT_EQ(observedOwners[idx], expectedTarget);
                    outputs[idx] = static_cast<uint64_t>((idx + 1) * 100);
                });

            uint64_t const blocksDelta = ctx->m_statistics.blocks - blocksBefore;
            EXPECT_TRUE(allOk);
            EXPECT_EQ(callerProbe.Count(), 0u);
            // Shared CountdownLatch means the caller suspends at most once across all P shards.
            //
            EXPECT_LE(blocksDelta, 1u);

            for (size_t i = 0; i < partitionCount; ++i)
            {
                EXPECT_EQ(observedOwners[i], targets[i]);
                EXPECT_EQ(outputs[i], static_cast<uint64_t>((i + 1) * 100));
            }
        });
    }
}

TEST(DispatchTest, DispatchAllFromExternalThreadAndPartialRefusal)
{
    coop::Cooperator c0;
    coop::Cooperator c1;
    coop::Cooperator c2;
    coop::Thread t0(&c0);
    coop::Thread t1(&c1);
    coop::Thread t2(&c2);

    ASSERT_TRUE(c0.SubmitSync([](coop::Context*) {}));
    ASSERT_TRUE(c1.SubmitSync([](coop::Context*) {}));
    ASSERT_TRUE(c2.SubmitSync([](coop::Context*) {}));

    std::array<coop::Cooperator*, 3> targets{&c0, &c1, &c2};
    std::array<int, 3> values{0, 0, 0};

    {
        ScopedAllocationProbe callerProbe(0);
        bool ok = coop::DispatchAll(targets, [&](size_t idx) noexcept
        {
            values[idx] = static_cast<int>((idx + 1) * 11);
        });
        EXPECT_TRUE(ok);
        EXPECT_EQ(callerProbe.Count(), 0u);
    }
    EXPECT_EQ(values[0], 11);
    EXPECT_EQ(values[1], 22);
    EXPECT_EQ(values[2], 33);

    // Shut down middle target: remaining live targets still execute and DispatchAll returns false.
    //
    c1.Shutdown();
    values = {0, 0, 0};
    bool partialOk = coop::DispatchAll(targets, [&](size_t idx) noexcept
    {
        values[idx] = 1;
    });
    EXPECT_FALSE(partialOk);
    EXPECT_EQ(values[0], 1);
    EXPECT_EQ(values[1], 0);
    EXPECT_EQ(values[2], 1);

    c0.Shutdown();
    c2.Shutdown();
}

TEST(DispatchTest, DispatchAllKillCancelsUnclaimedTargetsAndDrainsSafely)
{
    std::binary_semaphore busyEntered(0);
    std::binary_semaphore releaseBusy(0);
    coop::Cooperator busyTarget;
    coop::Cooperator fastTarget;
    coop::Thread busyThread(&busyTarget);
    coop::Thread fastThread(&fastTarget);

    ASSERT_TRUE(busyTarget.Submit([&](coop::Context*)
    {
        busyEntered.release();
        releaseBusy.acquire();
    }));
    busyEntered.acquire();

    test::RunInCooperator([&](coop::Context* ctx)
    {
        std::array<coop::Cooperator*, 2> targets{&busyTarget, &fastTarget};
        std::atomic<bool> busyRan{false};
        std::atomic<bool> returned{false};
        coop::Context::Handle childHandle;

        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            auto status = coop::DispatchAllKill(child, targets, [&](size_t idx) noexcept
            {
                if (idx == 0)
                {
                    busyRan.store(true, std::memory_order_release);
                }
            });
            EXPECT_EQ(status, coop::DispatchStatus::Cancelled);
            returned.store(true, std::memory_order_release);
        }, &childHandle));

        childHandle.Kill();
        ctx->Yield(true);
        EXPECT_FALSE(returned.load(std::memory_order_acquire));

        releaseBusy.release();
        while (!returned.load(std::memory_order_acquire))
        {
            ctx->Yield(true);
        }
        EXPECT_FALSE(busyRan.load(std::memory_order_acquire));
    });

    busyTarget.Shutdown();
    fastTarget.Shutdown();
}

#ifndef NDEBUG
TEST(DispatchDeathTest, YieldingInsideDispatchThunkAssertsInDebug)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    EXPECT_DEATH(
        {
            test::RunInCooperator([](coop::Context* ctx)
            {
                coop::Dispatch(ctx, ctx->GetCooperator(), [ctx]() noexcept
                {
                    ctx->Yield(true);
                });
            });
        },
        "forbidden inside a Thunk");
}
#endif

TEST(PassageStacklessWakeTest, CrossThreadSendWakesReceiverWithZeroAllocationAndZeroContextSpawn)
{
    coop::chan::Passage<int, 64>* passagePtr = nullptr;
    std::binary_semaphore passageReady(0);
    std::binary_semaphore recvFinished(0);
    coop::CountdownLatch teardownGate(1);
    int sum = 0;
    constexpr int kItems = 32;

    coop::Cooperator receiver;
    coop::Thread receiverThread(&receiver);

    ASSERT_TRUE(receiver.SubmitSync([](coop::Context*) {}));
    pid_t const receiverTid = static_cast<pid_t>(receiver.Tid());
    ASSERT_GT(receiverTid, 0);

    ASSERT_TRUE(receiver.Submit([&](coop::Context* ctx)
    {
        coop::chan::Passage<int, 64>::RecvTuning tuning;
        tuning.yieldThreshold = 0;
        tuning.timeoutInitialUs = 50000;
        tuning.timeoutMaxUs = 50000;

        coop::chan::Passage<int, 64> passage(ctx, &receiver, tuning);
        passagePtr = &passage;
        passageReady.release();

        for (int i = 0; i < kItems; ++i)
        {
            int v = 0;
            ASSERT_TRUE(passage.Recv(v));
            sum += v;
        }
        recvFinished.release();
        teardownGate.Wait(ctx);
    }));

    passageReady.acquire();
    uint64_t const spawnsBefore =
        receiver.GetPerfCounters().Get(coop::perf::Counter::ContextSpawn);

    {
        ScopedAllocationProbe senderProbe(0);
        ScopedAllocationProbe receiverProbe(1, receiverTid);

        for (int i = 1; i <= kItems; ++i)
        {
            ASSERT_TRUE(passagePtr->Send(i));
            // Pause briefly every few items so the receiver parks on m_recv and exercises the
            // real cross-thread wake notification path repeatedly.
            //
            if ((i & 3) == 0)
            {
                std::this_thread::sleep_for(std::chrono::microseconds(40));
            }
        }
        recvFinished.acquire();

        EXPECT_EQ(senderProbe.Count(), 0u);
        EXPECT_EQ(receiverProbe.Count(), 0u);
    }

    EXPECT_EQ(receiver.GetPerfCounters().Get(coop::perf::Counter::ContextSpawn), spawnsBefore);
    EXPECT_EQ(sum, kItems * (kItems + 1) / 2);
    teardownGate.Arrive();
    receiver.Shutdown();
}

TEST(PassageStacklessWakeTest, ReceiverDestroyingPassageImmediatelyOnFinalPopIsSafe)
{
    // Exercise the producer/consumer teardown race where the receiver pops the final item and
    // destroys the stack-resident Passage before Send() returns on the producer thread.
    //
    for (int round = 0; round < 64; ++round)
    {
        coop::chan::Passage<int, 8>* passagePtr = nullptr;
        std::binary_semaphore ready(0);
        std::binary_semaphore popped(0);

        coop::Cooperator receiver;
        coop::Thread receiverThread(&receiver);

        ASSERT_TRUE(receiver.Submit([&](coop::Context* ctx)
        {
            coop::chan::Passage<int, 8> passage(ctx, &receiver);
            passagePtr = &passage;
            ready.release();

            int v = 0;
            ASSERT_TRUE(passage.Recv(v));
            EXPECT_EQ(v, 99);
            popped.release();
        }));

        ready.acquire();
        EXPECT_TRUE(passagePtr->Send(99));
        popped.acquire();
        receiver.Shutdown();
    }
}

TEST(PassageStacklessWakeTest, PassageDestroyedWithPendingWakeReleasesCleanly)
{
    // Verify State::m_wakeSelf keeps State alive while m_wakeEntry sits queued in the target's
    // submission list after BasicPassage itself is destroyed, and also verify unlaunched
    // ~Cooperator -> DrainRemainingSubmissions retires queued inline notifications cleanly.
    //
    bool notifiedOnTeardown = false;
    struct TeardownNote : coop::SubmissionEntry
    {
        bool* flag;
        explicit TeardownNote(bool* f) : flag(f)
        {
            m_inline = true;
            m_invoke = [](coop::SubmissionEntry* e, coop::Context*)
            {
                *static_cast<TeardownNote*>(e)->flag = true;
            };
            m_destroy = [](coop::SubmissionEntry*) {};
        }
    } note(&notifiedOnTeardown);
    {
        coop::Cooperator unlaunched;
        ASSERT_TRUE(unlaunched.PostNotification(&note));
        EXPECT_FALSE(notifiedOnTeardown);
    }
    EXPECT_TRUE(notifiedOnTeardown);

    std::weak_ptr<int> canaryWeak;
    test::RunInCooperator([&](coop::Context* ctx)
    {
        auto canary = std::make_shared<int>(123);
        canaryWeak = canary;

        auto passage = std::make_unique<coop::chan::Passage<std::shared_ptr<int>, 16>>(
            ctx, ctx->GetCooperator());

        std::binary_semaphore sent(0);
        std::thread producer([&]
        {
            EXPECT_TRUE(passage->Send(canary));
            sent.release();
        });
        sent.acquire();
        producer.join();
        canary.reset();

        // Destroy passage immediately before DrainSubmissions runs on ctx's cooperator.
        //
        passage.reset();
    });
    EXPECT_TRUE(canaryWeak.expired());
}

TEST(PassageStacklessWakeTest, MultiProducerWakeReentrancyStress)
{
    std::atomic<int64_t> receivedSum{0};
    std::binary_semaphore done(0);

    constexpr int kProducers = 4;
    constexpr int kItemsPerProducer = 400;
    constexpr int kTotalItems = kProducers * kItemsPerProducer;

    coop::Cooperator receiver;
    coop::Thread receiverThread(&receiver);

    ASSERT_TRUE(receiver.Submit([&](coop::Context* ctx)
    {
        coop::chan::Passage<int, 128>::RecvTuning tuning;
        tuning.yieldThreshold = 1;
        tuning.timeoutInitialUs = 200;
        tuning.timeoutMaxUs = 2000;

        coop::chan::Passage<int, 128> passage(ctx, &receiver, tuning);

        std::vector<std::thread> producers;
        for (int p = 0; p < kProducers; ++p)
        {
            producers.emplace_back([&, p]
            {
                for (int i = 1; i <= kItemsPerProducer; ++i)
                {
                    while (!passage.Send(i))
                    {
                        std::this_thread::yield();
                    }
                    if ((i + p) % 23 == 0)
                    {
                        std::this_thread::sleep_for(std::chrono::microseconds(15));
                    }
                }
            });
        }

        int64_t sum = 0;
        for (int count = 0; count < kTotalItems; ++count)
        {
            int v = 0;
            ASSERT_TRUE(passage.Recv(v));
            sum += v;
        }

        for (auto& producer : producers)
        {
            producer.join();
        }
        receivedSum.store(sum, std::memory_order_release);
        done.release();
    }));

    done.acquire();
    int64_t const expectedPerProducer =
        static_cast<int64_t>(kItemsPerProducer) * (kItemsPerProducer + 1) / 2;
    EXPECT_EQ(receivedSum.load(std::memory_order_acquire), kProducers * expectedPerProducer);
    receiver.Shutdown();
}

namespace
{

struct PlainNonCooperativePayload
{
    std::string m_text{"plain"};
    ~PlainNonCooperativePayload() = default;
};

struct ExpectedDescriptorLayout : coop::EmbeddedListHookups<ExpectedDescriptorLayout>
{
    coop::io::Uring* m_ring;
    int32_t m_fd;
    int m_registeredIndex;
    int m_result;
    bool m_owned;
    uint8_t m_dontCacheState;
    coop::EmbeddedList<coop::io::Handle> m_handles;
};

static_assert(sizeof(coop::io::Descriptor) == sizeof(ExpectedDescriptorLayout),
              "CooperativeDestructor empty base mixin must add zero bytes to io::Descriptor");
static_assert(coop::HasCooperativeDestructor<coop::io::Descriptor>);
static_assert(coop::HasCooperativeDestructor<std::unique_ptr<coop::io::Descriptor>>);
static_assert(coop::HasCooperativeDestructor<std::shared_ptr<coop::io::Descriptor>>);
static_assert(coop::HasCooperativeDestructor<std::optional<coop::io::Descriptor>>);
static_assert(!coop::HasCooperativeDestructor<int>);
static_assert(!coop::HasCooperativeDestructor<std::string>);
static_assert(!coop::HasCooperativeDestructor<PlainNonCooperativePayload>);
static_assert(!coop::HasCooperativeDestructor<std::unique_ptr<PlainNonCooperativePayload>>);
static_assert(!coop::HasCooperativeDestructor<std::shared_ptr<PlainNonCooperativePayload>>);

} // end anonymous namespace

TEST(DispatchTest, NamedLvalueNoexceptCallablesCompileAndExecute)
{
    coop::Cooperator target;
    coop::Thread targetThread(&target);
    ASSERT_TRUE(target.SubmitSync([](coop::Context*) {}));

    // Named lvalue and const lvalue callables from an external OS thread.
    //
    int extSide = 0;
    auto extVoidFn = [&]() noexcept { extSide += 10; };
    EXPECT_TRUE(coop::Dispatch(&target, extVoidFn));
    EXPECT_EQ(extSide, 10);

    auto const extValFn = []() noexcept { return 42; };
    auto extRes = coop::Dispatch(&target, extValFn);
    ASSERT_TRUE(extRes);
    EXPECT_EQ(*extRes, 42);

    std::array<coop::Cooperator*, 1> singleTarget{&target};
    int extAllSide = 0;
    auto extIndexedFn = [&](size_t idx) noexcept { extAllSide += static_cast<int>(idx + 5); };
    EXPECT_TRUE(coop::DispatchAll(singleTarget, extIndexedFn));
    EXPECT_EQ(extAllSide, 5);

    // Named lvalue callables from a cooperative Context across Dispatch, DispatchKill,
    // DispatchAll, and DispatchAllKill.
    //
    test::RunInCooperator([&](coop::Context* ctx)
    {
        auto lvalueValFn = []() noexcept { return 777; };
        auto r1 = coop::Dispatch(ctx, &target, lvalueValFn);
        ASSERT_TRUE(r1);
        EXPECT_EQ(*r1, 777);

        auto r2 = coop::DispatchKill(ctx, &target, lvalueValFn);
        ASSERT_TRUE(r2);
        EXPECT_EQ(*r2, 777);

        std::array<coop::Cooperator*, 2> bothTargets{ctx->GetCooperator(), &target};
        std::array<int, 2> slots{0, 0};
        auto indexedLvalue = [&](size_t idx, coop::Cooperator*) noexcept
        {
            slots[idx] = static_cast<int>((idx + 1) * 9);
        };
        EXPECT_TRUE(coop::DispatchAll(ctx, bothTargets, indexedLvalue));
        EXPECT_EQ(slots[0], 9);
        EXPECT_EQ(slots[1], 18);

        auto allKillStatus = coop::DispatchAllKill(ctx, bothTargets, indexedLvalue);
        EXPECT_EQ(allKillStatus, coop::DispatchStatus::Completed);
    });

    target.Shutdown();
}

TEST(PassageStacklessWakeTest, UnreadCooperativeDescriptorRetiresOnContextInsteadOfBareStack)
{
    // When a remote sender enqueues a unique_ptr<io::Descriptor> onto a Passage and the receiver
    // onto a Passage and the receiver destroys the Passage and exits before yielding, State's
    // final shared_ptr reference (m_wakeSelf) drops inside State::InvokeWake during the target
    // cooperator's bare-stack submission drain (Scheduled() == nullptr). HasCooperativeDestructor
    // must hand the dying State off to a cleanup Context* so ~Descriptor() submits io::Close
    // cleanly without dereferencing a null Self() pointer.
    //
    for (int iter = 0; iter < 16; ++iter)
    {
        int pipeFds[2]{-1, -1};
        ASSERT_EQ(::pipe(pipeFds), 0);

        coop::Cooperator receiver;
        coop::Thread receiverThread(&receiver);

        std::binary_semaphore readyToSend(0);
        std::binary_semaphore sentAndReleased(0);
        std::unique_ptr<coop::io::Descriptor> writerDesc;
        std::shared_ptr<coop::chan::Passage<std::unique_ptr<coop::io::Descriptor>, 16>>
            passageHolder;

        ASSERT_TRUE(receiver.Submit([&](coop::Context* ctx)
        {
            writerDesc = std::make_unique<coop::io::Descriptor>(pipeFds[1], receiver.GetUring());
            passageHolder =
                std::make_shared<coop::chan::Passage<std::unique_ptr<coop::io::Descriptor>, 16>>(
                    ctx, &receiver);
            readyToSend.release();

            // Wait on the OS thread without yielding so DrainSubmissions does NOT run while ctx
            // is alive, then drop the receiver's Passage reference and exit ctx immediately.
            //
            sentAndReleased.acquire();
            passageHolder.reset();
        }));

        readyToSend.acquire();
        std::thread externalSender([&]
        {
            // Keep only a raw pointer so m_wakeSelf in the queued wake entry becomes the sole
            // remaining owner of State once the receiver fiber drops passageHolder.
            //
            auto* rawPassage = passageHolder.get();
            EXPECT_TRUE(rawPassage->Send(std::move(writerDesc)));
            sentAndReleased.release();
        });
        externalSender.join();

        // Trigger another wake turn and verify ~Descriptor() closed pipeFds[1] cleanly via EOF on
        // the read end pipeFds[0].
        //
        ASSERT_TRUE(receiver.SubmitSync([](coop::Context*) {}));

        char byte = 0;
        ssize_t const n = ::read(pipeFds[0], &byte, 1);
        EXPECT_EQ(n, 0) << "pipe write end must be closed by cooperative ~Descriptor()";
        ::close(pipeFds[0]);

        receiver.Shutdown();
    }
}
