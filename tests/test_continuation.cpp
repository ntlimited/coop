#include <memory>
#include <utility>

#include <gtest/gtest.h>

#include "coop/continuation.h"
#include "coop/coordinator.h"
#include "coop/cooperator.h"
#include "coop/self.h"
#include "test_helpers.h"

using namespace coop;

static_assert(noexcept(std::declval<Continuation&>().Run()),
              "continuations must enforce the nonthrowing invocation contract");

// A continuation registered on a held coordinator fires (as a function call) when the
// coordinator is released, and Await() returns its result.
//
TEST(ContinuationTest, FiresOnReleaseAndAwaitReturns)
{
    test::RunInCooperator([](Context* a)
    {
        Coordinator coord;
        coord.Acquire(a);                       // models an operation in flight

        bool ran = false;
        auto c = coord.Continue([&](Coordinator*)
        {
            ran = true;
            return 42;
        });

        // Release from a sibling on the same cooperator, modelling completion.
        //
        a->GetCooperator()->Spawn([&](Context* b)
        {
            coord.Release(b);
        });

        int r = c.Await();
        EXPECT_TRUE(ran);
        EXPECT_EQ(r, 42);
    });
}

// Cancel() detaches the continuation so a later release does not fire it, and is idempotent.
//
TEST(ContinuationTest, CancelPreventsFire)
{
    test::RunInCooperator([](Context* a)
    {
        Coordinator coord;
        coord.Acquire(a);

        bool ran = false;
        {
            auto c = coord.Continue([&](Coordinator*)
            {
                ran = true;
                return 0;
            });
            EXPECT_TRUE(c.Cancel());
            EXPECT_FALSE(c.Cancel());           // idempotent
        }                                       // destructor: no-op cancel

        coord.Release(a);                       // wait list empty -> nothing fires
        EXPECT_FALSE(ran);
    });
}

// A void-returning continuation runs its side effect; Await() returns void.
//
TEST(ContinuationTest, VoidContinuation)
{
    test::RunInCooperator([](Context* a)
    {
        Coordinator coord;
        coord.Acquire(a);

        int sideEffect = 0;
        auto c = coord.Continue([&](Coordinator*)
        {
            sideEffect = 7;
        });

        a->GetCooperator()->Spawn([&](Context* b)
        {
            coord.Release(b);
        });

        c.Await();
        EXPECT_EQ(sideEffect, 7);
    });
}

// Firing is deferred to the cooperator loop's drain, so a continuation dropped while still
// pending (Release enqueued it, but the frame exits before the loop drains it) is cancelled, not
// fired. The wait-list node is node-based, so the dtor safely unlinks it from the pending queue.
//
TEST(ContinuationTest, DropWhilePendingCancels)
{
    test::RunInCooperator([](Context* a)
    {
        Coordinator coord;
        coord.Acquire(a);

        bool ran = false;
        {
            auto c = coord.Continue([&](Coordinator*) { ran = true; return 0; });
            coord.Release(a, /*schedule=*/false);   // enqueues; does not fire synchronously
        }                                           // dropped while pending -> cancelled

        a->Yield(true);                             // let the loop drain -- nothing should fire
        EXPECT_FALSE(ran);
    });
}

// A coordinator may carry both a continuation and a blocked context. Each Release services the
// head in FIFO order; a fired continuation leaves the coordinator unheld (no ownership handoff),
// so the context behind it is serviced on a subsequent acquire/release.
//
TEST(ContinuationTest, MixedContextAndContinuationWaiters)
{
    test::RunInCooperator([](Context* a)
    {
        Coordinator coord;
        coord.Acquire(a);                                   // a holds it

        bool contRan = false;
        auto c = coord.Continue([&](Coordinator*) { contRan = true; return 0; });

        bool ctxWoke = false;
        a->GetCooperator()->Spawn([&](Context* b)
        {
            coord.Acquire(b);                               // blocks behind the continuation
            ctxWoke = true;
        });
        a->Yield(true);                                     // let b run and block on coord

        coord.Release(a, /*schedule=*/false);               // fires continuation (head)
        a->Yield(true);                                     // drain -> continuation runs
        EXPECT_TRUE(contRan);
        EXPECT_FALSE(ctxWoke);                              // b still blocked: no handoff

        coord.Acquire(a);                                   // coord was left unheld
        coord.Release(a, /*schedule=*/true);                // now wake b
        EXPECT_TRUE(ctxWoke);
    });
}

// A detached continuation owns itself: it fires once from the loop drain and frees itself (no
// awaiter, no parked context). The captured shared_ptr's use-count returning to 1 proves the
// continuation object (which held a copy of fn) was deleted.
//
TEST(ContinuationTest, DetachedFiresAndFrees)
{
    test::RunInCooperator([](Context* a)
    {
        Coordinator coord;
        coord.Acquire(a);

        auto token = std::make_shared<int>(0);
        coord.ContinueDetached([token](Coordinator*) { *token = 42; });
        EXPECT_EQ(token.use_count(), 2);    // the detached continuation holds a copy of fn

        coord.Release(a, /*schedule=*/false);
        a->Yield(true);                     // drain -> fire -> delete this

        EXPECT_EQ(*token, 42);
        EXPECT_EQ(token.use_count(), 1);    // continuation freed itself
    });
}

