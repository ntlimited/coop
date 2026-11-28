#include <gtest/gtest.h>
#include <semaphore>

#include "coop/coordinator.h"
#include "coop/countdown_latch.h"
#include "coop/epoch/epoch.h"
#include "coop/self.h"
#include "test_helpers.h"

namespace
{

using Epoch = coop::epoch::Epoch;

// Intrusive retire entry that records when it has been reclaimed.
//
struct TestEntry : coop::epoch::RetireEntry
{
    bool* reclaimed;

    static void Reclaim(coop::epoch::RetireEntry* e)
    {
        *static_cast<TestEntry*>(e)->reclaimed = true;
    }

    void Init(bool* flag)
    {
        reclaimed = flag;
        reclaim   = &TestEntry::Reclaim;
    }
};

// Run a test inside a cooperator. The epoch::Manager is provided automatically by the
// Cooperator — no bootstrap boilerplate required.
//
inline void RunWithEpoch(std::function<void(coop::Context*, coop::epoch::Manager&)> fn)
{
    test::RunInCooperator([fn = std::move(fn)](coop::Context* ctx)
    {
        fn(ctx, *coop::epoch::GetManager());
    });
}

} // end anon namespace

// ---- Epoch counter ----

TEST(EpochTest, InitialEpoch)
{
    RunWithEpoch([](coop::Context*, coop::epoch::Manager& mgr)
    {
        EXPECT_EQ(mgr.Current(), Epoch{1});
    });
}

TEST(EpochTest, Advance)
{
    RunWithEpoch([](coop::Context*, coop::epoch::Manager& mgr)
    {
        EXPECT_EQ(mgr.Advance(), Epoch{2});
        EXPECT_EQ(mgr.Advance(), Epoch{3});
        EXPECT_EQ(mgr.Current(), Epoch{3});
    });
}

// ---- Traversal pins ----

TEST(EpochTest, SafeEpochNoPins)
{
    RunWithEpoch([](coop::Context*, coop::epoch::Manager& mgr)
    {
        EXPECT_EQ(mgr.SafeEpoch(), Epoch::Alive());
    });
}

TEST(EpochTest, TraversalPinSetsSafeEpoch)
{
    RunWithEpoch([](coop::Context* ctx, coop::epoch::Manager& mgr)
    {
        auto ep = mgr.Enter(ctx);
        EXPECT_EQ(ep, Epoch{1});
        EXPECT_EQ(mgr.SafeEpoch(), Epoch{1});

        mgr.Exit(ctx);
        EXPECT_EQ(mgr.SafeEpoch(), Epoch::Alive());
    });
}

TEST(EpochTest, TraversalPinAfterAdvance)
{
    RunWithEpoch([](coop::Context* ctx, coop::epoch::Manager& mgr)
    {
        mgr.Advance();  // epoch = 2

        auto ep = mgr.Enter(ctx);
        EXPECT_EQ(ep, Epoch{1});
        EXPECT_EQ(mgr.SafeEpoch(), Epoch{1});

        mgr.Exit(ctx);
        EXPECT_EQ(mgr.SafeEpoch(), Epoch::Alive());
    });
}

TEST(EpochTest, GuardPinsAndUnpins)
{
    RunWithEpoch([](coop::Context* ctx, coop::epoch::Manager& mgr)
    {
        EXPECT_EQ(mgr.SafeEpoch(), Epoch::Alive());
        {
            coop::epoch::Guard guard(mgr, ctx);
            EXPECT_EQ(guard.PinnedEpoch(), Epoch{1});
            EXPECT_EQ(mgr.SafeEpoch(), Epoch{1});
        }
        EXPECT_EQ(mgr.SafeEpoch(), Epoch::Alive());
    });
}

// ---- Application pins ----

