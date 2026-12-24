#include <chrono>

#include <gtest/gtest.h>

#include "coop/coordinate_with.h"
#include "coop/coordinator.h"
#include "coop/io/uring.h"
#include "coop/self.h"
#include "coop/signal.h"
#include "test_helpers.h"

TEST(CoordinatorTest, StartsUnheld)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::Coordinator coord;
        EXPECT_FALSE(coord.IsHeld());
    });
}

TEST(CoordinatorTest, TryAcquireSucceeds)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::Coordinator coord;
        EXPECT_TRUE(coord.TryAcquire(ctx));
        EXPECT_TRUE(coord.IsHeld());
        coord.Release(ctx, false /* schedule */);
    });
}

TEST(CoordinatorTest, TryAcquireFails)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::Coordinator coord;
        coord.TryAcquire(ctx);

        // Spawn a child that tries to acquire the already-held coordinator
        //
        bool childFailed = false;
        ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            childFailed = !coord.TryAcquire(child);
        });

        EXPECT_TRUE(childFailed);
        coord.Release(ctx, false);
    });
}

TEST(CoordinatorTest, AcquireBlocks)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::Coordinator coord;
        coord.TryAcquire(ctx);

        int order = 0;

        // Spawn a child that will block on acquire until we release
        //
        ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            EXPECT_EQ(order, 0);
            order = 1;
            coord.Acquire(child);
            // Resumed after parent releases
            //
            EXPECT_EQ(order, 2);
            order = 3;
            coord.Release(child, false);
        });

        // Child ran and blocked on acquire, control returned here
        //
        EXPECT_EQ(order, 1);
        order = 2;
        coord.Release(ctx, true /* schedule: switch to unblocked child */);

        EXPECT_EQ(order, 3);
    });
}

TEST(CoordinatorTest, Flash)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::Coordinator coord;
        coord.TryAcquire(ctx);

        // Flash from another context — acquire + release
        //
        bool flashed = false;
        ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            coord.Flash(child);
            flashed = true;
        });

        // Child blocked on Flash (acquire), release from here
        //
        coord.Release(ctx, true);

        EXPECT_TRUE(flashed);
    });
}

// Uncontended timed coordination acquires the leftmost ready Coordinator immediately without
// arming or cancelling a ring timeout SQE.
//
TEST(CoordinatorTest, TimedReadyCoordinatorSkipsRingAndRespectsLeftmostWins)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        auto* ring = ctx->GetCooperator()->GetUring()->Ring();
        const unsigned sqTailBefore = ring->sq.sqe_tail;
        const size_t submitsBefore = ctx->m_statistics.ioSubmits;

        coop::Coordinator c1;
        coop::Coordinator c2;

        // Both c1 and c2 are ready: c1 must win without touching c2 or the SQ ring.
        //
        auto r1 = coop::CoordinateWith(ctx, &c1, &c2, std::chrono::milliseconds(1000));
        EXPECT_FALSE(r1.TimedOut());
        EXPECT_FALSE(r1.Error());
        EXPECT_EQ(r1.index, 0u);
        EXPECT_EQ(r1.coordinator, &c1);
        EXPECT_TRUE(c1.IsHeld());
        EXPECT_FALSE(c2.IsHeld());
        EXPECT_EQ(ring->sq.sqe_tail, sqTailBefore);
        EXPECT_EQ(ctx->m_statistics.ioSubmits, submitsBefore);

        // Now c1 is held and c2 is ready: c2 must win on both CoordinateWith and
        // CoordinateWithKill without touching the SQ ring.
        //
        auto r2 = coop::CoordinateWith(ctx, &c1, &c2, std::chrono::milliseconds(1000));
        EXPECT_FALSE(r2.TimedOut());
        EXPECT_FALSE(r2.Error());
        EXPECT_EQ(r2.index, 1u);
        EXPECT_EQ(r2.coordinator, &c2);
        EXPECT_TRUE(c2.IsHeld());
        EXPECT_EQ(ring->sq.sqe_tail, sqTailBefore);
        EXPECT_EQ(ctx->m_statistics.ioSubmits, submitsBefore);
        c2.Release(ctx, false);

        auto r3 = coop::CoordinateWithKill(ctx, &c1, &c2, std::chrono::milliseconds(1000));
        EXPECT_FALSE(r3.Killed());
        EXPECT_FALSE(r3.TimedOut());
        EXPECT_FALSE(r3.Error());
        EXPECT_EQ(r3.index, 1u);
        EXPECT_EQ(r3.coordinator, &c2);
        EXPECT_TRUE(c2.IsHeld());
        EXPECT_EQ(ring->sq.sqe_tail, sqTailBefore);
        EXPECT_EQ(ctx->m_statistics.ioSubmits, submitsBefore);
        c2.Release(ctx, false);

        // Active context deadline over multiple coordinators routes through
        // CoordinateWithKillDeadline -> CoordinateWithTimeoutImpl and must also return ready c2
        // without touching the SQ ring.
        //
        ctx->SetDeadlineIn(std::chrono::seconds(10));
        auto r4 = coop::CoordinateWithKill(ctx, &c1, &c2);
        EXPECT_FALSE(r4.Killed());
        EXPECT_FALSE(r4.TimedOut());
        EXPECT_FALSE(r4.Error());
        EXPECT_EQ(r4.index, 1u);
        EXPECT_EQ(r4.coordinator, &c2);
        EXPECT_FALSE(ctx->IsKilled());
        EXPECT_TRUE(c2.IsHeld());
        EXPECT_EQ(ring->sq.sqe_tail, sqTailBefore);
        EXPECT_EQ(ctx->m_statistics.ioSubmits, submitsBefore);

        c2.Release(ctx, false);
        c1.Release(ctx, false);
    });
}

