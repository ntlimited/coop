#include <gtest/gtest.h>
#include <algorithm>
#include <memory>
#include <cstdlib>
#include <random>
#include <semaphore>
#include <thread>
#include <vector>

#include "coop/cooperator.h"
#include "coop/coordinator.h"
#include "coop/countdown_latch.h"
#include "coop/epoch/epoch.h"
#include "coop/self.h"
#include "coop/thread.h"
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

// ---- Watermark publication ----
//
// The published watermark is the minimum over every pin that feeds PublishWatermark: traversal
// and application slots on every live context of the cooperator plus the manager's managed pins.
// These tests compare it with a minimum computed independently from the operations applied.

namespace
{

// An idle context parked on its own coordinator: it exists on the cooperator (so every watermark
// scan visits it) until Release() lets it run to completion.
//
struct ParkedContext
{
    coop::Coordinator go;
    coop::Context*    ctx{nullptr};
    bool              done{false};

    explicit ParkedContext(coop::Context* owner)
    {
        go.TryAcquire(owner);
        owner->GetCooperator()->Spawn([this](coop::Context* self)
        {
            ctx = self;
            go.Acquire(self);
            done = true;
        });
    }

    void Release(coop::Context* owner)
    {
        go.Release(owner, false);
        while (!done)
            owner->Yield(true);
        owner->Yield(true);  // let the cooperator retire the finished context
    }
};

struct LiveNode : coop::epoch::RetireEntry
{
    static constexpr uint64_t kLive = 0x1ee711feULL;
    std::atomic<uint64_t> magic{kLive};
};

Epoch Watermark(coop::Context* ctx)
{
    return ctx->GetCooperator()->GetEpochWatermark();
}

} // end anon namespace