TEST(EpochTest, ApplicationPinSetsSafeEpoch)
{
    RunWithEpoch([](coop::Context* ctx, coop::epoch::Manager& mgr)
    {
        mgr.Pin(ctx, Epoch{1});
        EXPECT_EQ(mgr.SafeEpoch(), Epoch{1});

        // Epoch advances but pin stays at 1.
        //
        mgr.Advance();
        EXPECT_EQ(mgr.SafeEpoch(), Epoch{1});

        mgr.Unpin(ctx);
        EXPECT_EQ(mgr.SafeEpoch(), Epoch::Alive());
    });
}

TEST(EpochTest, ManagedApplicationPinSurvivesCreatorContextExit)
{
    RunWithEpoch([](coop::Context*, coop::epoch::Manager& mgr)
    {
        coop::epoch::ManagedPin pin;
        std::atomic<bool> pinned{false};
        std::atomic<Epoch> externalWatermark{Epoch::Alive()};
        mgr.SetExternalWatermark(&externalWatermark);

        coop::GetCooperator()->Spawn([&](coop::Context*)
        {
            mgr.Pin(pin, mgr.Current());
            pinned.store(true, std::memory_order_release);
        });
        while (!pinned.load(std::memory_order_acquire))
            coop::Yield();

        // The creating context has returned. The manager-owned application
        // pin must remain in the published minimum until explicitly released.
        auto snapshot = mgr.SnapshotPins();
        EXPECT_EQ(snapshot.applicationPins, 1u);
        EXPECT_EQ(snapshot.oldestApplication, Epoch{1});
        EXPECT_EQ(mgr.SafeEpoch(), Epoch{1});
        EXPECT_EQ(externalWatermark.load(std::memory_order_acquire), Epoch{1});

        bool reclaimed = false;
        TestEntry entry;
        entry.Init(&reclaimed);
        mgr.Retire(&entry);
        mgr.Advance();
        EXPECT_EQ(mgr.Reclaim(), 0u);
        EXPECT_FALSE(reclaimed);

        mgr.Unpin(pin);
        EXPECT_EQ(externalWatermark.load(std::memory_order_acquire), Epoch::Alive());
        EXPECT_EQ(mgr.Reclaim(), 1u);
        EXPECT_TRUE(reclaimed);
        mgr.SetExternalWatermark(nullptr);
    });
}

TEST(EpochTest, BothPinsTakenMinimum)
{
    RunWithEpoch([](coop::Context* ctx, coop::epoch::Manager& mgr)
    {
        mgr.Advance();         // epoch = 2
        mgr.Pin(ctx, Epoch{1}); // application at 1
        mgr.Enter(ctx);         // traversal at 2

        EXPECT_EQ(mgr.SafeEpoch(), Epoch{1});  // minimum of 1 and 2

        mgr.Exit(ctx);
        EXPECT_EQ(mgr.SafeEpoch(), Epoch{1});  // only application remains

        mgr.Unpin(ctx);
        EXPECT_EQ(mgr.SafeEpoch(), Epoch::Alive());
    });
}

TEST(EpochTest, TraversalPinRemainsComparableAcrossManagerSkew)
{
    RunWithEpoch([](coop::Context* ctx, coop::epoch::Manager& mgr)
    {
        for (uint32_t i = 0; i < 100; ++i)
            mgr.Advance();

        // A traversal is a quiescence marker, not a local snapshot version.
        // Pinning at the domain floor keeps it comparable with a writer whose
        // independently-owned manager may still be at a much smaller epoch.
        //
        EXPECT_EQ(mgr.Enter(ctx), Epoch{1});
        EXPECT_EQ(mgr.SafeEpoch(), Epoch{1});
        mgr.Exit(ctx);
    });
}

// ---- Retire and reclaim ----

TEST(EpochTest, ReclaimNoPins)
{
    RunWithEpoch([](coop::Context*, coop::epoch::Manager& mgr)
    {
        bool reclaimed = false;
        TestEntry entry;
        entry.Init(&reclaimed);

        mgr.Retire(&entry);
        EXPECT_EQ(mgr.PendingCount(), 1u);

        EXPECT_EQ(mgr.Reclaim(), 1u);
        EXPECT_EQ(mgr.PendingCount(), 0u);
        EXPECT_TRUE(reclaimed);
    });
}