// Uncontended timed coordination on an already-notified Signal resets its internal coordinator so
// subsequent waits remain non-blocking, and never consumes ring SQEs.
//
TEST(CoordinatorTest, TimedReadySignalResetsCoordinatorAndSkipsRing)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        auto* ring = ctx->GetCooperator()->GetUring()->Ring();
        const unsigned sqTailBefore = ring->sq.sqe_tail;
        const size_t submitsBefore = ctx->m_statistics.ioSubmits;

        coop::Signal pendingSig(ctx);
        coop::Signal readySig1(ctx);
        coop::Signal readySig2(ctx);
        coop::Coordinator trailingCoord;

        readySig1.Notify(ctx, false);
        readySig2.Notify(ctx, false);

        // Leftmost notified signal wins; trailing ready signal and coordinator stay untouched.
        //
        auto r1 = coop::CoordinateWith(
            ctx, &readySig1, &readySig2, &trailingCoord, std::chrono::milliseconds(1000));
        EXPECT_FALSE(r1.TimedOut());
        EXPECT_FALSE(r1.Error());
        EXPECT_EQ(r1.index, 0u);
        EXPECT_NE(r1.coordinator, nullptr);
        EXPECT_FALSE(trailingCoord.IsHeld());

        // Because readySig1's internal coordinator was reset, repeated timed waits on readySig1
        // succeed immediately instead of blocking until timeout.
        //
        auto r2 = coop::CoordinateWith(ctx, &readySig1, std::chrono::milliseconds(1000));
        EXPECT_FALSE(r2.TimedOut());
        EXPECT_EQ(r2.index, 0u);
        EXPECT_EQ(r2.coordinator, r1.coordinator);

        // CoordinateWithKill skips an unnotified signal and acquires the notified one at index 1.
        //
        auto r3 = coop::CoordinateWithKill(
            ctx, &pendingSig, &readySig1, std::chrono::milliseconds(1000));
        EXPECT_FALSE(r3.Killed());
        EXPECT_FALSE(r3.TimedOut());
        EXPECT_EQ(r3.index, 1u);
        EXPECT_EQ(r3.coordinator, r1.coordinator);

        // Verify readySig1 remains reusable after winning through CoordinateWithKill as well.
        //
        auto r4 = coop::CoordinateWithKill(ctx, &readySig1, std::chrono::milliseconds(1000));
        EXPECT_FALSE(r4.Killed());
        EXPECT_FALSE(r4.TimedOut());
        EXPECT_EQ(r4.index, 0u);
        EXPECT_EQ(r4.coordinator, r1.coordinator);

        EXPECT_EQ(ring->sq.sqe_tail, sqTailBefore);
        EXPECT_EQ(ctx->m_statistics.ioSubmits, submitsBefore);
    });
}