// Randomized differential: after every operation the published watermark (and the external one
// when attached) must equal the minimum of the pins the operations have established. Contexts
// are created and destroyed while the test runs, including ones that die holding a pin (the
// watermark may then sit low until the next publication, never above the minimum). A second
// Manager on the same cooperator is created, destroyed and used to pin and unpin slots; its
// destruction resets the watermark to Alive(), so equality is only required after the next
// publication.
//
TEST(EpochWatermarkTest, RandomizedMatchesIndependentMinimum)
{
    RunWithEpoch([](coop::Context* driver, coop::epoch::Manager& mgr)
    {
        constexpr size_t kOperations = 1'000'000;
        constexpr size_t kMaxContexts = 12;
        constexpr size_t kManaged = 6;
        for (int i = 0; i < 40; ++i) mgr.Advance();

        struct Slot
        {
            std::unique_ptr<ParkedContext> parked;
            coop::Context* ctx;
            bool traversal{false};
            uint64_t app{0};
        };
        std::vector<Slot> slots;
        for (int i = 0; i < 4; ++i)
        {
            auto p = std::make_unique<ParkedContext>(driver);
            coop::Context* c = p->ctx;
            slots.push_back({std::move(p), c});
        }

        std::unique_ptr<coop::epoch::Manager> second;
        bool stale = false;      // the watermark may differ from the minimum until a publication
        bool staleHigh = false;  // ... and may even be above it (second Manager destroyed)
        coop::epoch::ManagedPin managed[kManaged];
        uint64_t managedEpoch[kManaged]{};
        std::atomic<Epoch> external{Epoch::Alive()};
        bool externalAttached = false;
        bool externalFresh = false;  // has a publication happened since attach

        // A second Manager's scan cannot see the first one's managed pins (they belong to one
        // Manager's list), so it only publishes slot pins while there are none.
        //
        auto anyManaged = [&]()
        {
            return std::any_of(std::begin(managedEpoch), std::end(managedEpoch),
                [](uint64_t e) { return e != 0; });
        };

        auto expected = [&]() -> Epoch
        {
            uint64_t m = UINT64_MAX;
            for (auto const& s : slots)
            {
                if (s.traversal) m = std::min<uint64_t>(m, 1);
                if (s.app) m = std::min(m, s.app);
            }
            for (auto e : managedEpoch)
                if (e) m = std::min(m, e);
            return Epoch{m};
        };

        std::mt19937_64 rng(0x5eed'e0c4ULL);
        auto pick = [&](size_t n) { return static_cast<size_t>(rng() % n); };

        for (size_t op = 0; op < kOperations; ++op)
        {
            bool published = true;
            bool viaSecond = false;
            switch (pick(16))
            {
            case 0: case 1: case 2: case 3:   // Enter on a context without a traversal
            {
                // Mostly keep one traversal open at a time, as lookups do, so a lone
                // traversal meets every kind of pin change before its Exit.
                //
                size_t open = std::count_if(slots.begin(), slots.end(),
                    [](Slot const& x) { return x.traversal; });
                auto& s = slots[pick(slots.size())];
                if (s.traversal || (open && pick(8))) { published = false; break; }
                s.traversal = true;
                mgr.Enter(s.ctx);
                break;
            }
            case 4: case 5: case 6: case 7:   // Exit
            {
                auto& s = slots[pick(slots.size())];
                if (!s.traversal) { published = false; break; }
                s.traversal = false;
                mgr.Exit(s.ctx);
                break;
            }
            case 8: case 9:                   // application pin
            {
                auto& s = slots[pick(slots.size())];
                if (s.app) { published = false; break; }
                coop::epoch::Manager& m = (second && !anyManaged() && pick(2)) ? *second : mgr;
                // The external target belongs to the first Manager alone.
                if (&m == second.get()) viaSecond = true;
                s.app = 1 + pick(std::min(mgr.Current(), m.Current()).Value());
                m.Pin(s.ctx, Epoch{s.app});
                break;
            }
            case 10: case 11:                 // application unpin
            {
                auto& s = slots[pick(slots.size())];
                if (!s.app) { published = false; break; }
                s.app = 0;
                coop::epoch::Manager& m = (second && !anyManaged() && pick(2)) ? *second : mgr;
                if (&m == second.get()) viaSecond = true;
                m.Unpin(s.ctx);
                break;
            }
            case 12:                          // managed pin add or remove
            {
                size_t i = pick(kManaged);
                if (managedEpoch[i])
                {
                    managedEpoch[i] = 0;
                    mgr.Unpin(managed[i]);
                }
                else if (second)
                {
                    published = false;
                }
                else
                {
                    managedEpoch[i] = 1 + pick(mgr.Current().Value());
                    mgr.Pin(managed[i], Epoch{managedEpoch[i]});
                }
                break;
            }
            case 13:                          // create or destroy a context
            {
                published = false;
                if (slots.size() < kMaxContexts && pick(2))
                {
                    auto p = std::make_unique<ParkedContext>(driver);
                    coop::Context* c = p->ctx;
                    slots.push_back({std::move(p), c});
                }
                else
                {
                    size_t i = pick(slots.size());
                    if (slots.size() > 1)
                    {
                        if (slots[i].traversal || slots[i].app) stale = true;
                        slots[i].parked->Release(driver);
                        slots.erase(slots.begin() + i);
                    }
                }
                break;
            }
            case 14:                          // attach or detach the external watermark
            {
                published = false;
                externalAttached = !externalAttached;
                mgr.SetExternalWatermark(externalAttached ? &external : nullptr);
                externalFresh = false;
                break;
            }
            case 15:                          // create or destroy the second Manager
            {
                published = false;
                if (second)
                {
                    second.reset();
                    stale = staleHigh = true;
                    // Its teardown reset the external target too.
                    externalFresh = false;
                }
                else if (pick(2))
                {
                    second = std::make_unique<coop::epoch::Manager>(driver->GetCooperator());
                    while (second->Current() < mgr.Current()) second->Advance();
                }
                break;
            }
            default:
                if (pick(8) == 0)
                {
                    mgr.Advance();
                    if (second) second->Advance();
                }
                published = false;
                break;
            }

            if (published) stale = staleHigh = false;
            if (viaSecond) externalFresh = false;
            else if (published && externalAttached) externalFresh = true;
            Epoch want = expected();
            Epoch got = Watermark(driver);
            bool ok = staleHigh ? true : stale ? got <= want : got == want;
            if (ok && externalAttached && externalFresh && !stale)
                ok = external.load(std::memory_order_acquire) == want;
            if (!ok)
            {
                ADD_FAILURE() << "op " << op << ": published " << Watermark(driver).Value()
                              << " external " << external.load().Value()
                              << " expected " << want.Value();
                break;
            }
        }

        // Unwind so teardown observes a quiescent manager.
        //
        for (size_t i = 0; i < kManaged; ++i)
            if (managedEpoch[i]) mgr.Unpin(managed[i]);
        for (auto& s : slots)
        {
            if (s.traversal) mgr.Exit(s.ctx);
            if (s.app) mgr.Unpin(s.ctx);
        }
        EXPECT_EQ(Watermark(driver), Epoch::Alive());
        mgr.SetExternalWatermark(nullptr);
        second.reset();
        for (auto& s : slots)
            s.parked->Release(driver);
    });
}

// Several reader cooperators, each hosting parked contexts, traverse a shared pointer under a
// Guard while an independent writer on its own cooperator swaps the pointer, retires the old
// node and reclaims through the cross-cooperator SafeEpoch. A node freed while a reader still
// holds it shows as a poisoned value here and as a use-after-free under the sanitizers.
//
TEST(EpochWatermarkTest, ConcurrentReclaimerNeverFreesTraversedNode)
{
    using Node = LiveNode;

    constexpr int kReaders = 3;
    constexpr int kParked = 8;
    constexpr int kSwaps = 20000;

    std::atomic<Node*> slot{new Node};
    std::atomic<bool> done{false};
    std::atomic<uint64_t> poisoned{0};
    std::atomic<uint64_t> traversals{0};
    std::atomic<int> readersReady{0};

    {
    coop::Cooperator coopW;
    coop::Thread threadW(&coopW);
    std::vector<std::unique_ptr<coop::Cooperator>> readerCoops;
    std::vector<std::unique_ptr<coop::Thread>> readerThreads;
    for (int r = 0; r < kReaders; ++r)
    {
        readerCoops.push_back(std::make_unique<coop::Cooperator>());
        readerThreads.push_back(std::make_unique<coop::Thread>(readerCoops.back().get()));
        readerCoops.back()->Submit([&](coop::Context* ctx)
        {
            auto& mgr = *coop::epoch::GetManager();
            for (int i = 0; i < 5; ++i) mgr.Advance();
            std::vector<std::unique_ptr<ParkedContext>> parked;
            for (int i = 0; i < kParked; ++i)
                parked.push_back(std::make_unique<ParkedContext>(ctx));
            readersReady.fetch_add(1);

            uint64_t n = 0;
            while (!done.load(std::memory_order_acquire))
            {
                // A sibling snapshot appears and disappears while traversals are open.
                //
                coop::Context* sibling = parked[n % kParked]->ctx;
                {
                    coop::epoch::Guard guard(mgr, ctx);
                    if (n % 5 == 0) mgr.Pin(sibling, mgr.Current());
                    Node* node = slot.load(std::memory_order_acquire);
                    // Hold the node long enough that an early free is observable.
                    //
                    for (int k = 0; k < 256; ++k)
                    {
                        if (node->magic.load(std::memory_order_relaxed) != Node::kLive)
                        {
                            poisoned.fetch_add(1);
                            break;
                        }
                    }
                    if (n % 5 == 0) mgr.Unpin(sibling);
                }
                ++n;
                if (n % 16 == 0) ctx->Yield(true);
            }
            traversals.fetch_add(n);
            for (auto& p : parked) p->Release(ctx);
            ctx->GetCooperator()->Shutdown();
        });
    }

    coopW.Submit([&](coop::Context* ctx)
    {
        auto& mgr = *coop::epoch::GetManager();
        while (readersReady.load() < kReaders)
            ctx->Yield(true);
        for (int i = 0; i < kSwaps; ++i)
        {
            Node* fresh = new Node;
            fresh->reclaim = [](coop::epoch::RetireEntry* e)
            {
                auto* n = static_cast<Node*>(e);
                n->magic.store(0xdead, std::memory_order_relaxed);
                delete n;
            };
            Node* old = slot.exchange(fresh, std::memory_order_release);
            old->reclaim = fresh->reclaim;
            mgr.Retire(old);
            mgr.Advance();
            mgr.Reclaim();
            if (i % 64 == 0) ctx->Yield(true);
        }
        done.store(true, std::memory_order_release);
        // Everything still queued is reclaimable once the readers have left their guards.
        //
        for (int spin = 0; mgr.PendingCount() && spin < 1000000; ++spin)
        {
            mgr.Reclaim();
            ctx->Yield(true);
        }
        EXPECT_EQ(mgr.PendingCount(), 0u);
        ctx->GetCooperator()->Shutdown();
    });
    }  // threads join here

    delete slot.load(std::memory_order_acquire);
    EXPECT_EQ(poisoned.load(), 0u);
    EXPECT_GT(traversals.load(), 0u);
}

// ---- Traversal exit publication hazards ----
//
// Exit may republish the watermark it saved at Enter instead of scanning. Each case below
// changes the pin set, or the way the watermark is published, while a traversal is open and
// checks the value Exit leaves behind against the true minimum.

TEST(EpochWatermarkTest, OverlappingTraversalsOnDifferentContexts)
{
    RunWithEpoch([](coop::Context* driver, coop::epoch::Manager& mgr)
    {
        ParkedContext a(driver), b(driver), c(driver);
        for (int order = 0; order < 6; ++order)
        {
            static constexpr int perms[6][3] = {{0,1,2},{0,2,1},{1,0,2},{1,2,0},{2,0,1},{2,1,0}};
            coop::Context* ctxs[3] = {a.ctx, b.ctx, c.ctx};
            for (auto* x : ctxs) mgr.Enter(x);
            EXPECT_EQ(Watermark(driver), Epoch{1});
            for (int i = 0; i < 3; ++i)
            {
                mgr.Exit(ctxs[perms[order][i]]);
                // At least one traversal is still open until the last Exit.
                EXPECT_EQ(Watermark(driver), i < 2 ? Epoch{1} : Epoch::Alive());
            }
        }

        // Enter, Enter, Exit, Enter, Exit, Exit: the saved value must not outlive its Exit.
        //
        mgr.Enter(a.ctx);
        mgr.Enter(b.ctx);
        mgr.Exit(a.ctx);
        mgr.Enter(c.ctx);
        mgr.Exit(b.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{1});
        mgr.Exit(c.ctx);
        EXPECT_EQ(Watermark(driver), Epoch::Alive());
        a.Release(driver); b.Release(driver); c.Release(driver);
    });
}

TEST(EpochWatermarkTest, SnapshotEstablishedDuringTraversalSurvivesExit)
{
    RunWithEpoch([](coop::Context* driver, coop::epoch::Manager& mgr)
    {
        for (int i = 0; i < 50; ++i) mgr.Advance();
        ParkedContext reader(driver), other(driver);

        // Nothing pinned: Enter would save Alive(). A snapshot at 42 appears before Exit.
        //
        mgr.Enter(reader.ctx);
        mgr.Pin(other.ctx, Epoch{42});
        mgr.Exit(reader.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{42});
        mgr.Unpin(other.ctx);
        EXPECT_EQ(Watermark(driver), Epoch::Alive());

        // The same context establishes the snapshot itself.
        //
        mgr.Enter(reader.ctx);
        mgr.Pin(reader.ctx, Epoch{42});
        mgr.Exit(reader.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{42});
        mgr.Unpin(reader.ctx);

        // A snapshot that comes and goes inside the traversal.
        //
        mgr.Enter(reader.ctx);
        mgr.Pin(other.ctx, Epoch{42});
        mgr.Unpin(other.ctx);
        mgr.Exit(reader.ctx);
        EXPECT_EQ(Watermark(driver), Epoch::Alive());

        // An older snapshot at Enter is released, a younger one taken, during the traversal.
        //
        mgr.Pin(other.ctx, Epoch{7});
        mgr.Enter(reader.ctx);
        mgr.Unpin(other.ctx);
        mgr.Pin(other.ctx, Epoch{30});
        mgr.Exit(reader.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{30});
        mgr.Unpin(other.ctx);
        reader.Release(driver); other.Release(driver);
    });
}

TEST(EpochWatermarkTest, ManagedPinChangesDuringTraversalSurviveExit)
{
    RunWithEpoch([](coop::Context* driver, coop::epoch::Manager& mgr)
    {
        for (int i = 0; i < 50; ++i) mgr.Advance();
        ParkedContext reader(driver);
        coop::epoch::ManagedPin early, late;

        mgr.Enter(reader.ctx);
        mgr.Pin(late, Epoch{40});
        mgr.Exit(reader.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{40});

        mgr.Pin(early, Epoch{9});
        mgr.Enter(reader.ctx);
        mgr.Unpin(early);
        mgr.Exit(reader.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{40});

        mgr.Unpin(late);
        EXPECT_EQ(Watermark(driver), Epoch::Alive());
        reader.Release(driver);
    });
}

// A traversal left open by a context that is destroyed must not wedge the floor at 1: the
// next traversal and its Exit recompute the true minimum.
//
TEST(EpochWatermarkTest, ContextDestroyedWhilePinnedDoesNotWedgeWatermark)
{
    RunWithEpoch([](coop::Context* driver, coop::epoch::Manager& mgr)
    {
        ParkedContext survivor(driver), doomed(driver);
        mgr.Enter(doomed.ctx);
        doomed.Release(driver);  // the context ends without Exit; its pin dies with it
        EXPECT_LE(Watermark(driver), Epoch{1});  // stale-low is allowed, never high

        mgr.Enter(survivor.ctx);
        mgr.Exit(survivor.ctx);
        EXPECT_EQ(Watermark(driver), Epoch::Alive());

        // Same with a traversal that is still open when the doomed one is destroyed.
        //
        ParkedContext second(driver), third(driver);
        mgr.Enter(second.ctx);
        mgr.Enter(third.ctx);
        second.Release(driver);
        mgr.Exit(third.ctx);
        EXPECT_EQ(Watermark(driver), Epoch::Alive());
        survivor.Release(driver); third.Release(driver);
    });
}

// A traversal that is suspended (its context blocked mid-guard) while other contexts run their
// own traversals and snapshots. In release builds a Guard can also be held across a yield; the
// ordering of published values is the same as this blocked-context interleaving.
//
TEST(EpochWatermarkTest, SuspendedTraversalWithInterleavedContexts)
{
    RunWithEpoch([](coop::Context* driver, coop::epoch::Manager& mgr)
    {
        for (int i = 0; i < 20; ++i) mgr.Advance();
        coop::Coordinator hold;
        hold.TryAcquire(driver);
        bool exited = false;
        coop::Context* suspended = nullptr;
        driver->GetCooperator()->Spawn([&](coop::Context* self)
        {
            suspended = self;
            mgr.Enter(self);
            hold.Acquire(self);
            mgr.Exit(self);
            exited = true;
        });
        ASSERT_NE(suspended, nullptr);
        ParkedContext other(driver);

        // Entering and leaving other traversals never lets the floor rise past the open one.
        //
        mgr.Enter(other.ctx);
        mgr.Exit(other.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{1});
        mgr.Pin(other.ctx, Epoch{15});
        mgr.Unpin(other.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{1});

        mgr.Pin(other.ctx, Epoch{15});
        hold.Release(driver, false);
        while (!exited) driver->Yield(true);
        EXPECT_EQ(Watermark(driver), Epoch{15});
        mgr.Unpin(other.ctx);
        EXPECT_EQ(Watermark(driver), Epoch::Alive());
        other.Release(driver);
    });
}

TEST(EpochWatermarkTest, ExternalWatermarkFollowsEveryPublication)
{
    RunWithEpoch([](coop::Context* driver, coop::epoch::Manager& mgr)
    {
        for (int i = 0; i < 20; ++i) mgr.Advance();
        ParkedContext reader(driver), other(driver);
        std::atomic<Epoch> external{Epoch::Alive()};

        // Attached before the traversal.
        //
        mgr.SetExternalWatermark(&external);
        mgr.Enter(reader.ctx);
        EXPECT_EQ(external.load(), Epoch{1});
        EXPECT_EQ(Watermark(driver), Epoch{1});
        mgr.Exit(reader.ctx);
        EXPECT_EQ(external.load(), Epoch::Alive());
        EXPECT_EQ(Watermark(driver), Epoch::Alive());

        // Attached mid-traversal: Exit must still leave both targets at the true minimum.
        //
        mgr.SetExternalWatermark(nullptr);
        mgr.Pin(other.ctx, Epoch{12});
        mgr.Enter(reader.ctx);
        external.store(Epoch::Alive());
        mgr.SetExternalWatermark(&external);
        mgr.Exit(reader.ctx);
        EXPECT_EQ(external.load(), Epoch{12});
        EXPECT_EQ(Watermark(driver), Epoch{12});

        // Detached mid-traversal: the external target is no longer written.
        //
        mgr.Enter(reader.ctx);
        mgr.SetExternalWatermark(nullptr);
        external.store(Epoch{3});
        mgr.Exit(reader.ctx);
        EXPECT_EQ(external.load(), Epoch{3});
        EXPECT_EQ(Watermark(driver), Epoch{12});

        mgr.Unpin(other.ctx);
        reader.Release(driver); other.Release(driver);
    });
}

// A second Manager on the cooperator publishes to the same watermark; destroying it resets the
// watermark, and the cooperator's own manager must not resurrect a value saved before that.
//
TEST(EpochWatermarkTest, ManagerTeardownResetsWatermark)
{
    RunWithEpoch([](coop::Context* driver, coop::epoch::Manager& mgr)
    {
        for (int i = 0; i < 20; ++i) mgr.Advance();
        ParkedContext reader(driver), other(driver);
        mgr.Pin(other.ctx, Epoch{12});
        EXPECT_EQ(Watermark(driver), Epoch{12});
        {
            coop::epoch::Manager second(driver->GetCooperator());
            second.Enter(reader.ctx);
            EXPECT_EQ(Watermark(driver), Epoch{1});
            second.Exit(reader.ctx);
            EXPECT_EQ(Watermark(driver), Epoch{12});
            second.Enter(reader.ctx);
        }  // teardown with a traversal open: the watermark is reset
        EXPECT_EQ(Watermark(driver), Epoch::Alive());

        // The cooperator's own manager recovers the true minimum on its next recomputation.
        //
        mgr.Exit(reader.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{12});
        mgr.Enter(reader.ctx);
        mgr.Exit(reader.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{12});
        mgr.Unpin(other.ctx);
        reader.Release(driver); other.Release(driver);
    });
}

// ---- The published watermark belongs to the cooperator ----
//
// More than one Manager can exist on a cooperator, and contexts can die holding pins. Exit's
// restored value must stay at or below the true minimum through both.

// A slot pin taken through a second Manager while the first one's traversal is open.
//
TEST(EpochWatermarkTest, SlotPinThroughSecondManagerDuringTraversal)
{
    RunWithEpoch([](coop::Context* driver, coop::epoch::Manager& mgr)
    {
        for (int i = 0; i < 20; ++i) mgr.Advance();
        ParkedContext reader(driver), other(driver);
        coop::epoch::Manager second(driver->GetCooperator());
        for (int i = 0; i < 20; ++i) second.Advance();
        mgr.Enter(reader.ctx);
        second.Pin(other.ctx, Epoch{12});
        mgr.Exit(reader.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{12});
        second.Unpin(other.ctx);
        reader.Release(driver); other.Release(driver);
    });
}

// A second Manager's teardown resets the watermark to Alive() under a live pin; the first
// Manager's next traversal must repair it, not restore it.
//
TEST(EpochWatermarkTest, SecondManagerTeardownThenLookupsRepairs)
{
    RunWithEpoch([](coop::Context* driver, coop::epoch::Manager& mgr)
    {
        for (int i = 0; i < 20; ++i) mgr.Advance();
        ParkedContext reader(driver), other(driver);
        mgr.Pin(other.ctx, Epoch{12});
        { coop::epoch::Manager second(driver->GetCooperator()); }
        EXPECT_EQ(Watermark(driver), Epoch::Alive());
        for (int i = 0; i < 3; ++i)
        {
            mgr.Enter(reader.ctx);
            mgr.Exit(reader.ctx);
            EXPECT_EQ(Watermark(driver), Epoch{12});
        }
        mgr.Unpin(other.ctx);
        reader.Release(driver); other.Release(driver);
    });
}

// A second Manager is destroyed while a traversal is open (its destructor stores Alive() over the
// live traversal pin); a second traversal then enters and the first exits. A word that survived
// the destructor would be restored at the first Exit while the second traversal is still open.
//
TEST(EpochWatermarkTest, SecondManagerTeardownDuringTraversalThenSecondEnter)
{
    RunWithEpoch([](coop::Context* driver, coop::epoch::Manager& mgr)
    {
        ParkedContext a(driver), b(driver);
        mgr.Enter(a.ctx);
        { coop::epoch::Manager second(driver->GetCooperator()); }
        mgr.Enter(b.ctx);
        mgr.Exit(a.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{1}) << "b is still traversing";
        mgr.Exit(b.ctx);
        EXPECT_EQ(Watermark(driver), Epoch::Alive());
        a.Release(driver); b.Release(driver);
    });
}

// A context that dies holding an application pin leaves the watermark low; the next traversal
// repairs it.
//
TEST(EpochWatermarkTest, ContextDiedHoldingApplicationPinRepairedByLookup)
{
    RunWithEpoch([](coop::Context* driver, coop::epoch::Manager& mgr)
    {
        for (int i = 0; i < 20; ++i) mgr.Advance();
        ParkedContext reader(driver), doomed(driver);
        mgr.Pin(doomed.ctx, Epoch{7});
        doomed.Release(driver);
        EXPECT_EQ(Watermark(driver), Epoch{7});
        mgr.Enter(reader.ctx);
        mgr.Exit(reader.ctx);
        EXPECT_EQ(Watermark(driver), Epoch::Alive());
        reader.Release(driver);
    });
}

// An application unpin on another context while a traversal is open.
//
TEST(EpochWatermarkTest, UnpinOnlyDuringTraversal)
{
    RunWithEpoch([](coop::Context* driver, coop::epoch::Manager& mgr)
    {
        for (int i = 0; i < 20; ++i) mgr.Advance();
        ParkedContext reader(driver), other(driver);
        mgr.Pin(other.ctx, Epoch{9});
        mgr.Enter(reader.ctx);
        mgr.Unpin(other.ctx);
        mgr.Exit(reader.ctx);
        EXPECT_EQ(Watermark(driver), Epoch::Alive());
        reader.Release(driver); other.Release(driver);
    });
}

// ---- A second Manager and the first Manager's managed pins ----
//
// A scan sees every context slot but only its own Manager's managed pins. The word that lets
// Exit skip the scan is therefore written and used only by the cooperator's own Manager; every
// scan or Exit through another Manager behaves as if the word did not exist.

// The own Manager holds a managed pin at 5; a second Manager pins a slot at 12 (its scan cannot
// see the managed pin). The own Manager's lookups must republish at most 5, never the 12.
//
TEST(EpochWatermarkTest, SecondManagerScanDoesNotHideOwnManagedPinFromLookups)
{
    RunWithEpoch([](coop::Context* driver, coop::epoch::Manager& mgr)
    {
        for (int i = 0; i < 20; ++i) mgr.Advance();
        ParkedContext reader(driver), other(driver);
        coop::epoch::Manager second(driver->GetCooperator());
        for (int i = 0; i < 20; ++i) second.Advance();
        coop::epoch::ManagedPin held;
        mgr.Pin(held, Epoch{5});
        second.Pin(other.ctx, Epoch{12});
        // The watermark right after second.Pin is the second Manager's own view and is out of
        // this test's scope; what must hold is that the lookups repair it.
        //
        for (int i = 0; i < 3; ++i)
        {
            mgr.Enter(reader.ctx);
            mgr.Exit(reader.ctx);
            EXPECT_LE(Watermark(driver), Epoch{5}) << "after lookup " << i;
        }
        second.Unpin(other.ctx);
        mgr.Unpin(held);
        reader.Release(driver); other.Release(driver);
    });
}

// Same, with the second Manager's scan running inside the own Manager's open traversal and
// pinning a managed pin of its own.
//
TEST(EpochWatermarkTest, SecondManagerManagedPinDuringTraversalDoesNotHideOwnManagedPin)
{
    RunWithEpoch([](coop::Context* driver, coop::epoch::Manager& mgr)
    {
        for (int i = 0; i < 20; ++i) mgr.Advance();
        ParkedContext reader(driver);
        coop::epoch::Manager second(driver->GetCooperator());
        for (int i = 0; i < 20; ++i) second.Advance();
        coop::epoch::ManagedPin m1, m2;
        mgr.Pin(m1, Epoch{5});
        mgr.Enter(reader.ctx);
        coop::epoch::SetManager(&second);
        second.Pin(m2, Epoch{9});
        coop::epoch::SetManager(&mgr);
        mgr.Exit(reader.ctx);
        EXPECT_LE(Watermark(driver), Epoch{5});
        coop::epoch::SetManager(&second);
        second.Unpin(m2);
        coop::epoch::SetManager(&mgr);
        mgr.Unpin(m1);
        reader.Release(driver);
    });
}

// The other direction: the second Manager holds the managed pin, the own Manager's scan stores a
// word that omits it, and a lookup through the second Manager must scan its own list rather than
// restore that word.
//
TEST(EpochWatermarkTest, OwnManagerScanDoesNotHideSecondManagedPinFromSecondLookups)
{
    RunWithEpoch([](coop::Context* driver, coop::epoch::Manager& mgr)
    {
        for (int i = 0; i < 20; ++i) mgr.Advance();
        ParkedContext reader(driver), other(driver);
        coop::epoch::Manager second(driver->GetCooperator());
        for (int i = 0; i < 20; ++i) second.Advance();
        coop::epoch::ManagedPin held;
        coop::epoch::SetManager(&second);
        second.Pin(held, Epoch{5});
        coop::epoch::SetManager(&mgr);
        mgr.Pin(other.ctx, Epoch{12});
        second.Enter(reader.ctx);
        second.Exit(reader.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{5});
        coop::epoch::SetManager(&second);
        second.Unpin(held);
        coop::epoch::SetManager(&mgr);
        mgr.Unpin(other.ctx);
        reader.Release(driver); other.Release(driver);
    });
}

namespace coop
{

struct EpochWatermarkTestAccess
{
    static epoch::ApplicationPinHeap& ApplicationPins(Cooperator* co)
    {
        return co->m_applicationPins;
    }

    static size_t ActiveTraversalPins(Cooperator const* co)
    {
        return co->m_activeTraversalPins;
    }

    static bool ValidateHeap(Cooperator const* co)
    {
        return co->m_applicationPins.Validate();
    }
};

} // end namespace coop

// The fast path is taken for the cooperator's own Manager and not for any other. A pin inserted
// directly into the cooperator's ApplicationPinHeap (which the contract forbids; only Manager::Pin
// may add a pin) is invisible to an Exit that restores m_epochExact and visible to one that
// recomputes, so the published value says which of the two ran. This also guards the fast path
// against being silently dead, which no other case can see.
//
TEST(EpochWatermarkTest, ExitRestoresOnlyThroughOwnManager)
{
    RunWithEpoch([](coop::Context* driver, coop::epoch::Manager& mgr)
    {
        ParkedContext reader(driver), other(driver);
        coop::epoch::Manager second(driver->GetCooperator());
        mgr.Pin(other.ctx, Epoch{1});
        mgr.Unpin(other.ctx);   // an own-Manager evaluation: m_epochExact is Alive()
        coop::EpochWatermarkTestAccess::ApplicationPins(driver->GetCooperator())
            .Insert(&other.ctx->m_epochState, Epoch{9});
        for (int i = 0; i < 3; ++i)   // the word survives its own restores
        {
            mgr.Enter(reader.ctx);
            mgr.Exit(reader.ctx);
            EXPECT_EQ(Watermark(driver), Epoch::Alive())
                << "own Manager recomputed in round " << i;
        }
        second.Enter(reader.ctx);
        second.Exit(reader.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{9}) << "second Manager restored the word";
        mgr.Enter(reader.ctx);
        mgr.Exit(reader.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{9})
            << "the second Manager's recomputation left a word behind";
        coop::EpochWatermarkTestAccess::ApplicationPins(driver->GetCooperator())
            .Remove(&other.ctx->m_epochState);
        reader.Release(driver); other.Release(driver);
    });
}

// Pin and unpin across many contexts in ascending, descending, duplicate-epoch, and randomized
// orders while 1,024 idle unpinned contexts sit parked on the cooperator. Verifies the published
// watermark, SafeEpoch(), SnapshotPins(), and pairing-heap structural invariants at every step.
//
TEST(EpochWatermarkTest, ApplicationPinHeapOrdersWith1024ParkedContexts)
{
    RunWithEpoch([](coop::Context* driver, coop::epoch::Manager& mgr)
    {
        constexpr size_t kParkedCount = 1024;
        constexpr size_t kActivePool = 32;
        for (int i = 0; i < 250; ++i) mgr.Advance();

        auto* co = driver->GetCooperator();
        coop::Signal releaseAll(driver);
        std::vector<coop::Context*> parked(kParkedCount, nullptr);
        size_t exitedCount = 0;

        coop::SpawnConfiguration smallStack{.stackSize = 4096};
        for (size_t i = 0; i < kParkedCount; ++i)
        {
            ASSERT_TRUE(co->Spawn(smallStack, [&, i](coop::Context* self)
            {
                parked[i] = self;
                releaseAll.Wait(self);
                ++exitedCount;
            }));
        }

        std::vector<coop::Context*> pool(kActivePool);
        for (size_t i = 0; i < kActivePool; ++i)
        {
            pool[i] = parked[i * (kParkedCount / kActivePool)];
            ASSERT_NE(pool[i], nullptr);
        }

        std::vector<uint64_t> activeEpoch(kActivePool, 0);
        auto checkInvariants = [&](char const* phase)
        {
            uint64_t expectedMin = UINT64_MAX;
            size_t expectedCount = 0;
            for (uint64_t e : activeEpoch)
            {
                if (e != 0)
                {
                    ++expectedCount;
                    expectedMin = std::min(expectedMin, e);
                }
            }
            Epoch const want{expectedMin};
            EXPECT_TRUE(coop::EpochWatermarkTestAccess::ValidateHeap(co)) << phase;
            EXPECT_EQ(Watermark(driver), want) << phase;
            EXPECT_EQ(mgr.SafeEpoch(), want) << phase;
            auto const snap = mgr.SnapshotPins();
            EXPECT_EQ(snap.traversalPins, 0u) << phase;
            EXPECT_EQ(snap.oldestTraversal, Epoch::Alive()) << phase;
            EXPECT_EQ(snap.applicationPins, expectedCount) << phase;
            EXPECT_EQ(snap.oldestApplication, want) << phase;
        };

        checkInvariants("initial");

        // 1. Ascending pin order, then interleaved middle/root/tail unpins.
        //
        for (size_t i = 0; i < kActivePool; ++i)
        {
            uint64_t const ep = 10 + i * 5;
            activeEpoch[i] = ep;
            mgr.Pin(pool[i], Epoch{ep});
            checkInvariants("ascending-pin");
        }
        static constexpr size_t kInterleavedOrder[kActivePool] = {
            15, 0, 31, 7, 1, 2, 24, 8, 16, 3, 19, 4, 28, 11, 5, 6,
            22, 9, 10, 29, 12, 13, 27, 14, 17, 18, 30, 20, 21, 23, 25, 26
        };
        for (size_t idx : kInterleavedOrder)
        {
            activeEpoch[idx] = 0;
            mgr.Unpin(pool[idx]);
            checkInvariants("ascending-unpin");
        }

        // 2. Descending pin order (each pin becomes the new root), then reverse removal.
        //
        for (size_t i = 0; i < kActivePool; ++i)
        {
            uint64_t const ep = 200 - i * 4;
            activeEpoch[i] = ep;
            mgr.Pin(pool[i], Epoch{ep});
            checkInvariants("descending-pin");
        }
        for (size_t i = kActivePool; i-- > 0;)
        {
            activeEpoch[i] = 0;
            mgr.Unpin(pool[i]);
            checkInvariants("descending-unpin");
        }

        // 3. Duplicate epochs (multiple contexts sharing each epoch tier).
        //
        static constexpr uint64_t kTiers[4] = {25, 40, 25, 60};
        for (size_t i = 0; i < kActivePool; ++i)
        {
            uint64_t const ep = kTiers[i % 4];
            activeEpoch[i] = ep;
            mgr.Pin(pool[i], Epoch{ep});
            checkInvariants("duplicate-pin");
        }
        // Remove every Epoch{25} pin one by one; watermark must hold at 25 until the last leaves.
        //
        for (size_t i = 0; i < kActivePool; ++i)
        {
            if (activeEpoch[i] == 25)
            {
                activeEpoch[i] = 0;
                mgr.Unpin(pool[i]);
                checkInvariants("duplicate-unpin-25");
            }
        }
        EXPECT_EQ(Watermark(driver), Epoch{40});
        for (size_t i = 0; i < kActivePool; ++i)
        {
            if (activeEpoch[i] != 0)
            {
                activeEpoch[i] = 0;
                mgr.Unpin(pool[i]);
                checkInvariants("duplicate-unpin-rest");
            }
        }

        // 4. Deterministic pseudo-random non-monotonic churn with duplicates.
        //
        std::mt19937_64 rng(0x5eed'1024ULL);
        for (size_t step = 0; step < 2000; ++step)
        {
            size_t const idx = static_cast<size_t>(rng() % kActivePool);
            if (activeEpoch[idx] == 0)
            {
                // Small domain [1..16] forces frequent ties at the minimum.
                //
                uint64_t const ep = 1 + (rng() % 16);
                activeEpoch[idx] = ep;
                mgr.Pin(pool[idx], Epoch{ep});
            }
            else
            {
                activeEpoch[idx] = 0;
                mgr.Unpin(pool[idx]);
            }
            checkInvariants("random-churn");
        }

        for (size_t i = 0; i < kActivePool; ++i)
        {
            if (activeEpoch[i] != 0)
            {
                activeEpoch[i] = 0;
                mgr.Unpin(pool[i]);
            }
        }
        checkInvariants("drained");

        releaseAll.Notify(driver, false);
        while (exitedCount < kParkedCount)
        {
            driver->Yield(true);
        }
        driver->Yield(true);
    });
}

// Overlapping traversals combined with application pins, managed pins, and a secondary Manager.
//
TEST(EpochWatermarkTest, OverlappingTraversalsWithApplicationPinsAndSecondManager)
{
    RunWithEpoch([](coop::Context* driver, coop::epoch::Manager& mgr)
    {
        for (int i = 0; i < 30; ++i) mgr.Advance();
        ParkedContext c1(driver), c2(driver), appA(driver), appB(driver);

        // Overlapping traversals while application pins change underneath.
        //
        mgr.Pin(appA.ctx, Epoch{20});
        mgr.Pin(appB.ctx, Epoch{11});
        EXPECT_EQ(Watermark(driver), Epoch{11});

        mgr.Enter(c1.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{1});
        auto snap = mgr.SnapshotPins();
        EXPECT_EQ(snap.traversalPins, 1u);
        EXPECT_EQ(snap.oldestTraversal, Epoch{1});
        EXPECT_EQ(snap.applicationPins, 2u);
        EXPECT_EQ(snap.oldestApplication, Epoch{11});

        mgr.Enter(c2.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{1});
        snap = mgr.SnapshotPins();
        EXPECT_EQ(snap.traversalPins, 2u);
        EXPECT_EQ(snap.oldestTraversal, Epoch{1});

        // First traversal exits while c2 remains open: watermark must stay at 1.
        //
        mgr.Exit(c1.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{1});
        EXPECT_EQ(mgr.SnapshotPins().traversalPins, 1u);

        // Remove the Epoch{11} pin while c2 is still traversing; final Exit must land on 20.
        //
        mgr.Unpin(appB.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{1});
        mgr.Exit(c2.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{20});
        EXPECT_EQ(mgr.SnapshotPins().traversalPins, 0u);
        EXPECT_EQ(mgr.SnapshotPins().oldestTraversal, Epoch::Alive());

        // Cross-Manager overlapping traversals with a managed pin on each Manager.
        //
        coop::epoch::Manager second(driver->GetCooperator());
        for (int i = 0; i < 30; ++i) second.Advance();
        coop::epoch::ManagedPin ownManaged, secondManaged;
        mgr.Pin(ownManaged, Epoch{8});
        coop::epoch::SetManager(&second);
        second.Pin(secondManaged, Epoch{14});
        coop::epoch::SetManager(&mgr);

        mgr.Enter(c1.ctx);
        second.Enter(c2.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{1});
        EXPECT_EQ(mgr.SnapshotPins().traversalPins, 2u);
        EXPECT_EQ(second.SnapshotPins().traversalPins, 2u);

        // Exit c1 via second and c2 via own Manager: own Manager must publish min(20, 8) = 8.
        //
        second.Exit(c1.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{1});
        mgr.Exit(c2.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{8});

        // Now reverse the exit order so second finishes last: second publishes min(20, 14) = 14,
        // and a subsequent lookup on own Manager repairs back to 8.
        //
        mgr.Enter(c1.ctx);
        second.Enter(c2.ctx);
        mgr.Exit(c1.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{1});
        second.Exit(c2.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{14});

        mgr.Enter(c1.ctx);
        mgr.Exit(c1.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{8});

        coop::epoch::SetManager(&second);
        second.Unpin(secondManaged);
        coop::epoch::SetManager(&mgr);
        mgr.Unpin(ownManaged);
        mgr.Unpin(appA.ctx);
        EXPECT_EQ(Watermark(driver), Epoch::Alive());

        c1.Release(driver);
        c2.Release(driver);
        appA.Release(driver);
        appB.Release(driver);
    });
}

// Contexts dying while holding application pins (minimum, duplicate-minimum, and non-minimum)
// while other contexts remain pinned. Destruction must unlink the dying context from the
// pairing heap immediately without dangling pointers, leave the published watermark stale-low,
// and allow the next publication to heal to the exact remaining minimum.
//
TEST(EpochWatermarkTest, ContextDiedHoldingApplicationPinWhileOtherPinsRemain)
{
    RunWithEpoch([](coop::Context* driver, coop::epoch::Manager& mgr)
    {
        for (int i = 0; i < 30; ++i) mgr.Advance();
        auto* co = driver->GetCooperator();

        ParkedContext doomedMin(driver);
        ParkedContext doomedDup(driver);
        ParkedContext survivorDup(driver);
        ParkedContext doomedHigh(driver);
        ParkedContext reader(driver);

        mgr.Pin(doomedMin.ctx, Epoch{5});
        mgr.Pin(doomedDup.ctx, Epoch{12});
        mgr.Pin(survivorDup.ctx, Epoch{12});
        mgr.Pin(doomedHigh.ctx, Epoch{25});
        EXPECT_EQ(Watermark(driver), Epoch{5});
        EXPECT_TRUE(coop::EpochWatermarkTestAccess::ValidateHeap(co));

        // 1. Minimum holder dies: watermark stays stale-low at 5, heap immediately reflects 12.
        //
        doomedMin.Release(driver);
        EXPECT_TRUE(coop::EpochWatermarkTestAccess::ValidateHeap(co));
        EXPECT_EQ(Watermark(driver), Epoch{5});
        auto snap = mgr.SnapshotPins();
        EXPECT_EQ(snap.applicationPins, 3u);
        EXPECT_EQ(snap.oldestApplication, Epoch{12});

        // A traversal heals the published watermark to 12 (not Alive()).
        //
        mgr.Enter(reader.ctx);
        mgr.Exit(reader.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{12});

        // 2. One of two duplicate-minimum holders dies: minimum remains 12.
        //
        doomedDup.Release(driver);
        EXPECT_TRUE(coop::EpochWatermarkTestAccess::ValidateHeap(co));
        snap = mgr.SnapshotPins();
        EXPECT_EQ(snap.applicationPins, 2u);
        EXPECT_EQ(snap.oldestApplication, Epoch{12});
        mgr.Enter(reader.ctx);
        mgr.Exit(reader.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{12});

        // 3. Non-minimum holder dies while survivorDup still holds 12.
        //
        doomedHigh.Release(driver);
        EXPECT_TRUE(coop::EpochWatermarkTestAccess::ValidateHeap(co));
        snap = mgr.SnapshotPins();
        EXPECT_EQ(snap.applicationPins, 1u);
        EXPECT_EQ(snap.oldestApplication, Epoch{12});
        mgr.Enter(reader.ctx);
        mgr.Exit(reader.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{12});

        // 4. Survivor unpins normally: watermark reaches Alive().
        //
        mgr.Unpin(survivorDup.ctx);
        EXPECT_TRUE(coop::EpochWatermarkTestAccess::ValidateHeap(co));
        EXPECT_EQ(Watermark(driver), Epoch::Alive());
        snap = mgr.SnapshotPins();
        EXPECT_EQ(snap.applicationPins, 0u);
        EXPECT_EQ(snap.oldestApplication, Epoch::Alive());

        survivorDup.Release(driver);
        reader.Release(driver);
    });
}

// ---- Entry handshake ----
//
// Enter publishes the traversal pin, fences, and only then lets the caller load a structure
// pointer; SafeEpoch fences after the caller's unlink and before it reads the watermark. With
// both fences, a reader that still loads the old pointer must be seen by the reclaimer. Without
// the reader's fence (or with the pin published after it) both sides can miss each other: a
// store-buffering race that x86 shows when two threads start a round together.
// This test is probabilistic by construction: with either half missing it fails with
// overwhelming probability within a second on a multi-core host (it cannot fail when both
// halves are present). It needs two CPUs running together and is skipped unless asked for.
//
TEST(EpochWatermarkTest, EntryHandshakeSeenByConcurrentReclaimer)
{
    // Manual only: the two threads spin on a barrier and need two CPUs running at once; confined
    // to one CPU the test does not finish. It takes about 0.3 s on a many-core host (2 s under
    // TSan), and the executor cannot see either fence being removed, so it is not a default case.
    // Run it with COOP_EPOCH_HANDSHAKE_STRESS=1 on a host with at least four CPUs.
    //
    if (!getenv("COOP_EPOCH_HANDSHAKE_STRESS"))
        GTEST_SKIP() << "manual: set COOP_EPOCH_HANDSHAKE_STRESS=1 (needs >= 4 CPUs)";
    if (std::thread::hardware_concurrency() < 4)
        GTEST_SKIP() << "needs at least four CPUs";
    constexpr int kRounds = 2'000'000;
    std::atomic<int> arrived{0};
    std::atomic<int> unlinked{0};
    std::atomic<int> reclaimerRead{0};
    std::vector<uint8_t> readerSawOld(kRounds, 0), reclaimerSawPin(kRounds, 0);
    std::atomic<int> finished{0};

    // Both sides leave the barrier together, then wait a short, differing, pseudo-random
    // time so that over many rounds their critical sequences overlap at every offset.
    //
    auto barrier = [&](int round, uint64_t& rng)
    {
        int const target = 2 * (round + 1);
        arrived.fetch_add(1, std::memory_order_acq_rel);
        while (arrived.load(std::memory_order_acquire) < target) {}
        rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
        for (volatile uint32_t spin = static_cast<uint32_t>(rng >> 58); spin; spin = spin - 1) {}
    };

    {
        coop::Cooperator coopR, coopW;
        coop::Thread threadR(&coopR), threadW(&coopW);
        coopR.Submit([&](coop::Context* ctx)
        {
            auto& mgr = *coop::epoch::GetManager();
            uint64_t rng = 1;
            for (int round = 0; round < kRounds; ++round)
            {
                // Hold the pointer's line shared, as a long-running reader would, so the
                // reclaimer's store reaches this core late.
                //
                (void)unlinked.load(std::memory_order_relaxed);
                barrier(round, rng);
                mgr.Enter(ctx);
                readerSawOld[round] = unlinked.load(std::memory_order_relaxed) <= round;
                // The pin must still be held when the reclaimer looks, as it would be by a
                // reader that is still using what it loaded.
                //
                while (reclaimerRead.load(std::memory_order_acquire) <= round) {}
                mgr.Exit(ctx);
            }
            finished.fetch_add(1);
            ctx->GetCooperator()->Shutdown();
        });
        coopW.Submit([&](coop::Context* ctx)
        {
            uint64_t rng = 2;
            for (int round = 0; round < kRounds; ++round)
            {
                // Hold the watermark's line shared, as SafeEpoch's earlier scans would, so the
                // reader's publication reaches this core late.
                //
                (void)coopR.GetEpochWatermark();
                barrier(round, rng);
                unlinked.store(round + 1, std::memory_order_release);
                // SafeEpoch's own fence followed by its read of this one watermark. Going through
                // SafeEpoch itself walks the registry under a lock, which delays the read past
                // the window in which the race can be seen.
                //
                std::atomic_thread_fence(std::memory_order_seq_cst);
                reclaimerSawPin[round] = coopR.GetEpochWatermark() <= Epoch{1};
                reclaimerRead.store(round + 1, std::memory_order_release);
            }
            finished.fetch_add(1);
            ctx->GetCooperator()->Shutdown();
        });
    }

    EXPECT_EQ(finished.load(), 2);
    int missed = 0;
    for (int i = 0; i < kRounds; ++i)
        if (readerSawOld[i] && !reclaimerSawPin[i]) ++missed;
    EXPECT_EQ(missed, 0) << "reader loaded the old pointer while the reclaimer missed its pin";
}

// ---- Monotone AdvancePin, witness short-circuit, and lock-free watermark table ----

TEST(EpochTest, AdvancePinMonotonicSingleAndMultiContext)
{
    RunWithEpoch([](coop::Context* driver, coop::epoch::Manager& mgr)
    {
        for (int i = 0; i < 60; ++i) mgr.Advance();
        auto* co = driver->GetCooperator();
        std::atomic<Epoch> external{Epoch::Alive()};
        mgr.SetExternalWatermark(&external);

        // 1. Sole pin fast path (K == 1, no children) + idempotent same-epoch no-op.
        //
        mgr.Pin(driver, Epoch{5});
        EXPECT_EQ(Watermark(driver), Epoch{5});
        EXPECT_EQ(external.load(std::memory_order_acquire), Epoch{5});
        EXPECT_TRUE(coop::EpochWatermarkTestAccess::ValidateHeap(co));

        bool r5 = false, r12 = false, r20 = false;
        TestEntry e5, e12, e20;
        e5.Init(&r5);
        e12.Init(&r12);
        e20.Init(&r20);
        // Stamp entries at epochs 5, 12, and 20 via a helper Manager or direct progression:
        // create a dedicated retirement sequence on a second cooperator-local Manager.
        //
        coop::epoch::Manager writerMgr(co);
        coop::epoch::SetManager(&writerMgr);
        while (writerMgr.Current() < Epoch{5}) writerMgr.Advance();
        writerMgr.Retire(&e5);
        while (writerMgr.Current() < Epoch{12}) writerMgr.Advance();
        writerMgr.Retire(&e12);
        while (writerMgr.Current() < Epoch{20}) writerMgr.Advance();
        writerMgr.Retire(&e20);
        while (writerMgr.Current() < mgr.Current()) writerMgr.Advance();
        coop::epoch::SetManager(&mgr);

        mgr.AdvancePin(driver, Epoch{5});  // no-op
        EXPECT_EQ(Watermark(driver), Epoch{5});

        coop::epoch::SetManager(&writerMgr);
        EXPECT_EQ(writerMgr.Reclaim(), 0u);
        coop::epoch::SetManager(&mgr);
        EXPECT_FALSE(r5);

        mgr.AdvancePin(driver, Epoch{12});
        EXPECT_EQ(Watermark(driver), Epoch{12});
        EXPECT_EQ(external.load(std::memory_order_acquire), Epoch{12});
        EXPECT_TRUE(coop::EpochWatermarkTestAccess::ValidateHeap(co));

        // Ensure Guard Exit restores the advanced pin (12), not the stale pre-advance pin (5).
        //
        {
            coop::epoch::Guard guard(mgr, driver);
            EXPECT_EQ(Watermark(driver), Epoch{1});
        }
        EXPECT_EQ(Watermark(driver), Epoch{12});

        // e5 (retiredAt=5 < 12) is now reclaimable; e12 (retiredAt=12) and e20 stay protected.
        //
        coop::epoch::SetManager(&writerMgr);
        EXPECT_EQ(writerMgr.Reclaim(), 1u);
        coop::epoch::SetManager(&mgr);
        EXPECT_TRUE(r5);
        EXPECT_FALSE(r12);
        EXPECT_FALSE(r20);

        // 2. Multi-context heap: advance root past children, advance non-root internal nodes,
        // and advance leaf nodes while checking heap order and minimum watermark at every step.
        //
        ParkedContext pA(driver), pB(driver), pC(driver), pD(driver);
        mgr.Pin(pA.ctx, Epoch{8});
        mgr.Pin(pB.ctx, Epoch{15});
        mgr.Pin(pC.ctx, Epoch{10});
        mgr.Pin(pD.ctx, Epoch{18});
        EXPECT_TRUE(coop::EpochWatermarkTestAccess::ValidateHeap(co));
        EXPECT_EQ(Watermark(driver), Epoch{8});

        // Advance current root (pA: 8 -> 25); minimum moves to pC (10).
        //
        mgr.AdvancePin(pA.ctx, Epoch{25});
        EXPECT_TRUE(coop::EpochWatermarkTestAccess::ValidateHeap(co));
        EXPECT_EQ(Watermark(driver), Epoch{10});

        // Advance pC (10 -> 14); driver (12) becomes the new root.
        //
        mgr.AdvancePin(pC.ctx, Epoch{14});
        EXPECT_TRUE(coop::EpochWatermarkTestAccess::ValidateHeap(co));
        EXPECT_EQ(Watermark(driver), Epoch{12});

        // Advance non-root nodes pC (14 -> 30) and pB (15 -> 35) while a Guard is open so
        // Exit must recompute and land on driver (12), then advance driver (12 -> 20).
        //
        mgr.Enter(pD.ctx);
        mgr.AdvancePin(pC.ctx, Epoch{30});
        mgr.AdvancePin(pB.ctx, Epoch{35});
        EXPECT_TRUE(coop::EpochWatermarkTestAccess::ValidateHeap(co));
        EXPECT_EQ(Watermark(driver), Epoch{1});
        mgr.Exit(pD.ctx);
        EXPECT_EQ(Watermark(driver), Epoch{12});

        mgr.AdvancePin(driver, Epoch{20});
        mgr.AdvancePin(pD.ctx, Epoch{22});
        EXPECT_TRUE(coop::EpochWatermarkTestAccess::ValidateHeap(co));
        EXPECT_EQ(Watermark(driver), Epoch{20});

        // e12 (retiredAt=12 < 20) reclaims; e20 (retiredAt=20) remains protected.
        //
        coop::epoch::SetManager(&writerMgr);
        EXPECT_EQ(writerMgr.Reclaim(), 1u);
        coop::epoch::SetManager(&mgr);
        EXPECT_TRUE(r12);
        EXPECT_FALSE(r20);

        // 3. ManagedPin::Advance and Manager::AdvancePin(ManagedPin&, Epoch).
        //
        coop::epoch::ManagedPin managed;
        mgr.Pin(managed, Epoch{16});
        EXPECT_EQ(Watermark(driver), Epoch{16});
        managed.Advance(Epoch{19});
        EXPECT_EQ(managed.PinnedEpoch(), Epoch{19});
        EXPECT_EQ(Watermark(driver), Epoch{19});
        mgr.AdvancePin(managed, Epoch{40});
        EXPECT_EQ(Watermark(driver), Epoch{20});

        // Advance driver past 20 -> minimum becomes pD (22), unlocking e20.
        //
        mgr.AdvancePin(driver, Epoch{28});
        EXPECT_TRUE(coop::EpochWatermarkTestAccess::ValidateHeap(co));
        EXPECT_EQ(Watermark(driver), Epoch{22});
        EXPECT_EQ(external.load(std::memory_order_acquire), Epoch{22});

        coop::epoch::SetManager(&writerMgr);
        EXPECT_EQ(writerMgr.Reclaim(), 1u);
        coop::epoch::SetManager(&mgr);
        EXPECT_TRUE(r20);

        mgr.Unpin(managed);
        mgr.Unpin(driver);
        mgr.Unpin(pA.ctx);
        mgr.Unpin(pB.ctx);
        mgr.Unpin(pC.ctx);
        mgr.Unpin(pD.ctx);
        EXPECT_TRUE(coop::EpochWatermarkTestAccess::ValidateHeap(co));
        EXPECT_EQ(Watermark(driver), Epoch::Alive());
        mgr.SetExternalWatermark(nullptr);

        pA.Release(driver);
        pB.Release(driver);
        pC.Release(driver);
        pD.Release(driver);
    });
}

TEST(EpochTest, ReclaimEmptyAndWitnessBlockerShortCircuit)
{
    std::binary_semaphore readyB{0}, readyC{0};
    std::binary_semaphore stepB1{0}, doneB1{0};
    std::binary_semaphore stepC1{0}, doneC1{0};
    std::binary_semaphore stepC2{0}, doneC2{0};

    coop::Cooperator coopA, coopB, coopC;
    coop::Thread threadA(&coopA), threadB(&coopB), threadC(&coopC);

    // Cooperator B pins at Epoch{1}, blocking A's oldest retirement first.
    //
    coopB.Submit([&](coop::Context* ctx)
    {
        auto& mgrB = *coop::epoch::GetManager();
        for (int i = 0; i < 20; ++i) mgrB.Advance();
        mgrB.Pin(ctx, Epoch{1});
        readyB.release();

        stepB1.acquire();
        mgrB.Unpin(ctx);
        doneB1.release();

        ctx->GetCooperator()->Shutdown();
    });

    // Cooperator C pins at Epoch{2}, becoming the second witness blocker after B unpins, then
    // monotonically advances to Epoch{3} via AdvancePin before finally unpinning.
    //
    coopC.Submit([&](coop::Context* ctx)
    {
        auto& mgrC = *coop::epoch::GetManager();
        for (int i = 0; i < 20; ++i) mgrC.Advance();
        mgrC.Pin(ctx, Epoch{2});
        readyC.release();

        stepC1.acquire();
        mgrC.AdvancePin(ctx, Epoch{3});
        doneC1.release();

        stepC2.acquire();
        mgrC.Unpin(ctx);
        doneC2.release();

        ctx->GetCooperator()->Shutdown();
    });

    coopA.Submit([&](coop::Context* ctx)
    {
        auto& mgrA = *coop::epoch::GetManager();

        // Empty retire queue fast-returns 0 without touching watermarks.
        //
        for (int i = 0; i < 8; ++i)
        {
            EXPECT_EQ(mgrA.Reclaim(), 0u);
        }

        readyB.acquire();
        readyC.acquire();

        bool r1 = false, r2 = false, r3 = false;
        TestEntry e1, e2, e3;
        e1.Init(&r1);
        e2.Init(&r2);
        e3.Init(&r3);

        mgrA.Retire(&e1);  // retiredAt = 1
        mgrA.Advance();    // 2
        mgrA.Retire(&e2);  // retiredAt = 2
        mgrA.Advance();    // 3
        mgrA.Retire(&e3);  // retiredAt = 3
        mgrA.Advance();    // 4

        // First Reclaim scans and caches B (pinned at 1) as the witness blocker; repeated polls
        // short-circuit on B's witness slot and continue returning 0.
        //
        for (int poll = 0; poll < 16; ++poll)
        {
            EXPECT_EQ(mgrA.Reclaim(), 0u);
        }
        EXPECT_FALSE(r1);

        // Unpin B -> A notices B's witness slot cleared to Alive(), scans all slots, discovers C
        // pinned at 2, reclaims e1 (1 < 2), and caches C as the new witness blocker for e2 (2).
        //
        stepB1.release();
        doneB1.acquire();
        EXPECT_EQ(mgrA.Reclaim(), 1u);
        EXPECT_TRUE(r1);
        EXPECT_FALSE(r2);
        EXPECT_FALSE(r3);

        for (int poll = 0; poll < 16; ++poll)
        {
            EXPECT_EQ(mgrA.Reclaim(), 0u);
        }

        // C advances pin monotonically 2 -> 3: e2 reclaims, e3 remains blocked on C's witness.
        //
        stepC1.release();
        doneC1.acquire();
        EXPECT_EQ(mgrA.Reclaim(), 1u);
        EXPECT_TRUE(r2);
        EXPECT_FALSE(r3);
        EXPECT_EQ(mgrA.Reclaim(), 0u);

        // C unpins -> e3 reclaims, leaving queue empty again.
        //
        stepC2.release();
        doneC2.acquire();
        EXPECT_EQ(mgrA.Reclaim(), 1u);
        EXPECT_TRUE(r3);
        EXPECT_EQ(mgrA.PendingCount(), 0u);
        EXPECT_EQ(mgrA.Reclaim(), 0u);

        ctx->GetCooperator()->Shutdown();
    });
}

TEST(EpochWatermarkTest, RandomizedWithAdvancePinMatchesIndependentMinimum)
{
    RunWithEpoch([](coop::Context* driver, coop::epoch::Manager& mgr)
    {
        constexpr size_t kOperations = 300'000;
        constexpr size_t kMaxContexts = 12;
        constexpr size_t kManaged = 6;
        auto* co = driver->GetCooperator();
        for (int i = 0; i < 40; ++i) mgr.Advance();

        struct Slot
        {
            std::unique_ptr<ParkedContext> parked;
            coop::Context* ctx;
            bool traversal{false};
            uint64_t app{0};
        };
        std::vector<Slot> slots;
        for (int i = 0; i < 6; ++i)
        {
            auto p = std::make_unique<ParkedContext>(driver);
            coop::Context* c = p->ctx;
            slots.push_back({std::move(p), c});
        }

        coop::epoch::ManagedPin managed[kManaged];
        uint64_t managedEpoch[kManaged]{};
        std::atomic<Epoch> external{Epoch::Alive()};
        mgr.SetExternalWatermark(&external);
        bool stale = false;

        auto expected = [&]() -> Epoch
        {
            uint64_t m = UINT64_MAX;
            for (auto const& s : slots)
            {
                if (s.traversal) m = std::min<uint64_t>(m, 1);
                if (s.app) m = std::min(m, s.app);
            }
            for (auto e : managedEpoch)
            {
                if (e) m = std::min(m, e);
            }
            return Epoch{m};
        };

        std::mt19937_64 rng(0x5eed'ad7aULL);
        auto pick = [&](size_t n) { return static_cast<size_t>(rng() % n); };

        for (size_t op = 0; op < kOperations; ++op)
        {
            bool published = true;
            switch (pick(16))
            {
            case 0: case 1:  // Enter
            {
                auto& s = slots[pick(slots.size())];
                if (s.traversal) { published = false; break; }
                s.traversal = true;
                mgr.Enter(s.ctx);
                break;
            }
            case 2: case 3:  // Exit
            {
                auto& s = slots[pick(slots.size())];
                if (!s.traversal) { published = false; break; }
                s.traversal = false;
                mgr.Exit(s.ctx);
                break;
            }
            case 4: case 5: case 6:  // Pin
            {
                auto& s = slots[pick(slots.size())];
                if (s.app) { published = false; break; }
                s.app = 1 + pick(mgr.Current().Value());
                mgr.Pin(s.ctx, Epoch{s.app});
                break;
            }
            case 7: case 8: case 9: case 10:  // AdvancePin on context
            {
                auto& s = slots[pick(slots.size())];
                if (!s.app) { published = false; break; }
                uint64_t const cur = mgr.Current().Value();
                uint64_t const span = cur - s.app;
                uint64_t const newer = s.app + (span ? pick(span + 1) : 0);
                if (newer == s.app)
                {
                    published = false;
                }
                s.app = newer;
                mgr.AdvancePin(s.ctx, Epoch{newer});
                break;
            }
            case 11: case 12:  // Unpin
            {
                auto& s = slots[pick(slots.size())];
                if (!s.app) { published = false; break; }
                s.app = 0;
                mgr.Unpin(s.ctx);
                break;
            }
            case 13:  // ManagedPin Pin / Advance / Unpin
            {
                size_t const i = pick(kManaged);
                if (!managedEpoch[i])
                {
                    managedEpoch[i] = 1 + pick(mgr.Current().Value());
                    mgr.Pin(managed[i], Epoch{managedEpoch[i]});
                }
                else if (pick(3) < 2)
                {
                    uint64_t const cur = mgr.Current().Value();
                    uint64_t const span = cur - managedEpoch[i];
                    uint64_t const newer = managedEpoch[i] + (span ? pick(span + 1) : 0);
                    if (newer == managedEpoch[i])
                    {
                        published = false;
                    }
                    managedEpoch[i] = newer;
                    managed[i].Advance(Epoch{newer});
                }
                else
                {
                    managedEpoch[i] = 0;
                    mgr.Unpin(managed[i]);
                }
                break;
            }
            case 14:  // Context churn
            {
                published = false;
                if (slots.size() < kMaxContexts && pick(2))
                {
                    auto p = std::make_unique<ParkedContext>(driver);
                    coop::Context* c = p->ctx;
                    slots.push_back({std::move(p), c});
                }
                else if (slots.size() > 1)
                {
                    size_t const i = pick(slots.size());
                    if (slots[i].traversal || slots[i].app) stale = true;
                    slots[i].parked->Release(driver);
                    slots.erase(slots.begin() + i);
                }
                break;
            }
            default:  // Advance global counter
                mgr.Advance();
                published = false;
                break;
            }

            if (published) stale = false;
            if ((op & 63) == 0 && !coop::EpochWatermarkTestAccess::ValidateHeap(co))
            {
                ADD_FAILURE() << "op " << op << ": ApplicationPinHeap::Validate failed";
                break;
            }
            Epoch const want = expected();
            Epoch const got = Watermark(driver);
            bool ok = stale ? (got <= want) : (got == want && mgr.SafeEpoch() == want);
            if (ok && !stale)
            {
                ok = external.load(std::memory_order_acquire) == want;
            }
            if (!ok)
            {
                ADD_FAILURE() << "op " << op << ": published " << got.Value()
                              << " external " << external.load().Value()
                              << " expected " << want.Value();
                break;
            }
        }

        for (size_t i = 0; i < kManaged; ++i)
        {
            if (managedEpoch[i]) mgr.Unpin(managed[i]);
        }
        for (auto& s : slots)
        {
            if (s.traversal) mgr.Exit(s.ctx);
            if (s.app) mgr.Unpin(s.ctx);
        }
        EXPECT_TRUE(coop::EpochWatermarkTestAccess::ValidateHeap(co));
        EXPECT_EQ(Watermark(driver), Epoch::Alive());
        mgr.SetExternalWatermark(nullptr);
        for (auto& s : slots)
        {
            s.parked->Release(driver);
        }
    });
}

namespace
{

struct VersionedNode : coop::epoch::RetireEntry
{
    static constexpr uint64_t kLive = 0x5afe'c0de'11fe'beefULL;
    std::atomic<uint64_t> magic{kLive};
    uint64_t              bornAt{1};
};

} // end namespace

// Multi-thread stress test racing fence-free AdvancePin readers against a writer advancing a
// shared epoch, swapping versioned nodes, retiring the displaced node, and reclaiming via the
// lock-free watermark table. Readers pin once at startup and monotonically AdvancePin across
// thousands of snapshots without ever calling Unpin until teardown.
//
TEST(EpochWatermarkTest, ConcurrentAdvancePinNeverFreesProtectedNode)
{
    constexpr int kReaders = 3;
    constexpr int kSwaps = 20'000;

    auto* initial = new VersionedNode;
    initial->bornAt = 1;
    std::atomic<VersionedNode*> currentSlot{initial};
    std::atomic<uint64_t> sharedEpoch{1};
    std::atomic<bool> done{false};
    std::atomic<int> readersPinned{0};
    std::atomic<uint64_t> poisoned{0};
    std::atomic<uint64_t> advances{0};

    {
        coop::Cooperator coopW;
        coop::Thread threadW(&coopW);
        std::vector<std::unique_ptr<coop::Cooperator>> readerCoops;
        std::vector<std::unique_ptr<coop::Thread>> readerThreads;

        for (int r = 0; r < kReaders; ++r)
        {
            readerCoops.push_back(std::make_unique<coop::Cooperator>());
            readerThreads.push_back(std::make_unique<coop::Thread>(readerCoops.back().get()));
            readerCoops.back()->Submit([&](coop::Context* ctx)
            {
                auto& mgr = *coop::epoch::GetManager();
                mgr.Pin(ctx, Epoch{1});
                readersPinned.fetch_add(1, std::memory_order_release);

                uint64_t localAdvances = 0;
                while (!done.load(std::memory_order_acquire))
                {
                    uint64_t const target = sharedEpoch.load(std::memory_order_acquire);
                    while (mgr.Current().Value() < target)
                    {
                        mgr.Advance();
                    }
                    mgr.AdvancePin(ctx, Epoch{target});

                    // Any node observable in currentSlot after sharedEpoch reached target was
                    // either still live at target or installed at >= target, so it cannot be
                    // retired at an epoch < target and must remain valid while pinned at target.
                    //
                    VersionedNode* node = currentSlot.load(std::memory_order_acquire);
                    for (int spin = 0; spin < 128; ++spin)
                    {
                        if (node->magic.load(std::memory_order_relaxed) != VersionedNode::kLive)
                        {
                            poisoned.fetch_add(1, std::memory_order_relaxed);
                            break;
                        }
                    }
                    ++localAdvances;
                    if ((localAdvances & 31) == 0)
                    {
                        ctx->Yield(true);
                    }
                }

                mgr.Unpin(ctx);
                advances.fetch_add(localAdvances, std::memory_order_relaxed);
                ctx->GetCooperator()->Shutdown();
            });
        }

        coopW.Submit([&](coop::Context* ctx)
        {
            auto& mgr = *coop::epoch::GetManager();
            while (readersPinned.load(std::memory_order_acquire) < kReaders)
            {
                ctx->Yield(true);
            }

            auto reclaimFn = [](coop::epoch::RetireEntry* e)
            {
                auto* n = static_cast<VersionedNode*>(e);
                n->magic.store(0xdead'dead'dead'deadULL, std::memory_order_relaxed);
                delete n;
            };

            for (int i = 0; i < kSwaps; ++i)
            {
                uint64_t const nextEp = mgr.Current().Value() + 1;
                auto* fresh = new VersionedNode;
                fresh->bornAt = nextEp;

                // Unlink old during the current epoch, retire it at m_current, then advance
                // m_current and publish the new shared epoch only after the unlink is visible.
                //
                VersionedNode* old = currentSlot.exchange(fresh, std::memory_order_acq_rel);
                old->reclaim = reclaimFn;
                mgr.Retire(old);
                Epoch const advanced = mgr.Advance();
                sharedEpoch.store(advanced.Value(), std::memory_order_release);

                mgr.Reclaim();
                if ((i & 63) == 0)
                {
                    ctx->Yield(true);
                }
            }

            done.store(true, std::memory_order_release);
            for (int spin = 0; mgr.PendingCount() && spin < 1'000'000; ++spin)
            {
                mgr.Reclaim();
                ctx->Yield(true);
            }
            EXPECT_EQ(mgr.PendingCount(), 0u);
            ctx->GetCooperator()->Shutdown();
        });
    }

    delete currentSlot.load(std::memory_order_acquire);
    EXPECT_EQ(poisoned.load(), 0u);
    EXPECT_GT(advances.load(), 0u);
}

// Exercises >64 concurrent cooperators (overflowing the 64-slot root chunk of WatermarkTable
// into a second dynamically linked chunk) followed by >80 dynamic cooperator launch/exit cycles
// reusing vacated slots.
//
TEST(EpochWatermarkTest, WatermarkTableOverflowAndDynamicSlotReuse)
{
    constexpr int kConcurrentPeers = 70;  // + 1 driver = 71 concurrent cooperators (> 64)

    coop::CooperatorConfiguration compactConfig;
    compactConfig.uring.entries = 8;
    compactConfig.uring.registeredSlots = 0;

    coop::Cooperator driverCoop(compactConfig);
    coop::Thread driverThread(&driverCoop);

    std::atomic<int> peersPinned{0};
    std::binary_semaphore releaseOverflowMin{0};
    std::binary_semaphore overflowMinAdvanced{0};
    std::counting_semaphore<128> releaseAllPeers{0};

    std::vector<std::unique_ptr<coop::Cooperator>> peerCoops;
    std::vector<std::unique_ptr<coop::Thread>> peerThreads;
    peerCoops.reserve(kConcurrentPeers);
    peerThreads.reserve(kConcurrentPeers);

    for (int idx = 0; idx < kConcurrentPeers; ++idx)
    {
        peerCoops.push_back(std::make_unique<coop::Cooperator>(compactConfig));
        peerThreads.push_back(std::make_unique<coop::Thread>(peerCoops.back().get()));
        peerCoops.back()->Submit([&, idx](coop::Context* ctx)
        {
            auto& mgr = *coop::epoch::GetManager();
            for (int a = 0; a < 30; ++a) mgr.Advance();

            // Peer 68 lands in the overflow chunk (> slot 63) and holds the global minimum (2);
            // all other peers pin at Epoch{10}.
            //
            bool const isOverflowMin = (idx == kConcurrentPeers - 1);
            mgr.Pin(ctx, isOverflowMin ? Epoch{2} : Epoch{10});
            peersPinned.fetch_add(1, std::memory_order_release);

            if (isOverflowMin)
            {
                releaseOverflowMin.acquire();
                mgr.AdvancePin(ctx, Epoch{15});
                overflowMinAdvanced.release();
            }

            releaseAllPeers.acquire();
            mgr.Unpin(ctx);
            ctx->GetCooperator()->Shutdown();
        });
    }

    std::binary_semaphore phase1Checked{0};
    driverCoop.Submit([&](coop::Context* ctx)
    {
        auto& mgr = *coop::epoch::GetManager();
        for (int a = 0; a < 30; ++a) mgr.Advance();

        while (peersPinned.load(std::memory_order_acquire) < kConcurrentPeers)
        {
            ctx->Yield(true);
        }

        // The minimum pin (Epoch{2}) lives in the overflow chunk; SafeEpoch() must observe it.
        //
        EXPECT_EQ(mgr.SafeEpoch(), Epoch{2});

        // Once the overflow-chunk minimum advances to 15, the remaining 69 peers at 10 govern.
        //
        releaseOverflowMin.release();
        overflowMinAdvanced.acquire();
        EXPECT_EQ(mgr.SafeEpoch(), Epoch{10});

        for (int i = 0; i < kConcurrentPeers; ++i)
        {
            releaseAllPeers.release();
        }
        phase1Checked.release();
    });

    phase1Checked.acquire();
    peerThreads.clear();
    peerCoops.clear();

    // All 70 peers have exited Launch() and released their slots. Sequentially launch and exit
    // 80 more short-lived cooperators (some dying with open pins) to verify vacated slots reset
    // to Alive() on Launch() exit and reuse cleanly without wedging SafeEpoch().
    //
    for (int wave = 0; wave < 80; ++wave)
    {
        coop::Cooperator transient(compactConfig);
        coop::Thread t(&transient);
        transient.Submit([wave](coop::Context* ctx)
        {
            auto& mgr = *coop::epoch::GetManager();
            mgr.Advance();
            mgr.Pin(ctx, Epoch{1});
            if ((wave & 1) == 0)
            {
                mgr.Unpin(ctx);
            }
            // Odd waves deliberately let the context exit while still pinned; Launch() teardown
            // must still reset the global watermark slot to Alive() when the cooperator exits.
            //
            ctx->GetCooperator()->Shutdown();
        });
    }

    std::binary_semaphore finalChecked{0};
    driverCoop.Submit([&](coop::Context* ctx)
    {
        auto& mgr = *coop::epoch::GetManager();
        EXPECT_EQ(mgr.SafeEpoch(), Epoch::Alive());
        finalChecked.release();
        ctx->GetCooperator()->Shutdown();
    });
    finalChecked.acquire();
}

// ---------------------------------------------------------------------------
// Cross-cooperator application-pin set & interval-GC contract tests
// ---------------------------------------------------------------------------

// Basic half-open [birth, death) query semantics, duplicate deduplication across Context and
// ManagedPin, traversal-pin exclusion, and caller-defined numeric domain > Manager::Current().
//
TEST(EpochIntervalPinSetTest, HalfOpenQueriesDeduplicationAndTraversalExclusion)
{
    RunWithEpoch([](coop::Context* driver, coop::epoch::Manager& mgr)
    {
        coop::epoch::PinSet snap;
        mgr.SnapshotAllApplicationPins(snap);
        EXPECT_TRUE(snap.Empty());
        EXPECT_FALSE(snap.Truncated());
        EXPECT_EQ(snap.MinPin(), Epoch::Alive());
        EXPECT_FALSE(snap.AnyIn(Epoch{1}, Epoch{100}));

        // Traversal pins must not appear in PinSet, while still holding SafeEpoch() at Epoch{1}.
        //
        ParkedContext trav(driver), p1(driver), p2(driver);
        mgr.Enter(trav.ctx);
        EXPECT_EQ(mgr.SafeEpoch(), Epoch{1});
        mgr.SnapshotAllApplicationPins(snap);
        EXPECT_TRUE(snap.Empty());
        EXPECT_FALSE(snap.AnyIn(Epoch{1}, Epoch{10}));

        // Pin epochs far above local mgr.Current() (shared caller-defined numeric domain), with
        // duplicate epochs across Context and ManagedPin.
        //
        coop::epoch::ManagedPin m1, m2;
        mgr.Pin(p1.ctx, Epoch{100});
        mgr.Pin(p2.ctx, Epoch{100});  // duplicate context pin
        mgr.Pin(m1, Epoch{100});      // triplicate managed pin
        mgr.Pin(m2, Epoch{500});

        mgr.SnapshotAllApplicationPins(snap);
        EXPECT_FALSE(snap.Truncated());
        ASSERT_EQ(snap.Size(), 2u);
        EXPECT_EQ(snap.Data()[0], Epoch{100});
        EXPECT_EQ(snap.Data()[1], Epoch{500});
        EXPECT_EQ(snap.MinPin(), Epoch{100});

        // Half-open [birth, death) boundary tests around 100 and 500:
        //
        EXPECT_FALSE(snap.AnyIn(Epoch{50}, Epoch{50}));    // empty
        EXPECT_FALSE(snap.AnyIn(Epoch{80}, Epoch{60}));    // degenerate
        EXPECT_FALSE(snap.AnyIn(Epoch{10}, Epoch{100}));   // death == pin (half-open excludes 100)
        EXPECT_TRUE(snap.AnyIn(Epoch{100}, Epoch{101}));   // birth == pin (includes 100)
        EXPECT_FALSE(snap.AnyIn(Epoch{101}, Epoch{500}));  // gap (100, 500) is reclaimable!
        EXPECT_TRUE(snap.AnyIn(Epoch{499}, Epoch{501}));   // straddles 500
        EXPECT_FALSE(snap.AnyIn(Epoch{501}, Epoch{900}));  // above max pin

        // Unpinning two of the three Epoch{100} holders keeps 100 published until the last unpins.
        //
        mgr.Unpin(p1.ctx);
        mgr.Unpin(m1);
        mgr.SnapshotAllApplicationPins(snap);
        ASSERT_EQ(snap.Size(), 2u);
        EXPECT_EQ(snap.Data()[0], Epoch{100});

        mgr.Unpin(p2.ctx);
        mgr.SnapshotAllApplicationPins(snap);
        ASSERT_EQ(snap.Size(), 1u);
        EXPECT_EQ(snap.Data()[0], Epoch{500});
        EXPECT_FALSE(snap.AnyIn(Epoch{100}, Epoch{200}));

        mgr.Unpin(m2);
        mgr.Exit(trav.ctx);
        mgr.SnapshotAllApplicationPins(snap);
        EXPECT_TRUE(snap.Empty());

        trav.Release(driver);
        p1.Release(driver);
        p2.Release(driver);
    });
}

// Exercises >29 and >64 distinct active application pins on a single cooperator (spilling into
// DistinctPinCache's uncached ceiling tail), verifying that:
//   1. Truncation conservatively covers [29th_smallest, inf) and never drops any pin silently,
//   2. Intervals between the 29 smallest pins (e.g. between an ancient snapshot at Epoch{10} and
//      recent OLTP snapshots at Epoch{1000+}) remain open for interval reclamation, and
//   3. Unpinning in arbitrary order triggers zero-alloc heap refill and restores exact non-truncated
//      publication once distinct count drops back to <= 29.
//
TEST(EpochIntervalPinSetTest, SmartTruncationAndZeroAllocRefillBeyond64DistinctPins)
{
    RunWithEpoch([](coop::Context*, coop::epoch::Manager& mgr)
    {
        constexpr size_t kTotalPins = 96;  // > 64 inline cache capacity > 29 publish capacity
        std::vector<coop::epoch::ManagedPin> pins(kTotalPins);

        // Pin 0 holds an ancient snapshot at Epoch{10}; pins 1..95 hold Epoch{1000, 1010, ...}
        // inserted in shuffled order so interior insertion, eviction, and m_ceiling lowering all run.
        //
        std::vector<size_t> order(kTotalPins);
        for (size_t i = 0; i < kTotalPins; ++i)
        {
            order[i] = i;
        }
        std::mt19937 rng(0xC0091234u);
        std::shuffle(order.begin(), order.end(), rng);

        auto epochForIdx = [](size_t idx) -> Epoch
        {
            return idx == 0 ? Epoch{10} : Epoch{1000 + idx * 10};
        };

        for (size_t idx : order)
        {
            mgr.Pin(pins[idx], epochForIdx(idx));
        }

        coop::epoch::PinSet snap = mgr.SnapshotAllApplicationPins();
        EXPECT_TRUE(snap.Truncated());
        // 29th smallest pin: idx 0 is 10, idx 1..28 are 1010..1280, so the 29th smallest is 1280.
        //
        EXPECT_EQ(snap.TruncatedFrom(), Epoch{1280});
        EXPECT_EQ(snap.MinPin(), Epoch{10});

        // Every single active pin must report AnyIn([e, e + 1)) == true (never dropped silently).
        //
        for (size_t i = 0; i < kTotalPins; ++i)
        {
            Epoch const e = epochForIdx(i);
            EXPECT_TRUE(snap.AnyIn(e, e.Next())) << "missed active pin at index " << i;
        }

        // Versions dying in (10, 1010) between the ancient snapshot and recent snapshots remain
        // 100% reclaimable despite overflow truncation at >= 1280!
        //
        EXPECT_FALSE(snap.AnyIn(Epoch{11}, Epoch{1010}));
        EXPECT_FALSE(snap.AnyIn(Epoch{1011}, Epoch{1020}));
        // Versions dying above TruncatedFrom (1280) are conservatively protected.
        //
        EXPECT_TRUE(snap.AnyIn(Epoch{1285}, Epoch{1289}));

        // Unpin the lower 76 pins (0..75), forcing m_distinctApplicationPins to drop below 29 and
        // refill from m_managedPins pairing heap without heap allocation. Remaining: 20 pins (76..95).
        //
        std::vector<size_t> removeOrder;
        for (size_t i = 0; i < 76; ++i)
        {
            removeOrder.push_back(i);
        }
        std::shuffle(removeOrder.begin(), removeOrder.end(), rng);
        for (size_t idx : removeOrder)
        {
            mgr.Unpin(pins[idx]);
        }

        snap = mgr.SnapshotAllApplicationPins();
        EXPECT_FALSE(snap.Truncated());
        ASSERT_EQ(snap.Size(), 20u);
        for (size_t i = 0; i < 20; ++i)
        {
            EXPECT_EQ(snap.Data()[i], epochForIdx(76 + i));
        }

        for (size_t i = 76; i < kTotalPins; ++i)
        {
            mgr.Unpin(pins[i]);
        }
        snap = mgr.SnapshotAllApplicationPins();
        EXPECT_TRUE(snap.Empty());
    });
}

// Regression test for AdvancePin across the >64-distinct-pin refill threshold (both Context and
// ManagedPin overloads, with and without a bound PinFloor) + TryPin/TryAdvancePin rollback +
// immediate PublishedPinSlot cleanup when a pinned Context exits.
//
TEST(EpochIntervalPinSetTest, AdvancePinRefillTryAdmissionAndDyingContextCleanup)
{
    RunWithEpoch([](coop::Context* driver, coop::epoch::Manager& mgr)
    {
        // 1. AdvancePin triggering a >64-distinct-pin refill must not double-count `newer`:
        //    pin 70 distinct epochs (10..700), unpin the 36 lowest (10..360) leaving 28 cached
        //    (370..640) + 6 uncached (650..700), then AdvancePin(370 -> 5000) so Remove(370)
        //    drops cached count to 27 < 29 and triggers refill!
        //
        for (int mode = 0; mode < 2; ++mode)
        {
            coop::epoch::PinFloor floor(Epoch{1});
            if (mode == 1)
            {
                mgr.SetPinFloor(&floor);
            }

            ParkedContext advCtx(driver);
            std::vector<coop::epoch::ManagedPin> pins(69);
            mgr.Pin(advCtx.ctx, Epoch{370});
            for (size_t i = 0; i < 36; ++i)
            {
                mgr.Pin(pins[i], Epoch{(i + 1) * 10});  // 10..360
            }
            for (size_t i = 36; i < 69; ++i)
            {
                mgr.Pin(pins[i], Epoch{(i + 2) * 10});  // 380..700
            }
            for (size_t i = 0; i < 36; ++i)
            {
                mgr.Unpin(pins[i]);
            }

            mgr.AdvancePin(advCtx.ctx, Epoch{5000});
            // Also exercise ManagedPin AdvancePin across a refill boundary.
            //
            mgr.Pin(pins[0], Epoch{5});
            mgr.AdvancePin(pins[0], Epoch{6000});
            mgr.Unpin(pins[0]);

            mgr.Unpin(advCtx.ctx);
            for (size_t i = 36; i < 69; ++i)
            {
                mgr.Unpin(pins[i]);
            }

            coop::epoch::PinSet snap = mgr.SnapshotAllApplicationPins();
            EXPECT_TRUE(snap.Empty()) << "phantom pin leaked in mode " << mode;
            EXPECT_FALSE(snap.Truncated()) << "stale truncation leaked in mode " << mode;
            advCtx.Release(driver);
            mgr.SetPinFloor(nullptr);
        }

        // 2. TryPin and TryAdvancePin reject below-floor epochs cleanly without disturbing an
        //    existing pin on failed TryAdvancePin.
        //
        coop::epoch::PinFloor floor(Epoch{100});
        mgr.SetPinFloor(&floor);
        ParkedContext reader(driver);
        coop::epoch::ManagedPin mpin;

        EXPECT_FALSE(mgr.TryPin(reader.ctx, Epoch{99}));
        EXPECT_TRUE(reader.ctx->m_epochState.application.IsUnpinned());
        EXPECT_FALSE(mgr.TryPin(mpin, Epoch{99}));
        EXPECT_FALSE(mpin.IsPinned());

        EXPECT_TRUE(mgr.TryPin(reader.ctx, Epoch{120}));
        EXPECT_TRUE(mgr.TryPin(mpin, Epoch{130}));
        floor.Publish(Epoch{200});

        // Failed TryAdvancePin must keep the original 120 / 130 pins continuously intact!
        //
        EXPECT_FALSE(mgr.TryAdvancePin(reader.ctx, Epoch{150}));
        EXPECT_EQ(reader.ctx->m_epochState.application, Epoch{120});
        EXPECT_FALSE(mpin.TryAdvance(Epoch{160}));
        EXPECT_EQ(mpin.PinnedEpoch(), Epoch{130});

        coop::epoch::PinSet snap = mgr.SnapshotAllApplicationPins();
        ASSERT_EQ(snap.Size(), 2u);
        EXPECT_EQ(snap.Data()[0], Epoch{120});
        EXPECT_EQ(snap.Data()[1], Epoch{130});

        EXPECT_TRUE(mgr.TryAdvancePin(reader.ctx, Epoch{250}));
        EXPECT_TRUE(mpin.TryAdvance(Epoch{260}));
        mgr.Unpin(reader.ctx);
        mgr.Unpin(mpin);
        reader.Release(driver);
        mgr.SetPinFloor(nullptr);

        // 3. A Context dying while holding an application pin must immediately remove that epoch
        //    from PublishedPinSlot even if the cooperator goes idle afterward.
        //
        ParkedContext doomed(driver);
        mgr.Pin(doomed.ctx, Epoch{77});
        EXPECT_TRUE(mgr.SnapshotAllApplicationPins().AnyIn(Epoch{77}, Epoch{78}));
        doomed.Release(driver);
        snap = mgr.SnapshotAllApplicationPins();
        EXPECT_TRUE(snap.Empty());
    });
}

// Multi-cooperator aggregation + PinFloor / PinDerived contract.
//
TEST(EpochIntervalPinSetTest, MultiCooperatorAggregationAndPinDerivedBelowFloor)
{
    // Declare shared synchronization state BEFORE Cooperator/Thread objects so thread destructors
    // join before any captured semaphore or token goes out of scope.
    //
    coop::epoch::PinFloor floor(Epoch{100});
    std::binary_semaphore coordPinned{0};
    std::binary_semaphore workerPinned{0};
    std::binary_semaphore snapTaken{0};
    coop::epoch::PinToken sharedToken;

    coop::Cooperator coopCoord, coopWorker;
    coop::Thread threadCoord(&coopCoord), threadWorker(&coopWorker);

    coopCoord.Submit([&](coop::Context* ctx)
    {
        auto& mgr = *coop::epoch::GetManager();
        mgr.SetPinFloor(&floor);

        // Pin fresh snapshot at 150 (>= floor 100), then floor advances to 300.
        //
        coop::epoch::ManagedPin sessionPin;
        mgr.Pin(sessionPin, Epoch{150});
        floor.Publish(Epoch{300});
        sharedToken = sessionPin.Token();

        // Also pin a fresh context pin at 350 (>= floor 300).
        //
        mgr.Pin(ctx, Epoch{350});
        coordPinned.release();

        workerPinned.acquire();

        // Coordinator unpins sessionPin AFTER worker derived its own pin at 150.
        //
        mgr.Unpin(sessionPin);

        coop::epoch::PinSet const snap = mgr.SnapshotAllApplicationPins();
        EXPECT_FALSE(snap.Truncated());
        EXPECT_EQ(snap.Size(), 2u);
        if (snap.Size() == 2u)
        {
            EXPECT_EQ(snap.Data()[0], Epoch{150});
            EXPECT_EQ(snap.Data()[1], Epoch{350});
        }
        EXPECT_TRUE(snap.AnyIn(Epoch{140}, Epoch{160}));
        EXPECT_FALSE(snap.AnyIn(Epoch{151}, Epoch{350}));
        EXPECT_TRUE(snap.AnyIn(Epoch{349}, Epoch{351}));

        snapTaken.release();
        mgr.Unpin(ctx);
        mgr.SetPinFloor(nullptr);
        ctx->GetCooperator()->Shutdown();
    });

    coopWorker.Submit([&](coop::Context* ctx)
    {
        auto& mgr = *coop::epoch::GetManager();
        mgr.SetPinFloor(&floor);

        coordPinned.acquire();
        // Epoch{150} is below floor (300), but legal via PinDerived while sessionPin is live.
        //
        mgr.PinDerived(ctx, sharedToken, Epoch{150});
        workerPinned.release();

        snapTaken.acquire();
        mgr.Unpin(ctx);
        mgr.SetPinFloor(nullptr);
        ctx->GetCooperator()->Shutdown();
    });
}

#ifndef NDEBUG
TEST(EpochIntervalPinSetDeathTest, FreshPinBelowFloorAssertsInDebug)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(
    {
        RunWithEpoch([](coop::Context* ctx, coop::epoch::Manager& mgr)
        {
            coop::epoch::PinFloor floor(Epoch{50});
            mgr.SetPinFloor(&floor);
            mgr.Pin(ctx, Epoch{49});
        });
    }, "below active PinFloor");
}

TEST(EpochIntervalPinSetDeathTest, AdvancePinBelowFloorAssertsInDebug)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(
    {
        RunWithEpoch([](coop::Context* ctx, coop::epoch::Manager& mgr)
        {
            coop::epoch::PinFloor floor(Epoch{10});
            mgr.SetPinFloor(&floor);
            mgr.Pin(ctx, Epoch{20});
            floor.Publish(Epoch{100});
            mgr.AdvancePin(ctx, Epoch{60});
        });
    }, "below active PinFloor");
}

TEST(EpochIntervalPinSetDeathTest, PinDerivedAfterParentUnpinnedAssertsInDebug)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(
    {
        RunWithEpoch([](coop::Context* ctx, coop::epoch::Manager& mgr)
        {
            coop::epoch::PinFloor floor(Epoch{10});
            mgr.SetPinFloor(&floor);
            coop::epoch::ManagedPin parent;
            mgr.Pin(parent, Epoch{20});
            coop::epoch::PinToken const tok = parent.Token();
            floor.Publish(Epoch{100});
            mgr.Unpin(parent);
            mgr.PinDerived(ctx, tok, Epoch{20});
        });
    }, "PinDerived requires a live parent PinToken");
}
#endif

// Litmus test for cross-slot overlapping handoffs (slot[high] -> slot[low] and vice versa):
// Epoch{42} is continuously held across 4 cooperators by passing ownership round-robin in reverse
// slot order (3 -> 2 -> 1 -> 0 -> 3) via overlapping PinDerived() + Unpin() while a scanner
// cooperator continuously runs both SafeEpoch() and SnapshotAllApplicationPins() and background
// OLTP cooperators churn fresh pins. Neither SafeEpoch() nor SnapshotAllApplicationPins() may ever
// miss Epoch{42}.
//
TEST(EpochIntervalPinSetTest, CrossSlotOverlappingPinDerivedHandoffNeverTears)
{
    constexpr size_t kRingCoops = 4;
    constexpr int kHandoffs = 4000;
    constexpr Epoch kHeldEpoch{42};

    // Shared state declared ahead of Cooperator/Thread owners.
    //
    coop::epoch::ManagedPin ringPins[kRingCoops];
    std::binary_semaphore acquireTurn[kRingCoops]{
        std::binary_semaphore{0},
        std::binary_semaphore{0},
        std::binary_semaphore{0},
        std::binary_semaphore{0},
    };
    std::binary_semaphore releasePrev[kRingCoops]{
        std::binary_semaphore{0},
        std::binary_semaphore{0},
        std::binary_semaphore{0},
        std::binary_semaphore{0},
    };

    std::atomic<bool> ringSeeded{false};
    std::atomic<bool> stopAll{false};
    std::atomic<bool> scannerDone{false};
    std::atomic<int> completedHandoffs{0};
    std::atomic<size_t> safeEpochMisses{0};
    std::atomic<size_t> pinSetMisses{0};
    coop::epoch::PinToken currentToken;

    {
        coop::Cooperator scannerCoop, churnCoop;
        coop::Thread scannerThread(&scannerCoop), churnThread(&churnCoop);

        std::vector<std::unique_ptr<coop::Cooperator>> ringCoops;
        std::vector<std::unique_ptr<coop::Thread>> ringThreads;
        for (size_t i = 0; i < kRingCoops; ++i)
        {
            ringCoops.push_back(std::make_unique<coop::Cooperator>());
            ringThreads.push_back(std::make_unique<coop::Thread>(ringCoops.back().get()));
        }

        for (size_t idx = 0; idx < kRingCoops; ++idx)
        {
            ringCoops[idx]->Submit([&, idx](coop::Context* ctx)
            {
                auto& mgr = *coop::epoch::GetManager();
                if (idx == kRingCoops - 1)
                {
                    mgr.Pin(ringPins[idx], kHeldEpoch);
                    currentToken = ringPins[idx].Token();
                    ringSeeded.store(true, std::memory_order_release);

                    size_t const next = (idx + kRingCoops - 1) % kRingCoops;
                    acquireTurn[next].release();
                    releasePrev[idx].acquire();
                    mgr.Unpin(ringPins[idx]);
                }

                while (true)
                {
                    acquireTurn[idx].acquire();
                    if (stopAll.load(std::memory_order_acquire))
                    {
                        break;
                    }

                    size_t const prev = (idx + 1) % kRingCoops;
                    mgr.PinDerived(ringPins[idx], currentToken, kHeldEpoch);
                    currentToken = ringPins[idx].Token();
                    releasePrev[prev].release();

                    int const done = completedHandoffs.fetch_add(1, std::memory_order_acq_rel) + 1;
                    if (done >= kHandoffs)
                    {
                        stopAll.store(true, std::memory_order_release);
                        while (!scannerDone.load(std::memory_order_acquire))
                        {
                            std::this_thread::yield();
                        }
                        mgr.Unpin(ringPins[idx]);
                        for (size_t k = 0; k < kRingCoops; ++k)
                        {
                            if (k != idx)
                            {
                                acquireTurn[k].release();
                            }
                        }
                        break;
                    }

                    size_t const next = (idx + kRingCoops - 1) % kRingCoops;
                    acquireTurn[next].release();
                    releasePrev[idx].acquire();
                    mgr.Unpin(ringPins[idx]);
                }

                ctx->GetCooperator()->Shutdown();
            });
        }

        churnCoop.Submit([&](coop::Context* ctx)
        {
            auto& mgr = *coop::epoch::GetManager();
            uint64_t fresh = 1000;
            while (!stopAll.load(std::memory_order_acquire))
            {
                mgr.Pin(ctx, Epoch{fresh});
                ++fresh;
                mgr.Unpin(ctx);
            }
            ctx->GetCooperator()->Shutdown();
        });

        scannerCoop.Submit([&](coop::Context* ctx)
        {
            auto& mgr = *coop::epoch::GetManager();
            while (!ringSeeded.load(std::memory_order_acquire))
            {
                std::this_thread::yield();
            }

            coop::epoch::PinSet snap;
            while (!stopAll.load(std::memory_order_acquire))
            {
                if (mgr.SafeEpoch() > kHeldEpoch)
                {
                    safeEpochMisses.fetch_add(1, std::memory_order_relaxed);
                }
                mgr.SnapshotAllApplicationPins(snap);
                if (!snap.AnyIn(kHeldEpoch, kHeldEpoch.Next()))
                {
                    pinSetMisses.fetch_add(1, std::memory_order_relaxed);
                }
            }
            scannerDone.store(true, std::memory_order_release);
            ctx->GetCooperator()->Shutdown();
        });
    }

    EXPECT_EQ(safeEpochMisses.load(), 0u);
    EXPECT_EQ(pinSetMisses.load(), 0u);
}

// Store-buffering interval-GC litmus test across 4 cooperators:
//   - Writer cooperator publishes versions [birth, death) along a shared chain, keeping an ancient
//     anchor reader pinned at Epoch{1} for the entire test so classic SafeEpoch() stays stuck at 1
//     and ONLY interval GC (!pinSet.AnyIn(birth, death) with death < floor) can unlink intermediate
//     dead versions!
//   - Two concurrent reader cooperators continuously execute both TryPin() and TryAdvancePin() to
//     the latest published snapshot epoch (retrying when a racing floor advance wins post-fence
//     admission) and verify that a visible version always exists and remains live throughout their
//     read.
//
TEST(EpochIntervalPinSetTest, IntervalGcReclaimsBetweenSnapshotsWithoutStoreBufferRace)
{
    struct MvccVersion
    {
        uint64_t birth{0};
        std::atomic<uint64_t> death{UINT64_MAX};
        std::atomic<uint64_t> payloadMagic{0xA11CE555A11CE555ULL};
        MvccVersion* older{nullptr};
    };

    constexpr int kUpdates = 3000;
    constexpr int kReaders = 2;
    static constexpr uint64_t kLiveMagic = 0xA11CE555A11CE555ULL;
    static constexpr uint64_t kUnlinkedMagic = 0xDEAD0000DEAD0000ULL;

    coop::epoch::PinFloor floor(Epoch{1});
    std::atomic<uint64_t> latestCommittedEpoch{2};
    auto* genesis = new MvccVersion{1, UINT64_MAX, kLiveMagic, nullptr};
    std::atomic<MvccVersion*> headVersion{genesis};

    std::atomic<int> readersReady{0};
    std::atomic<bool> writerDone{false};
    std::atomic<size_t> poisonedReads{0};
    std::atomic<size_t> missingVisibleReads{0};
    std::atomic<size_t> intervalReclaimedCount{0};
    std::binary_semaphore anchorPinned{0}, releaseAnchor{0};
    std::vector<MvccVersion*> retiredForFinalDelete;

    {
        coop::Cooperator anchorCoop, writerCoop;
        coop::Thread anchorThread(&anchorCoop), writerThread(&writerCoop);

        anchorCoop.Submit([&](coop::Context* ctx)
        {
            auto& mgr = *coop::epoch::GetManager();
            mgr.SetPinFloor(&floor);
            mgr.Pin(ctx, Epoch{1});
            anchorPinned.release();
            releaseAnchor.acquire();
            mgr.Unpin(ctx);
            mgr.SetPinFloor(nullptr);
            ctx->GetCooperator()->Shutdown();
        });
        anchorPinned.acquire();

        std::vector<std::unique_ptr<coop::Cooperator>> readerCoops;
        std::vector<std::unique_ptr<coop::Thread>> readerThreads;
        for (int r = 0; r < kReaders; ++r)
        {
            readerCoops.push_back(std::make_unique<coop::Cooperator>());
            readerThreads.push_back(std::make_unique<coop::Thread>(readerCoops.back().get()));
            readerCoops.back()->Submit([&, r](coop::Context* ctx)
            {
                auto& mgr = *coop::epoch::GetManager();
                mgr.SetPinFloor(&floor);
                readersReady.fetch_add(1, std::memory_order_release);

                uint64_t iter = 0;
                bool holdingPin = false;
                Epoch pinnedSnap{0};
                while (!writerDone.load(std::memory_order_acquire))
                {
                    bool const freshAcquire =
                        !holdingPin || ((iter + static_cast<uint64_t>(r)) & 3u) == 0u;
                    if (freshAcquire && holdingPin)
                    {
                        mgr.Unpin(ctx);
                        holdingPin = false;
                    }

                    while (true)
                    {
                        Epoch const candidate{latestCommittedEpoch.load(std::memory_order_acquire)};
                        bool const ok = holdingPin
                            ? mgr.TryAdvancePin(ctx, candidate)
                            : mgr.TryPin(ctx, candidate);
                        if (ok)
                        {
                            holdingPin = true;
                            pinnedSnap = candidate;
                            break;
                        }
                    }

                    MvccVersion* visible = nullptr;
                    {
                        coop::epoch::Guard guard(mgr, ctx);
                        for (MvccVersion* cur = headVersion.load(std::memory_order_acquire);
                             cur != nullptr;
                             cur = cur->older)
                        {
                            uint64_t const d = cur->death.load(std::memory_order_acquire);
                            if (cur->birth <= pinnedSnap.Value() && pinnedSnap.Value() < d)
                            {
                                visible = cur;
                                break;
                            }
                        }
                    }

                    if (visible == nullptr)
                    {
                        missingVisibleReads.fetch_add(1, std::memory_order_relaxed);
                    }
                    else
                    {
                        for (int spin = 0; spin < 64; ++spin)
                        {
                            if (visible->payloadMagic.load(std::memory_order_relaxed) != kLiveMagic)
                            {
                                poisonedReads.fetch_add(1, std::memory_order_relaxed);
                                break;
                            }
                        }
                    }
                    ++iter;
                }

                if (holdingPin)
                {
                    mgr.Unpin(ctx);
                }
                mgr.SetPinFloor(nullptr);
                ctx->GetCooperator()->Shutdown();
            });
        }

        writerCoop.Submit([&](coop::Context* ctx)
        {
            auto& mgr = *coop::epoch::GetManager();
            while (readersReady.load(std::memory_order_acquire) < kReaders)
            {
                std::this_thread::yield();
            }

            std::vector<MvccVersion*> deadCandidates;
            coop::epoch::PinSet pinSet;

            for (int i = 0; i < kUpdates; ++i)
            {
                uint64_t const nextEpoch = latestCommittedEpoch.load(std::memory_order_relaxed) + 1;
                MvccVersion* prev = headVersion.load(std::memory_order_relaxed);
                auto* fresh = new MvccVersion{nextEpoch, UINT64_MAX, kLiveMagic, prev};
                prev->death.store(nextEpoch, std::memory_order_release);
                headVersion.store(fresh, std::memory_order_release);
                latestCommittedEpoch.store(nextEpoch, std::memory_order_release);
                deadCandidates.push_back(prev);

                if ((i & 15) == 15)
                {
                    EXPECT_EQ(mgr.SafeEpoch(), Epoch{1});

                    Epoch const turnFloor{nextEpoch};
                    floor.Publish(turnFloor);
                    mgr.SnapshotAllApplicationPins(pinSet);

                    size_t writeOut = 0;
                    for (MvccVersion* cand : deadCandidates)
                    {
                        Epoch const b{cand->birth};
                        Epoch const d{cand->death.load(std::memory_order_acquire)};
                        if (d < turnFloor && !pinSet.AnyIn(b, d))
                        {
                            cand->payloadMagic.store(kUnlinkedMagic, std::memory_order_relaxed);
                            retiredForFinalDelete.push_back(cand);
                            intervalReclaimedCount.fetch_add(1, std::memory_order_relaxed);
                        }
                        else
                        {
                            deadCandidates[writeOut++] = cand;
                        }
                    }
                    deadCandidates.resize(writeOut);
                }
            }

            for (MvccVersion* rem : deadCandidates)
            {
                retiredForFinalDelete.push_back(rem);
            }
            writerDone.store(true, std::memory_order_release);
            ctx->GetCooperator()->Shutdown();
        });

        readerThreads.clear();
        readerCoops.clear();
        releaseAnchor.release();
        // Scope exit joins writerThread and anchorThread before reading retiredForFinalDelete.
    }

    delete headVersion.load(std::memory_order_relaxed);
    for (MvccVersion* v : retiredForFinalDelete)
    {
        delete v;
    }

    EXPECT_EQ(missingVisibleReads.load(), 0u);
    EXPECT_EQ(poisonedReads.load(), 0u);
    EXPECT_GT(intervalReclaimedCount.load(), static_cast<size_t>(kUpdates * 9 / 10));
}