TEST(EpochTest, ReclaimBlockedByTraversalPin)
{
    RunWithEpoch([](coop::Context* ctx, coop::epoch::Manager& mgr)
    {
        bool reclaimed = false;
        TestEntry entry;
        entry.Init(&reclaimed);

        mgr.Enter(ctx);      // pin at epoch 1
        mgr.Retire(&entry);  // retiredAt = 1

        // retiredAt(1) < safe(1) is false — blocked.
        //
        EXPECT_EQ(mgr.Reclaim(), 0u);
        EXPECT_FALSE(reclaimed);

        mgr.Exit(ctx);
        EXPECT_EQ(mgr.Reclaim(), 1u);
        EXPECT_TRUE(reclaimed);
    });
}

TEST(EpochTest, ReclaimBlockedByApplicationPin)
{
    RunWithEpoch([](coop::Context* ctx, coop::epoch::Manager& mgr)
    {
        bool reclaimed = false;
        TestEntry entry;
        entry.Init(&reclaimed);

        mgr.Pin(ctx, Epoch{1});
        mgr.Retire(&entry);

        EXPECT_EQ(mgr.Reclaim(), 0u);
        EXPECT_FALSE(reclaimed);

        mgr.Unpin(ctx);
        EXPECT_EQ(mgr.Reclaim(), 1u);
        EXPECT_TRUE(reclaimed);
    });
}

TEST(EpochTest, PartialReclaimAtEpochBoundary)
{
    RunWithEpoch([](coop::Context* ctx, coop::epoch::Manager& mgr)
    {
        bool r1 = false, r2 = false, r3 = false;
        TestEntry e1, e2, e3;
        e1.Init(&r1);
        e2.Init(&r2);
        e3.Init(&r3);

        mgr.Retire(&e1);  // retiredAt = 1
        mgr.Advance();    // epoch = 2
        mgr.Retire(&e2);  // retiredAt = 2
        mgr.Advance();    // epoch = 3
        mgr.Retire(&e3);  // retiredAt = 3

        // Pin at epoch 2 — e1 (retiredAt=1) is reclaimable, e2 and e3 are not.
        //
        mgr.Pin(ctx, Epoch{2});
        EXPECT_EQ(mgr.Reclaim(), 1u);
        EXPECT_TRUE(r1);
        EXPECT_FALSE(r2);
        EXPECT_FALSE(r3);
        EXPECT_EQ(mgr.PendingCount(), 2u);

        mgr.Unpin(ctx);
        EXPECT_EQ(mgr.Reclaim(), 2u);
        EXPECT_TRUE(r2);
        EXPECT_TRUE(r3);
        EXPECT_EQ(mgr.PendingCount(), 0u);
    });
}

// ---- Cross-context pin visibility ----

TEST(EpochTest, BlockedContextPinVisibleInSafeEpoch)
{
    RunWithEpoch([](coop::Context* ctx, coop::epoch::Manager& mgr)
    {
        bool reclaimed = false;
        TestEntry entry;
        entry.Init(&reclaimed);

        // Pre-acquire go so the child blocks after pinning, keeping the pin alive
        // while the parent does its reclaim check.
        //
        coop::Coordinator go;
        go.TryAcquire(ctx);

        ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            mgr.Enter(child);  // pin at epoch 1
            go.Acquire(child); // parent holds go — child blocks here
            mgr.Exit(child);
        });

        // Child has run, pinned, and blocked on go. Parent resumes here.
        //
        mgr.Retire(&entry);  // retiredAt = 1
        mgr.Advance();       // epoch = 2

        EXPECT_EQ(mgr.Reclaim(), 0u);  // child still pinned at 1
        EXPECT_FALSE(reclaimed);

        go.Release(ctx, false /* schedule */);
        ctx->Yield(true);  // let child unpin and exit

        EXPECT_EQ(mgr.Reclaim(), 1u);
        EXPECT_TRUE(reclaimed);
    });
}