// A detached pipeline: stage 1 registers and releases stage 2; the loop's iterative drain runs
// both with no parked context anywhere.
//
TEST(ContinuationTest, DetachedChain)
{
    test::RunInCooperator([](Context* a)
    {
        Coordinator c1, c2;
        c1.Acquire(a);
        c2.Acquire(a);

        int stage = 0;
        c1.ContinueDetached([&](Coordinator*)
        {
            stage = 1;
            c2.ContinueDetached([&](Coordinator*) { stage = 2; });
            c2.Release(nullptr, /*schedule=*/false);   // enqueue stage 2; the drain loop fires it
        });

        c1.Release(a, /*schedule=*/false);
        a->Yield(true);
        EXPECT_EQ(stage, 2);
    });
}

#ifndef NDEBUG
// Destroying a coordinator with a waiter still queued — here a detached continuation that is
// never fired or cancelled — trips the debug assert. ShutdownTest.ShutdownWithBlockedContexts
// covers retaining gates until their ordinary waits complete during shutdown.
//
TEST(ContinuationDeathTest, LeakedWaiterTripsAssert)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    EXPECT_DEATH(
        {
            coop::Cooperator co;
            coop::Thread t(&co);
            co.SubmitSync([](coop::Context*)
            {
                Coordinator coord;
                coord.ContinueDetached([](Coordinator*) {});
            });                              // coord destructs while live -> assert fires
        },
        "waiters still queued");
}

TEST(ContinuationDeathTest, LeakedWaiterDuringShutdownTripsAssert)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    EXPECT_DEATH(
        test::RunInCooperator([](Context* ctx)
        {
            Coordinator coord;
            coord.ContinueDetached([](Coordinator*) {});
            ctx->GetCooperator()->Shutdown();
        }),
        "waiters still queued");
}
#endif

#ifndef NDEBUG
// Thunk guard (red calibration): suspending inside a continuation's Run is forbidden and asserts.
// A continuation borrows the cooperator's green thread to run to completion, so a Yield/Block would
// stall the host, not the continuation. The guard catches it at the misuse site.
//
TEST(ContinuationDeathTest, SuspendInsideThunkAsserts)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    EXPECT_DEATH(
        test::RunInCooperator([](Context* a)
        {
            Coordinator coord;
            coord.Acquire(a);
            coord.ContinueDetached([a](Coordinator*) { a->Yield(true); });   // forbidden inside Run
            coord.Release(a, /*schedule=*/false);                            // enqueue
            a->Yield(true);                                                  // drain -> fire -> assert
        }),
        "must not suspend");
}
#endif

namespace
{
struct alignas(4096) AlignedDetachedFn
{
    bool* ran;
    void operator()(Coordinator*)
    {
        volatile uintptr_t address = reinterpret_cast<uintptr_t>(this);
        EXPECT_EQ(address % 4096, 0u);
        *ran = true;
    }
};
} // namespace

TEST(ContinuationTest, OverAlignedDetached)
{
    // Page-aligned by-value temporaries consume several pages in unoptimized builds.
    // Give the test driver room without changing the continuation's allocation contract.
    //
    test::RunInCooperator(
        [](Context* ctx)
        {
            for (int round = 0; round < 64; ++round)
            {
                Coordinator coord;
                coord.Acquire(ctx);
                bool ran = false;
                coord.ContinueDetached(AlignedDetachedFn{&ran});
                coord.Release(ctx);
                ctx->GetCooperator()->DrainContinuations();
                EXPECT_TRUE(ran);
            }
        }, {.stackSize = 65536});
}

namespace
{
template<size_t Alignment>
struct alignas(Alignment) SmallAlignedDetachedFn
{
    std::shared_ptr<int> token;
    void operator()(Coordinator*)
    {
        volatile uintptr_t address = reinterpret_cast<uintptr_t>(this);
        EXPECT_EQ(address % Alignment, 0u);
        ++*token;
    }
};

template<size_t Alignment>
void CheckSmallAlignedDetached(Context* ctx)
{
    using Impl = DetachedContinuationImpl<SmallAlignedDetachedFn<Alignment>>;
    static_assert(sizeof(Impl) <= 512);
    auto* co = ctx->GetCooperator();
    // Seed this size class. Aligned deletion must leave the pool's head unchanged;
    // a mistaken sized delete would insert the aligned allocation ahead of it.
    //
    void* pooled = co->AllocateContinuation(sizeof(Impl));
    ASSERT_NE(pooled, nullptr);
    co->FreeContinuation(pooled, sizeof(Impl));
    auto token = std::make_shared<int>(0);
    for (int round = 0; round < 64; ++round)
    {
        Coordinator coord;
        coord.Acquire(ctx);
        coord.ContinueDetached(SmallAlignedDetachedFn<Alignment>{token});
        EXPECT_EQ(token.use_count(), 2);
        coord.Release(ctx);
        co->DrainContinuations();
        EXPECT_EQ(token.use_count(), 1);
        EXPECT_EQ(*token, round + 1);
        void* reused = co->AllocateContinuation(sizeof(Impl));
        EXPECT_EQ(reused, pooled);
        co->FreeContinuation(reused, sizeof(Impl));
    }
}
} // namespace

TEST(ContinuationTest, SmallOverAlignedDetached)
{
    test::RunInCooperator([](Context* ctx)
    {
        CheckSmallAlignedDetached<32>(ctx);
        CheckSmallAlignedDetached<64>(ctx);
    });
}