// ---- Cross-cooperator pin visibility ----

// Two cooperators, each with its own independently advancing epoch::Manager. A reader on
// cooperator B publishes the domain-floor traversal pin while the writer on cooperator A
// tries to reclaim. The writer's SafeEpoch() must see that watermark and block reclamation
// until the reader exits even when B's local counter is far ahead of A's.
//
// Coordinators are not safe across cooperators (they manipulate a single cooperator's context
// queues). Cross-thread synchronization uses std::binary_semaphore instead — each cooperator
// has exactly one context in this test so blocking the cooperator thread is fine.
//
TEST(EpochTest, CrossCooperatorPinBlocksReclaim)
{
    bool reclaimed = false;

    // pinned:   B → A: watermark is live
    // reclaim:  A → B: reclaim attempt done, B may unpin now
    // released: B → A: B has unpinned, A may do final reclaim
    //
    std::binary_semaphore pinned{0}, reclaim{0}, released{0};

    // Writer cooperator (A) — owns the retire queue and drives reclamation.
    //
    coop::Cooperator coopA;
    coop::Thread threadA(&coopA);

    // Reader cooperator (B) — will pin at epoch 1.
    //
    coop::Cooperator coopB;
    coop::Thread threadB(&coopB);

    coopB.Submit([&](coop::Context* ctx)
    {
        coop::epoch::Manager mgrB;
        coop::epoch::SetManager(&mgrB);

        // Deliberately skew the reader's independently-owned local counter far
        // beyond the writer's. A traversal pin must remain a comparable
        // quiescence marker rather than publishing this unrelated value.
        //
        for (uint32_t i = 0; i < 100; ++i)
            mgrB.Advance();
        EXPECT_EQ(mgrB.Enter(ctx), Epoch{1});
        pinned.release();  // happens-before A's pinned.acquire() → A sees watermark

        reclaim.acquire(); // block until A has attempted reclaim

        mgrB.Exit(ctx);    // unpin — watermark reset to Alive()
        released.release();

        coop::epoch::SetManager(nullptr);
        ctx->GetCooperator()->Shutdown();
    });

    coopA.Submit([&](coop::Context* ctx)
    {
        coop::epoch::Manager mgrA;
        coop::epoch::SetManager(&mgrA);

        TestEntry entry;
        entry.Init(&reclaimed);
        mgrA.Retire(&entry);  // retiredAt = 1

        pinned.acquire();  // wait for B to publish watermark = 1

        // B's watermark = 1. SafeEpoch() across registry = 1.
        // entry.retiredAt(1) < safeEpoch(1) is false — blocked.
        //
        EXPECT_EQ(mgrA.Reclaim(), 0u);
        EXPECT_FALSE(reclaimed);

        reclaim.release(); // let B unpin
        released.acquire();

        // B's watermark = Alive(). SafeEpoch() = Alive(). Now reclaimable.
        //
        EXPECT_EQ(mgrA.Reclaim(), 1u);
        EXPECT_TRUE(reclaimed);

        coop::epoch::SetManager(nullptr);
        ctx->GetCooperator()->Shutdown();
    });
}

// A retire observer fires once per Retire, on this cooperator, and stops when
// cleared. Each entry is retired once: retiring the same entry twice corrupts
// the list. Both entries are reclaimed before the manager goes away.
//
TEST(EpochTest, RetireObserverRunsOnceThenStops)
{
    RunWithEpoch([](coop::Context*, coop::epoch::Manager& mgr)
    {
        int calls = 0;
        auto count = [](void* arg) { ++*static_cast<int*>(arg); };
        mgr.SetRetireObserver(count, &calls);

        bool reclaimedA = false;
        bool reclaimedB = false;
        TestEntry a;
        TestEntry b;
        a.Init(&reclaimedA);
        b.Init(&reclaimedB);

        mgr.Retire(&a);
        EXPECT_EQ(calls, 1);
        mgr.SetRetireObserver(nullptr, nullptr);
        mgr.Retire(&b);
        EXPECT_EQ(calls, 1);
        EXPECT_EQ(mgr.Reclaim(), 2u);
        EXPECT_TRUE(reclaimedA);
        EXPECT_TRUE(reclaimedB);
        EXPECT_EQ(mgr.PendingCount(), 0u);
    });
}


namespace
{
// Keep entries alive after callbacks so failed reclamation-order checks report
// assertions rather than reading storage that an incorrect batch already freed.
//
struct PausingRetireEntry : coop::epoch::RetireEntry
{
    size_t calls = 0;
    coop::CountdownLatch* entered = nullptr;
    coop::CountdownLatch* resume = nullptr;

    PausingRetireEntry()
    {
        reclaim = [](coop::epoch::RetireEntry* base)
        {
            auto& entry = *static_cast<PausingRetireEntry*>(base);
            ++entry.calls;
            if (entry.entered) entry.entered->Arrive();
            if (entry.resume)
                EXPECT_EQ(entry.resume->WaitKill(coop::Self()),
                    coop::CountdownLatch::WaitStatus::Completed);
        };
    }
};
} // namespace

TEST(EpochTest, YieldingReclaimKeepsNewPinnedRetirementQueued)
{
    RunWithEpoch([](coop::Context* ctx, coop::epoch::Manager& mgr)
    {
        ctx->SetDeadlineIn(std::chrono::seconds(3));
        coop::CountdownLatch entered(1), resume(1), finished(1);
        PausingRetireEntry oldEntry, newEntry;
        oldEntry.entered = &entered;
        oldEntry.resume = &resume;
        mgr.Retire(&oldEntry);
        mgr.Advance();
        size_t initialReclaimed = 0;
        ASSERT_TRUE(coop::Spawn({.stackSize = 65536}, [&](coop::Context*)
        {
            EXPECT_EQ(mgr.SafeEpoch(), Epoch::Alive());
            initialReclaimed = mgr.Reclaim();
            finished.Arrive();
        }));
        EXPECT_EQ(entered.WaitKill(ctx), coop::CountdownLatch::WaitStatus::Completed);
        EXPECT_EQ(oldEntry.calls, 1u);
        EXPECT_EQ(mgr.PendingCount(), 0u);

        // The cached Alive boundary predates this reader and its retirement.
        // Resume the old callback while the new reader still protects newEntry.
        mgr.Pin(ctx, mgr.Current());
        mgr.Advance();
        mgr.Retire(&newEntry);
        EXPECT_EQ(mgr.SafeEpoch(), Epoch{2});
        EXPECT_EQ(mgr.PendingCount(), 1u);
        resume.Arrive();
        EXPECT_EQ(finished.WaitKill(ctx), coop::CountdownLatch::WaitStatus::Completed);
        EXPECT_EQ(initialReclaimed, 1u);
        EXPECT_EQ(oldEntry.calls, 1u);
        EXPECT_EQ(newEntry.calls, 0u);
        EXPECT_EQ(mgr.PendingCount(), 1u);
        EXPECT_EQ(mgr.Reclaim(), 0u);

        mgr.Unpin(ctx);
        EXPECT_EQ(mgr.Reclaim(), 1u);
        EXPECT_EQ(newEntry.calls, 1u);
        EXPECT_EQ(mgr.PendingCount(), 0u);
        ctx->JoinChildren();
    });
}

TEST(EpochTest, ReentrantReclaimCannotConsumeActiveBatch)
{
    RunWithEpoch([](coop::Context* ctx, coop::epoch::Manager& mgr)
    {
        ctx->SetDeadlineIn(std::chrono::seconds(3));
        coop::CountdownLatch entered(1), resume(1), finished(1);
        PausingRetireEntry first, second, protectedEntry, added, afterEmpty;
        first.entered = &entered;
        first.resume = &resume;
        size_t notifications = 0;
        mgr.SetRetireObserver([](void* arg) { ++*static_cast<size_t*>(arg); }, &notifications);
        mgr.Retire(&first);
        mgr.Retire(&second);
        mgr.Advance();
        mgr.Retire(&protectedEntry);
        size_t outerReclaimed = 0;
        ASSERT_TRUE(coop::Spawn({.stackSize = 65536}, [&](coop::Context*)
        {
            outerReclaimed = mgr.Reclaim(Epoch{2});
            finished.Arrive();
        }));
        EXPECT_EQ(entered.WaitKill(ctx), coop::CountdownLatch::WaitStatus::Completed);
        EXPECT_EQ(first.calls, 1u);
        EXPECT_EQ(second.calls, 0u);
        EXPECT_EQ(mgr.PendingCount(), 1u);

        mgr.Pin(ctx, mgr.Current());
        mgr.Advance();
        mgr.Retire(&added);
        EXPECT_EQ(notifications, 4u);
        EXPECT_EQ(mgr.PendingCount(), 2u);
        EXPECT_EQ(mgr.Reclaim(), 0u);
        EXPECT_EQ(second.calls, 0u);
        EXPECT_EQ(protectedEntry.calls, 0u);
        EXPECT_EQ(added.calls, 0u);

        // A nested fresh boundary may consume the live suffix, but the second
        // entry admitted by the parked outer call remains owned by that call.
        mgr.Unpin(ctx);
        EXPECT_EQ(mgr.Reclaim(), 2u);
        EXPECT_EQ(second.calls, 0u);
        EXPECT_EQ(protectedEntry.calls, 1u);
        EXPECT_EQ(added.calls, 1u);
        EXPECT_EQ(mgr.PendingCount(), 0u);
        mgr.Advance();
        mgr.Retire(&afterEmpty);
        EXPECT_EQ(notifications, 5u);
        EXPECT_EQ(mgr.PendingCount(), 1u);
        EXPECT_EQ(mgr.Reclaim(), 1u);
        EXPECT_EQ(afterEmpty.calls, 1u);

        resume.Arrive();
        EXPECT_EQ(finished.WaitKill(ctx), coop::CountdownLatch::WaitStatus::Completed);
        EXPECT_EQ(outerReclaimed, 2u);
        EXPECT_EQ(first.calls, 1u);
        EXPECT_EQ(second.calls, 1u);
        EXPECT_EQ(protectedEntry.calls, 1u);
        EXPECT_EQ(added.calls, 1u);
        EXPECT_EQ(afterEmpty.calls, 1u);
        EXPECT_EQ(mgr.PendingCount(), 0u);
        EXPECT_EQ(mgr.Reclaim(), 0u);
        mgr.SetRetireObserver(nullptr, nullptr);
        ctx->JoinChildren();
    });
}


namespace
{
struct ReclaimFailure {};

struct ThrowingRetireEntry : coop::epoch::RetireEntry
{
    coop::epoch::Manager* manager;
    coop::epoch::RetireEntry* added;
    size_t calls = 0;
    size_t nestedReclaimed = 0;
    size_t pendingAfterNested = 0;

    ThrowingRetireEntry(coop::epoch::Manager& mgr, coop::epoch::RetireEntry& entry)
    : manager(&mgr), added(&entry)
    {
        reclaim = [](coop::epoch::RetireEntry* base)
        {
            auto& entry = *static_cast<ThrowingRetireEntry*>(base);
            ++entry.calls;
            entry.manager->Advance();
            entry.manager->Retire(entry.added);
            entry.nestedReclaimed = entry.manager->Reclaim();
            entry.pendingAfterNested = entry.manager->PendingCount();
            throw ReclaimFailure{};
        };
    }
};
} // namespace

TEST(EpochTest, ThrowingReclaimRestoresUninvokedBatchBeforeLiveQueue)
{
    RunWithEpoch([](coop::Context* ctx, coop::epoch::Manager& mgr)
    {
        PausingRetireEntry completed, remainingA, remainingB, protectedEntry, added;
        ThrowingRetireEntry throwing(mgr, added);
        size_t notifications = 0;
        mgr.SetRetireObserver([](void* arg) { ++*static_cast<size_t*>(arg); }, &notifications);
        mgr.Retire(&completed);
        mgr.Retire(&throwing);
        mgr.Retire(&remainingA);
        mgr.Retire(&remainingB);
        mgr.Advance();
        mgr.Retire(&protectedEntry);
        mgr.Pin(ctx, mgr.Current());

        EXPECT_THROW(mgr.Reclaim(), ReclaimFailure);
        EXPECT_EQ(completed.calls, 1u);
        EXPECT_EQ(throwing.calls, 1u);
        EXPECT_EQ(throwing.nestedReclaimed, 0u);
        EXPECT_EQ(throwing.pendingAfterNested, 2u);
        EXPECT_EQ(remainingA.calls, 0u);
        EXPECT_EQ(remainingB.calls, 0u);
        EXPECT_EQ(protectedEntry.calls, 0u);
        EXPECT_EQ(added.calls, 0u);
        EXPECT_EQ(notifications, 6u);
        EXPECT_EQ(mgr.PendingCount(), 4u);

        // Restored epoch-1 entries precede the protected epoch-2 suffix and
        // the epoch-3 entry retired by the throwing callback.
        EXPECT_EQ(mgr.Reclaim(), 2u);
        EXPECT_EQ(remainingA.calls, 1u);
        EXPECT_EQ(remainingB.calls, 1u);
        EXPECT_EQ(mgr.PendingCount(), 2u);
        mgr.Unpin(ctx);
        EXPECT_EQ(mgr.Reclaim(), 2u);
        EXPECT_EQ(protectedEntry.calls, 1u);
        EXPECT_EQ(added.calls, 1u);
        EXPECT_EQ(completed.calls, 1u);
        EXPECT_EQ(throwing.calls, 1u);
        EXPECT_EQ(mgr.PendingCount(), 0u);
        mgr.SetRetireObserver(nullptr, nullptr);
    });
}

TEST(EpochTest, ThrowingReclaimRestoresTailAfterNestedCallEmptiesQueue)
{
    RunWithEpoch([](coop::Context*, coop::epoch::Manager& mgr)
    {
        PausingRetireEntry remainingA, remainingB, added, afterThrow;
        ThrowingRetireEntry throwing(mgr, added);
        mgr.Retire(&throwing);
        mgr.Retire(&remainingA);
        mgr.Retire(&remainingB);

        EXPECT_THROW(mgr.Reclaim(), ReclaimFailure);
        EXPECT_EQ(throwing.calls, 1u);
        EXPECT_EQ(throwing.nestedReclaimed, 1u);
        EXPECT_EQ(throwing.pendingAfterNested, 0u);
        EXPECT_EQ(added.calls, 1u);
        EXPECT_EQ(remainingA.calls, 0u);
        EXPECT_EQ(remainingB.calls, 0u);
        EXPECT_EQ(mgr.PendingCount(), 2u);

        // Appending after recovery must use the restored batch's tail.
        mgr.Advance();
        mgr.Retire(&afterThrow);
        EXPECT_EQ(mgr.PendingCount(), 3u);
        EXPECT_EQ(mgr.Reclaim(), 3u);
        EXPECT_EQ(remainingA.calls, 1u);
        EXPECT_EQ(remainingB.calls, 1u);
        EXPECT_EQ(afterThrow.calls, 1u);
        EXPECT_EQ(added.calls, 1u);
        EXPECT_EQ(throwing.calls, 1u);
        EXPECT_EQ(mgr.PendingCount(), 0u);
        EXPECT_EQ(mgr.Reclaim(), 0u);
    });
}
