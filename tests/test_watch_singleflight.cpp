#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include <gtest/gtest.h>

#include "coop/chan/watch.h"
#include "coop/context.h"
#include "coop/cooperator.h"
#include "coop/coordinator.h"
#include "coop/countdown_latch.h"
#include "coop/group.h"
#include "coop/perf/counters.h"
#include "coop/rcu.h"
#include "coop/self.h"
#include "coop/single_flight.h"
#include "coop/thread.h"
#include "coop/time/sleep.h"
#include "test_helpers.h"

void CoopTestBeginAllocationProbe(size_t index, pid_t tid);
unsigned CoopTestReadAllocationProbe(size_t index);
void CoopTestEndAllocationProbe(size_t index);

namespace
{

struct CrossThreadAllocationProbe
{
    size_t m_index;

    CrossThreadAllocationProbe(size_t index, pid_t tid)
    : m_index(index)
    {
        CoopTestBeginAllocationProbe(m_index, tid);
    }

    ~CrossThreadAllocationProbe()
    {
        CoopTestEndAllocationProbe(m_index);
    }

    unsigned Count() const
    {
        return CoopTestReadAllocationProbe(m_index);
    }
};

// Move-only payload with live/destroyed tracking and magic canary to detect leaks, UAF, or
// double-reclamation under RCU.
//
struct TrackedMoveOnlyConfig
{
    static constexpr uint64_t kLiveMagic = 0x57415443485f4f4bULL; // "WATCH_OK"
    static constexpr uint64_t kDeadMagic = 0x444541445f434647ULL; // "DEAD_CFG"

    uint64_t               m_magic{kLiveMagic};
    uint64_t               m_a{0};
    uint64_t               m_b{0};
    uint64_t               m_sum{0};
    std::unique_ptr<int[]> m_blob;
    std::atomic<size_t>*   m_live{nullptr};
    std::atomic<size_t>*   m_destroyed{nullptr};

    TrackedMoveOnlyConfig(
        uint64_t a,
        uint64_t b,
        std::atomic<size_t>* live,
        std::atomic<size_t>* destroyed)
    : m_a(a)
    , m_b(b)
    , m_sum(a + b)
    , m_blob(std::make_unique<int[]>(4))
    , m_live(live)
    , m_destroyed(destroyed)
    {
        m_blob[0] = static_cast<int>(a & 0x7fff);
        m_blob[3] = static_cast<int>(b & 0x7fff);
        if (m_live != nullptr)
        {
            m_live->fetch_add(1, std::memory_order_relaxed);
        }
    }

    TrackedMoveOnlyConfig(TrackedMoveOnlyConfig&& other) noexcept
    : m_magic(other.m_magic)
    , m_a(other.m_a)
    , m_b(other.m_b)
    , m_sum(other.m_sum)
    , m_blob(std::move(other.m_blob))
    , m_live(other.m_live)
    , m_destroyed(other.m_destroyed)
    {
        assert(other.m_magic == kLiveMagic);
        other.m_live = nullptr;
        other.m_destroyed = nullptr;
    }

    TrackedMoveOnlyConfig(TrackedMoveOnlyConfig const&) = delete;
    TrackedMoveOnlyConfig& operator=(TrackedMoveOnlyConfig const&) = delete;
    TrackedMoveOnlyConfig& operator=(TrackedMoveOnlyConfig&&) = delete;

    ~TrackedMoveOnlyConfig()
    {
        assert(m_magic == kLiveMagic);
        m_magic = kDeadMagic;
        if (m_live != nullptr)
        {
            m_live->fetch_sub(1, std::memory_order_relaxed);
        }
        if (m_destroyed != nullptr)
        {
            m_destroyed->fetch_add(1, std::memory_order_relaxed);
        }
    }
};

struct NonDefaultValue
{
    int m_x;
    int m_y;

    NonDefaultValue() = delete;
    NonDefaultValue(int x, int y) noexcept : m_x(x), m_y(y) {}
};

} // end anonymous namespace

// ===========================================================================
// Part 1: coop::chan::Watch<T> & WatchSubscriber<T>
// ===========================================================================

TEST(WatchTest, SingleCooperatorReadPublishWaitAndClose)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::chan::Watch<int> watch(10);
        EXPECT_EQ(watch.Version(), 1u);
        EXPECT_EQ(watch.GetCopy(), 10);
        EXPECT_FALSE(watch.IsClosed());

        // Exercise both 1-arg (T const&) and 2-arg (T const&, uint64_t) Read overloads.
        //
        int const doubled = watch.Read([](int const& v) { return v * 2; });
        EXPECT_EQ(doubled, 20);

        uint64_t observedVer = 0;
        int const plusVer = watch.Read([&](int const& v, uint64_t ver)
        {
            observedVer = ver;
            return v + static_cast<int>(ver);
        });
        EXPECT_EQ(observedVer, 1u);
        EXPECT_EQ(plusVer, 11);

        coop::chan::WatchSubscriber<int> sub(watch, ctx);
        EXPECT_EQ(sub.SeenVersion(), 1u);
        EXPECT_FALSE(sub.HasChanged());
        EXPECT_FALSE(sub.MarkSeen());

        // Publish advances version to 2; WaitChanged returns immediately without suspending.
        //
        EXPECT_EQ(watch.Publish(25), 2u);
        EXPECT_TRUE(sub.HasChanged());
        uint64_t const blocksBefore = ctx->m_statistics.blocks;
        EXPECT_TRUE(sub.WaitChanged(ctx));
        EXPECT_EQ(ctx->m_statistics.blocks, blocksBefore);
        EXPECT_EQ(sub.SeenVersion(), 2u);
        EXPECT_FALSE(sub.HasChanged());
        EXPECT_EQ(sub.Read([](int const& v) { return v; }), 25);

        // ReadAndMarkSeen atomically observes version 3 and updates SeenVersion().
        //
        EXPECT_EQ(watch.Publish(99), 3u);
        EXPECT_TRUE(sub.HasChanged());
        uint64_t markedVer = 0;
        int const val3 = sub.ReadAndMarkSeen([&](int const& v, uint64_t ver)
        {
            markedVer = ver;
            return v;
        });
        EXPECT_EQ(val3, 99);
        EXPECT_EQ(markedVer, 3u);
        EXPECT_FALSE(sub.HasChanged());

        // Cooperative park in WaitChanged woken by sibling fiber Publish, then Close.
        //
        std::vector<int> history;
        std::atomic<size_t> seenCount{0};
        coop::Coordinator subParked(ctx);
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            coop::chan::WatchSubscriber<int> childSub(watch, child);
            subParked.Release(child, false);
            while (childSub.WaitChanged(child))
            {
                childSub.Read([&](int const& v) { history.push_back(v); });
                seenCount.fetch_add(1, std::memory_order_release);
            }
        }));

        subParked.Acquire(ctx);
        subParked.Release(ctx, false);
        while (ctx->GetCooperator()->YieldedCount() > 0)
        {
            ctx->Yield(true);
        }

        EXPECT_EQ(watch.Publish(101), 4u);
        while (seenCount.load(std::memory_order_acquire) < 1u)
        {
            ctx->Yield(true);
        }
        EXPECT_EQ(watch.Publish(202), 5u);
        while (seenCount.load(std::memory_order_acquire) < 2u)
        {
            ctx->Yield(true);
        }

        // Publish final value and immediately Close before child runs: child must observe the
        // unseen final version once, then receive false on the next WaitChanged.
        //
        EXPECT_EQ(watch.Publish(303), 6u);
        watch.Close();
        EXPECT_TRUE(watch.IsClosed());

        ctx->JoinChildren();
        ASSERT_EQ(history.size(), 3u);
        EXPECT_EQ(history[0], 101);
        EXPECT_EQ(history[1], 202);
        EXPECT_EQ(history[2], 303);

        // Main subscriber still at version 3 observes version 6 once, then false due to Close().
        //
        EXPECT_TRUE(sub.WaitChanged(ctx));
        EXPECT_EQ(sub.SeenVersion(), 6u);
        EXPECT_FALSE(sub.WaitChanged(ctx));
    });
}

TEST(WatchTest, MoveOnlyPayloadInPlaceEmplaceAndExactRetirementCounts)
{
    std::atomic<size_t> live{0};
    std::atomic<size_t> destroyed{0};

    test::RunInCooperator([&](coop::Context* ctx)
    {
        {
            coop::chan::Watch<TrackedMoveOnlyConfig> watch(
                std::in_place, 10ULL, 20ULL, &live, &destroyed);
            EXPECT_EQ(live.load(std::memory_order_relaxed), 1u);
            EXPECT_EQ(destroyed.load(std::memory_order_relaxed), 0u);

            watch.Read([](TrackedMoveOnlyConfig const& cfg, uint64_t ver)
            {
                EXPECT_EQ(ver, 1u);
                EXPECT_EQ(cfg.m_magic, TrackedMoveOnlyConfig::kLiveMagic);
                EXPECT_EQ(cfg.m_a + cfg.m_b, cfg.m_sum);
                ASSERT_NE(cfg.m_blob, nullptr);
                EXPECT_EQ(cfg.m_blob[0], 10);
                EXPECT_EQ(cfg.m_blob[3], 20);
            });

            constexpr size_t kUpdates = 64;
            for (size_t i = 1; i <= kUpdates; ++i)
            {
                if ((i & 1) == 0)
                {
                    uint64_t const v = watch.Emplace(i, i * 10, &live, &destroyed);
                    EXPECT_EQ(v, i + 1);
                }
                else
                {
                    uint64_t const v = watch.Publish(
                        TrackedMoveOnlyConfig(i, i * 10, &live, &destroyed));
                    EXPECT_EQ(v, i + 1);
                }
                // Publish/Emplace does not force RcuQuiesce() inline (which would break outer
                // rcu::Guard critical sections in NDEBUG release builds); explicit PollReclaim()
                // outside any rcu::Guard reclaims the superseded snapshot immediately.
                //
                EXPECT_EQ(coop::rcu::PollReclaim(), 1u);
                EXPECT_EQ(live.load(std::memory_order_relaxed), 1u);
                EXPECT_EQ(destroyed.load(std::memory_order_relaxed), i);
            }

            (void)ctx;
        }

        // ~Watch() retires the final snapshot onto the cooperator's RCU retire list without
        // forcing an inline RcuQuiesce(); PollReclaim() (or the next scheduler turn) reclaims it.
        //
        EXPECT_EQ(coop::rcu::PollReclaim(), 1u);
        EXPECT_EQ(live.load(std::memory_order_relaxed), 0u);
        EXPECT_EQ(destroyed.load(std::memory_order_relaxed), 65u);
    });
}

TEST(WatchTest, WaitChangedKillTimeoutKillAndDeadline)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::chan::Watch<int> watch(1);
        coop::chan::WatchSubscriber<int> sub(watch, ctx);

        // 1. Timeout expires when no Publish occurs; subscriber remains healthy for later wakes.
        //
        EXPECT_FALSE(sub.WaitChangedKill(ctx, std::chrono::milliseconds(5)));
        EXPECT_FALSE(ctx->IsKilled());

        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* publisher)
        {
            (void)coop::time::Sleep(publisher, std::chrono::milliseconds(2));
            watch.Publish(42);
        }));
        EXPECT_TRUE(sub.WaitChangedKill(ctx, std::chrono::milliseconds(250)));
        EXPECT_EQ(watch.GetCopy(), 42);
        ctx->JoinChildren();

        // 2. Kill mid-park wakes WaitChangedKill immediately with false.
        //
        coop::Context::Handle waiterHandle;
        bool waiterResult = true;
        coop::Coordinator parked(ctx);
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            coop::chan::WatchSubscriber<int> childSub(watch, child);
            parked.Release(child, false);
            waiterResult = childSub.WaitChangedKill(child);
        }, &waiterHandle));

        parked.Acquire(ctx);
        parked.Release(ctx, false);
        ctx->Yield(true);
        waiterHandle.Kill();
        ctx->JoinChildren();
        EXPECT_FALSE(waiterResult);

        // 3. Expired deadline cancels WaitChangedKill with KillCause::Deadline.
        //
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            coop::chan::WatchSubscriber<int> childSub(watch, child);
            child->SetDeadline(1);
            EXPECT_FALSE(childSub.WaitChangedKill(child));
            EXPECT_EQ(child->WhyKilled(), coop::KillCause::Deadline);
        }));
        ctx->JoinChildren();
    });
}

TEST(WatchTest, ExternalOsThreadPublishWakesSubscribersAndReclaimsCleanly)
{
    std::atomic<size_t> live{0};
    std::atomic<size_t> destroyed{0};
    constexpr uint64_t kTotalPublishes = 120;

    {
        coop::chan::Watch<TrackedMoveOnlyConfig> watch(
            std::in_place, 1ULL, 2ULL, &live, &destroyed);
        EXPECT_EQ(watch.Version(), 1u);

        coop::Cooperator subCoop;
        coop::Thread subThread(&subCoop);

        std::binary_semaphore subscriberReady{0};
        std::atomic<uint64_t> lastObservedVer{0};
        std::atomic<size_t> wakeCount{0};

        ASSERT_TRUE(subCoop.Submit([&](coop::Context* ctx)
        {
            coop::chan::WatchSubscriber<TrackedMoveOnlyConfig> sub(watch, ctx);
            subscriberReady.release();

            while (sub.WaitChanged(ctx))
            {
                sub.ReadAndMarkSeen([&](TrackedMoveOnlyConfig const& cfg, uint64_t ver)
                {
                    EXPECT_EQ(cfg.m_magic, TrackedMoveOnlyConfig::kLiveMagic);
                    EXPECT_EQ(cfg.m_a + cfg.m_b, cfg.m_sum);
                    EXPECT_GT(ver, lastObservedVer.load(std::memory_order_relaxed));
                    lastObservedVer.store(ver, std::memory_order_relaxed);
                });
                wakeCount.fetch_add(1, std::memory_order_relaxed);
            }

            ctx->GetCooperator()->Shutdown();
        }));

        subscriberReady.acquire();

        // Plain external OS thread (thread_cooperator == nullptr) publishes updates and closes.
        //
        std::thread externalPublisher([&]
        {
            for (uint64_t i = 1; i <= kTotalPublishes; ++i)
            {
                uint64_t const ver = watch.Emplace(i * 3, i * 7, &live, &destroyed);
                EXPECT_EQ(ver, i + 1);
                if ((i & 7) == 0)
                {
                    std::this_thread::sleep_for(std::chrono::microseconds(60));
                }
            }
            EXPECT_EQ(watch.Version(), kTotalPublishes + 1);
            watch.Close();
        });

        externalPublisher.join();
    }

    EXPECT_EQ(live.load(std::memory_order_relaxed), 0u);
    EXPECT_EQ(destroyed.load(std::memory_order_relaxed), kTotalPublishes + 1);
}

TEST(WatchTest, ZeroHeapAllocationOnReadAndCrossCooperatorWaitChanged)
{
    coop::chan::Watch<uint64_t> watch(100);
    coop::CountdownLatch releaseSub(1);

    coop::Cooperator readerCoop;
    coop::Thread readerThread(&readerCoop);
    ASSERT_TRUE(readerCoop.SubmitSync([](coop::Context*) {}));
    pid_t const readerTid = static_cast<pid_t>(readerCoop.Tid());
    ASSERT_GT(readerTid, 0);

    // 1. Verify Watch::Read, GetCopy, and Version perform zero heap allocations.
    //
    ASSERT_TRUE(readerCoop.SubmitSync([&](coop::Context*)
    {
        test::ScopedAllocationProbe probe(0);
        uint64_t acc = 0;
        for (int i = 0; i < 1024; ++i)
        {
            watch.Read([&](uint64_t const& v, uint64_t ver)
            {
                acc += v + ver;
            });
            acc += watch.GetCopy();
            acc += watch.Version();
        }
        EXPECT_GT(acc, 0u);
        EXPECT_EQ(probe.Count(), 0u);
    }));

    // 2. Verify cross-cooperator Publish -> stackless PostNotification -> WaitChanged performs
    //    zero heap allocations and spawns zero contexts on the subscriber cooperator.
    //
    std::binary_semaphore subReady{0};
    std::binary_semaphore roundAck{0};
    std::binary_semaphore subFinished{0};
    constexpr int kRounds = 32;
    uint64_t observedLast = 0;

    ASSERT_TRUE(readerCoop.Submit([&](coop::Context* ctx)
    {
        coop::chan::WatchSubscriber<uint64_t> sub(watch, ctx);
        subReady.release();

        for (int r = 1; r <= kRounds; ++r)
        {
            ASSERT_TRUE(sub.WaitChanged(ctx));
            sub.Read([&](uint64_t const& v) { observedLast = v; });
            roundAck.release();
        }

        subFinished.release();
        releaseSub.Wait(ctx);
    }));

    subReady.acquire();
    // Let subscriber park on m_doorbell before arming the allocation probe.
    //
    std::this_thread::sleep_for(std::chrono::milliseconds(2));

    uint64_t const spawnsBefore =
        readerCoop.GetPerfCounters().Get(coop::perf::Counter::ContextSpawn);

    {
        CrossThreadAllocationProbe readerProbe(1, readerTid);
        for (int r = 1; r <= kRounds; ++r)
        {
            watch.Publish(static_cast<uint64_t>(1000 + r));
            roundAck.acquire();
            // Brief pause so the subscriber re-parks on m_doorbell and exercises the real
            // cross-cooperator PostNotification wakeup path on every round.
            //
            std::this_thread::sleep_for(std::chrono::microseconds(60));
        }
        subFinished.acquire();
        EXPECT_EQ(readerProbe.Count(), 0u);
    }

    EXPECT_EQ(observedLast, 1000u + static_cast<uint64_t>(kRounds));
    EXPECT_EQ(readerCoop.GetPerfCounters().Get(coop::perf::Counter::ContextSpawn), spawnsBefore);

    releaseSub.Arrive();
    readerCoop.Shutdown();
}

TEST(WatchTest, FourCooperatorStressReadSubscribeChurnAndTeardownDrain)
{
    constexpr int kNumCoops = 4;
    constexpr int kReadersPerCoop = 2;
    constexpr int kUpdatesPerWriter = 150;

    std::atomic<size_t> live{0};
    std::atomic<size_t> destroyed{0};
    std::atomic<size_t> totalReads{0};
    std::atomic<size_t> totalSubscriberWakes{0};

    {
        coop::chan::Watch<TrackedMoveOnlyConfig> watch(
            std::in_place, 7ULL, 11ULL, &live, &destroyed);

        std::array<coop::Cooperator, kNumCoops> coops;
        std::vector<std::unique_ptr<coop::Thread>> threads;
        threads.reserve(kNumCoops);
        for (int i = 0; i < kNumCoops; ++i)
        {
            threads.push_back(std::make_unique<coop::Thread>(&coops[static_cast<size_t>(i)]));
        }

        std::atomic<int> subscribersArmed{0};
        std::atomic<int> writersDone{0};

        for (int c = 0; c < kNumCoops; ++c)
        {
            coops[static_cast<size_t>(c)].Submit([&, c](coop::Context* root)
            {
                // Spawn continuous zero-instruction RCU reader fibers.
                //
                for (int r = 0; r < kReadersPerCoop; ++r)
                {
                    ASSERT_TRUE(root->GetCooperator()->Spawn([&](coop::Context* reader)
                    {
                        uint64_t prevVersion = 0;
                        size_t reads = 0;
                        while (!watch.IsClosed())
                        {
                            for (int b = 0; b < 16; ++b)
                            {
                                watch.Read([&](TrackedMoveOnlyConfig const& cfg, uint64_t ver)
                                {
                                    EXPECT_EQ(cfg.m_magic, TrackedMoveOnlyConfig::kLiveMagic);
                                    EXPECT_EQ(cfg.m_a + cfg.m_b, cfg.m_sum);
                                    EXPECT_GE(ver, prevVersion);
                                    prevVersion = ver;
                                });
                                ++reads;
                            }
                            reader->Yield(true);
                        }
                        totalReads.fetch_add(reads, std::memory_order_relaxed);
                    }));
                }

                // Spawn a long-lived subscriber fiber awaiting WaitChanged until Close().
                //
                ASSERT_TRUE(root->GetCooperator()->Spawn([&](coop::Context* subCtx)
                {
                    coop::chan::WatchSubscriber<TrackedMoveOnlyConfig> sub(watch, subCtx);
                    subscribersArmed.fetch_add(1, std::memory_order_release);
                    uint64_t prevVer = sub.SeenVersion();
                    size_t wakes = 0;
                    while (sub.WaitChanged(subCtx))
                    {
                        sub.ReadAndMarkSeen([&](TrackedMoveOnlyConfig const& cfg, uint64_t ver)
                        {
                            EXPECT_EQ(cfg.m_magic, TrackedMoveOnlyConfig::kLiveMagic);
                            EXPECT_EQ(cfg.m_a + cfg.m_b, cfg.m_sum);
                            EXPECT_GT(ver, prevVer);
                            prevVer = ver;
                        });
                        ++wakes;
                    }
                    totalSubscriberWakes.fetch_add(wakes, std::memory_order_relaxed);
                }));

                // Spawn a transient subscriber fiber that repeatedly attaches, performs a short
                // timed wait, and destroys its stack-resident WatchSubscriber while cross-core
                // Publish() notifications are in flight (stressing 3-state wake coalescer +
                // m_wakesInFlight teardown drain).
                //
                ASSERT_TRUE(root->GetCooperator()->Spawn([&](coop::Context* churnCtx)
                {
                    while (!watch.IsClosed())
                    {
                        coop::chan::WatchSubscriber<TrackedMoveOnlyConfig> transient(
                            watch, churnCtx);
                        (void)transient.WaitChangedKill(
                            churnCtx, std::chrono::microseconds(150));
                        churnCtx->Yield(true);
                    }
                }));

                while (subscribersArmed.load(std::memory_order_acquire) < kNumCoops)
                {
                    root->Yield(true);
                }

                // Root context acts as concurrent cross-cooperator publisher.
                //
                for (int u = 1; u <= kUpdatesPerWriter; ++u)
                {
                    uint64_t const a = (static_cast<uint64_t>(c) << 24) | static_cast<uint64_t>(u);
                    uint64_t const b = a ^ 0x12345678ULL;
                    watch.Emplace(a, b, &live, &destroyed);
                    if ((u & 3) == 0)
                    {
                        root->Yield(true);
                    }
                }

                if (writersDone.fetch_add(1, std::memory_order_acq_rel) + 1 == kNumCoops)
                {
                    watch.Close();
                }

                while (!watch.IsClosed())
                {
                    (void)coop::rcu::PollReclaim();
                    root->Yield(true);
                }

                root->JoinChildren();
                coop::rcu::Synchronize(root);
                (void)coop::rcu::PollReclaim();
                root->GetCooperator()->Shutdown();
            });
        }
    }

    EXPECT_GT(totalReads.load(std::memory_order_relaxed), 0u);
    EXPECT_GT(totalSubscriberWakes.load(std::memory_order_relaxed), 0u);

    EXPECT_EQ(live.load(std::memory_order_relaxed), 0u);
    EXPECT_EQ(destroyed.load(std::memory_order_relaxed),
              1u + static_cast<size_t>(kNumCoops * kUpdatesPerWriter));
}

// ===========================================================================
// Part 2: coop::SingleFlight<Key, T>
// ===========================================================================

TEST(SingleFlightTest, SingleCallerNonDefaultTypeAndDirectoryGrowth)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::SingleFlight<int, NonDefaultValue> sf;
        int calls = 0;

        auto r1 = sf.Do(ctx, 7, [&]()
        {
            ++calls;
            return NonDefaultValue(70, 77);
        });
        ASSERT_TRUE(r1);
        EXPECT_TRUE(r1.Ok());
        EXPECT_TRUE(r1.Led());
        EXPECT_FALSE(r1.Shared());
        EXPECT_EQ(r1->m_x, 70);
        EXPECT_EQ(r1->m_y, 77);
        EXPECT_EQ(calls, 1);
        EXPECT_EQ(sf.InFlight(), 0u);

        // Sequential repeat call for the same key is not in flight and executes fresh.
        //
        auto r2 = sf.Do(7, [&](coop::Context*)
        {
            ++calls;
            return NonDefaultValue(80, 88);
        });
        ASSERT_TRUE(r2);
        EXPECT_TRUE(r2.Led());
        EXPECT_FALSE(r2.Shared());
        EXPECT_EQ((*r2).m_x, 80);
        EXPECT_EQ(calls, 2);

        // Drive 48 concurrent distinct keys simultaneously to exercise lazy Rehash() and
        // out-of-order EraseSlot() backward-shift deletion while flights are active.
        //
        constexpr int kConcurrentKeys = 48;
        coop::Coordinator releaseAll(ctx);
        std::atomic<int> entered{0};
        std::array<int, kConcurrentKeys> outputs{};

        {
            coop::Group group(ctx);
            for (int k = 0; k < kConcurrentKeys; ++k)
            {
                group.Go([&, k](coop::Context* c)
                {
                    // Use stride-16 keys to test hash mixing against power-of-two table masks.
                    //
                    int const key = k * 16;
                    auto res = sf.Do(c, key, [&](coop::Context* lc)
                    {
                        if (entered.fetch_add(1, std::memory_order_relaxed) + 1 == kConcurrentKeys)
                        {
                            releaseAll.Release(lc, false);
                        }
                        releaseAll.Acquire(lc);
                        releaseAll.Release(lc, false);
                        return NonDefaultValue(key, key + 1);
                    });
                    ASSERT_TRUE(res);
                    outputs[static_cast<size_t>(k)] = res->m_x + res->m_y;
                });
            }
            EXPECT_TRUE(group.Wait());
        }

        EXPECT_EQ(sf.InFlight(), 0u);
        EXPECT_GE(sf.Capacity(), 128u);
        for (int k = 0; k < kConcurrentKeys; ++k)
        {
            int const key = k * 16;
            EXPECT_EQ(outputs[static_cast<size_t>(k)], 2 * key + 1);
        }
    });
}

TEST(SingleFlightTest, Stampede32FollowersCoalescesToOneExecution)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::SingleFlight<std::string, std::string> sf;
        constexpr size_t kCallers = 33; // 1 leader + 32 followers

        coop::Coordinator leaderEntered(ctx);
        coop::Coordinator leaderGate(ctx);
        size_t backendInvocations = 0;

        std::array<std::string, kCallers> values{};
        std::array<bool, kCallers> ledFlags{};
        std::array<bool, kCallers> sharedFlags{};

        auto fetchFn = [&](coop::Context* c) -> std::string
        {
            ++backendInvocations;
            leaderEntered.Release(c, false);
            leaderGate.Acquire(c);
            leaderGate.Release(c, false);
            return std::string("coalesced-payload-value-for-all-33-callers");
        };

        // Launch leader first so all 32 followers deterministically join the active flight.
        //
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            auto r = sf.Do(c, "hot-metadata-key", fetchFn);
            ASSERT_TRUE(r);
            values[0] = std::move(*r);
            ledFlags[0] = r.Led();
            sharedFlags[0] = r.Shared();
        }));

        leaderEntered.Acquire(ctx);
        leaderEntered.Release(ctx, false);
        EXPECT_EQ(sf.InFlight(), 1u);

        for (size_t i = 1; i < kCallers; ++i)
        {
            ASSERT_TRUE(ctx->GetCooperator()->Spawn([&, i](coop::Context* c)
            {
                auto r = sf.Do(c, "hot-metadata-key", fetchFn);
                ASSERT_TRUE(r);
                values[i] = std::move(r).Value();
                ledFlags[i] = r.Led();
                sharedFlags[i] = r.Shared();
            }));
        }

        // Let all 32 followers park on the flight before releasing the leader.
        //
        while (ctx->GetCooperator()->YieldedCount() > 0)
        {
            ctx->Yield(true);
        }
        EXPECT_EQ(sf.InFlight(), 1u);

        leaderGate.Release(ctx, false);
        ctx->JoinChildren();

        EXPECT_EQ(backendInvocations, 1u);
        EXPECT_EQ(sf.InFlight(), 0u);
        EXPECT_TRUE(ledFlags[0]);
        EXPECT_TRUE(sharedFlags[0]);

        for (size_t i = 1; i < kCallers; ++i)
        {
            EXPECT_FALSE(ledFlags[i]) << "follower " << i;
            EXPECT_TRUE(sharedFlags[i]) << "follower " << i;
            EXPECT_EQ(values[i], "coalesced-payload-value-for-all-33-callers");
        }
    });
}

TEST(SingleFlightTest, VoidSpecializationCoalescesCleanly)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::SingleFlight<uint64_t, void> sf;
        size_t executions = 0;

        // Solo call.
        //
        auto solo = sf.Do(ctx, 1ULL, [&] { ++executions; });
        EXPECT_TRUE(solo);
        EXPECT_TRUE(solo.Led());
        EXPECT_FALSE(solo.Shared());
        EXPECT_EQ(executions, 1u);

        // 16-way concurrent void stampede.
        //
        coop::Coordinator entered(ctx);
        coop::Coordinator gate(ctx);
        size_t completed = 0;
        size_t leaders = 0;

        auto refreshFn = [&](coop::Context* c)
        {
            ++executions;
            entered.Release(c, false);
            gate.Acquire(c);
            gate.Release(c, false);
        };

        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            auto r = sf.Do(c, 99ULL, refreshFn);
            EXPECT_TRUE(r);
            EXPECT_TRUE(r.Shared());
            if (r.Led()) ++leaders;
            ++completed;
        }));
        entered.Acquire(ctx);
        entered.Release(ctx, false);

        for (int i = 0; i < 15; ++i)
        {
            ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
            {
                auto r = sf.Do(c, 99ULL, refreshFn);
                EXPECT_TRUE(r);
                EXPECT_TRUE(r.Shared());
                if (r.Led()) ++leaders;
                ++completed;
            }));
        }

        while (ctx->GetCooperator()->YieldedCount() > 0)
        {
            ctx->Yield(true);
        }
        gate.Release(ctx, false);
        ctx->JoinChildren();

        EXPECT_EQ(executions, 2u);
        EXPECT_EQ(leaders, 1u);
        EXPECT_EQ(completed, 16u);
        EXPECT_EQ(sf.InFlight(), 0u);
    });
}

TEST(SingleFlightTest, ExceptionPropagatesToLeaderAndAllFollowers)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        struct CustomBackendError : std::runtime_error
        {
            int code;
            CustomBackendError(char const* msg, int c) : std::runtime_error(msg), code(c) {}
        };

        coop::SingleFlight<std::string, int> sf;
        coop::Coordinator entered(ctx);
        coop::Coordinator gate(ctx);
        size_t attempts = 0;
        size_t caughtCount = 0;

        auto failingFn = [&](coop::Context* c) -> int
        {
            ++attempts;
            entered.Release(c, false);
            gate.Acquire(c);
            gate.Release(c, false);
            throw CustomBackendError("upstream unavailable", 503);
        };

        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            try
            {
                (void)sf.Do(c, "fail-key", failingFn);
                ADD_FAILURE() << "Expected CustomBackendError in leader";
            }
            catch (CustomBackendError const& err)
            {
                EXPECT_EQ(err.code, 503);
                ++caughtCount;
            }
        }));
        entered.Acquire(ctx);
        entered.Release(ctx, false);

        for (int i = 0; i < 8; ++i)
        {
            ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
            {
                try
                {
                    (void)sf.DoKill(c, "fail-key", failingFn);
                    ADD_FAILURE() << "Expected CustomBackendError in follower";
                }
                catch (CustomBackendError const& err)
                {
                    EXPECT_EQ(err.code, 503);
                    ++caughtCount;
                }
            }));
        }

        while (ctx->GetCooperator()->YieldedCount() > 0)
        {
            ctx->Yield(true);
        }
        gate.Release(ctx, false);
        ctx->JoinChildren();

        EXPECT_EQ(attempts, 1u);
        EXPECT_EQ(caughtCount, 9u);
        EXPECT_EQ(sf.InFlight(), 0u);

        // Subsequent call for the same key succeeds cleanly.
        //
        auto recovered = sf.Do(ctx, "fail-key", [] { return 200; });
        ASSERT_TRUE(recovered);
        EXPECT_EQ(*recovered, 200);
    });
}

TEST(SingleFlightTest, ForgetMidFlightStartsFreshCohortWithoutDisturbingOldCohort)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::SingleFlight<std::string, int> sf;
        coop::Coordinator l1Entered(ctx);
        coop::Coordinator l1Gate(ctx);
        coop::Coordinator l2Entered(ctx);
        coop::Coordinator l2Gate(ctx);

        int rL1 = 0, rF1 = 0, rL2 = 0, rF2 = 0;

        // Cohort 1: L1 + F1.
        //
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            auto res = sf.Do(c, "shared-key", [&](coop::Context* lc)
            {
                l1Entered.Release(lc, false);
                l1Gate.Acquire(lc);
                l1Gate.Release(lc, false);
                return 111;
            });
            ASSERT_TRUE(res);
            EXPECT_TRUE(res.Led());
            EXPECT_TRUE(res.Shared());
            rL1 = *res;
        }));
        l1Entered.Acquire(ctx);
        l1Entered.Release(ctx, false);

        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            auto res = sf.Do(c, "shared-key", [] { return -1; });
            ASSERT_TRUE(res);
            EXPECT_FALSE(res.Led());
            rF1 = *res;
        }));
        while (ctx->GetCooperator()->YieldedCount() > 0)
        {
            ctx->Yield(true);
        }
        EXPECT_EQ(sf.InFlight(), 1u);

        // Forget "shared-key" while Cohort 1 is suspended.
        //
        sf.Forget("shared-key");
        EXPECT_EQ(sf.InFlight(), 0u);

        // Cohort 2: L2 + F2 on the exact same key while Cohort 1 is STILL in flight!
        //
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            auto res = sf.Do(c, "shared-key", [&](coop::Context* lc)
            {
                l2Entered.Release(lc, false);
                l2Gate.Acquire(lc);
                l2Gate.Release(lc, false);
                return 222;
            });
            ASSERT_TRUE(res);
            EXPECT_TRUE(res.Led());
            EXPECT_TRUE(res.Shared());
            rL2 = *res;
        }));
        l2Entered.Acquire(ctx);
        l2Entered.Release(ctx, false);
        EXPECT_EQ(sf.InFlight(), 1u);

        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            auto res = sf.Do(c, "shared-key", [] { return -2; });
            ASSERT_TRUE(res);
            EXPECT_FALSE(res.Led());
            rF2 = *res;
        }));
        while (ctx->GetCooperator()->YieldedCount() > 0)
        {
            ctx->Yield(true);
        }

        // Finish Cohort 1 FIRST: must not erase Cohort 2's active directory entry!
        //
        l1Gate.Release(ctx, false);
        while (rL1 == 0 || rF1 == 0)
        {
            ctx->Yield(true);
        }
        EXPECT_EQ(rL1, 111);
        EXPECT_EQ(rF1, 111);
        EXPECT_EQ(sf.InFlight(), 1u);

        // Now finish Cohort 2.
        //
        l2Gate.Release(ctx, false);
        ctx->JoinChildren();

        EXPECT_EQ(rL2, 222);
        EXPECT_EQ(rF2, 222);
        EXPECT_EQ(sf.InFlight(), 0u);
    });
}

TEST(SingleFlightTest, FollowerDoKillAndTimeoutUnlinkStackCleanlyMidFlight)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::SingleFlight<int, int> sf;
        coop::Coordinator leaderEntered(ctx);
        coop::Coordinator leaderGate(ctx);
        coop::Coordinator killedFollowerExited(ctx);

        auto slowFn = [&](coop::Context* c)
        {
            leaderEntered.Release(c, false);
            leaderGate.Acquire(c);
            leaderGate.Release(c, false);
            return 777;
        };

        int leaderVal = 0;
        int survivorVal = 0;
        coop::SingleFlightStatus killedStatus = coop::SingleFlightStatus::Completed;
        coop::SingleFlightStatus timedOutStatus = coop::SingleFlightStatus::Completed;
        coop::Context::Handle killHandle;

        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            auto r = sf.Do(c, 42, slowFn);
            ASSERT_TRUE(r);
            leaderVal = *r;
        }));
        leaderEntered.Acquire(ctx);
        leaderEntered.Release(ctx, false);

        // Follower 1: healthy DoKill survivor.
        //
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            auto r = sf.DoKill(c, 42, slowFn);
            ASSERT_TRUE(r);
            EXPECT_FALSE(r.Led());
            EXPECT_TRUE(r.Shared());
            survivorVal = *r;
        }));

        // Follower 2: killed mid-wait and exits stack frame completely before leader finishes.
        //
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            auto r = sf.DoKill(c, 42, slowFn);
            EXPECT_FALSE(r);
            EXPECT_TRUE(r.Cancelled());
            killedStatus = r.Status();
            killedFollowerExited.Release(c, false);
        }, &killHandle));

        // Follower 3: times out mid-wait and unwinds stack frame before leader finishes.
        //
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            auto r = sf.DoKill(c, 42, std::chrono::milliseconds(3), slowFn);
            EXPECT_FALSE(r);
            EXPECT_TRUE(r.TimedOut());
            timedOutStatus = r.Status();
        }));

        while (ctx->GetCooperator()->YieldedCount() > 0)
        {
            ctx->Yield(true);
        }
        killHandle.Kill();
        killedFollowerExited.Acquire(ctx);
        killedFollowerExited.Release(ctx, false);

        // Wait until Follower 3 also times out before releasing the leader.
        //
        while (timedOutStatus == coop::SingleFlightStatus::Completed)
        {
            (void)coop::time::Sleep(ctx, std::chrono::milliseconds(2));
        }

        EXPECT_EQ(killedStatus, coop::SingleFlightStatus::Cancelled);
        EXPECT_EQ(timedOutStatus, coop::SingleFlightStatus::TimedOut);
        EXPECT_EQ(sf.InFlight(), 1u);

        leaderGate.Release(ctx, false);
        ctx->JoinChildren();

        EXPECT_EQ(leaderVal, 777);
        EXPECT_EQ(survivorVal, 777);
        EXPECT_EQ(sf.InFlight(), 0u);
    });
}

TEST(SingleFlightTest, LeaderDoKillHandoffPromotesHealthyFollowerAcrossChainedKills)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        // Scenario A: Chained leader kill handoff!
        //   L1 (DoKill) starts -> F2 (DoKill), F3 (DoKill), F4 (Do), F5 (DoKill) join.
        //   L1 is killed mid-flight (unwinds L1's stack frame completely!).
        //   F2 is promoted to leader, enters its fn, and F2 is ALSO killed mid-flight (unwinding
        //   F2's stack frame completely!).
        //   F3 is promoted to leader, runs its fn to completion, and delivers the exact result to
        //   F3, F4, and F5 (plus F6 joining AFTER L1 and F2 already died!).
        //
        coop::SingleFlight<std::string, NonDefaultValue> sf;

        coop::Coordinator l1Entered(ctx);
        coop::Coordinator l1Exited(ctx);
        coop::Coordinator f2PromotedEntered(ctx);
        coop::Coordinator f2Exited(ctx);
        coop::Coordinator f3PromotedEntered(ctx);
        coop::Coordinator f3Gate(ctx);

        coop::Context::Handle hL1;
        coop::Context::Handle hF2;

        coop::SingleFlightStatus sL1 = coop::SingleFlightStatus::Completed;
        coop::SingleFlightStatus sF2 = coop::SingleFlightStatus::Completed;
        int vF3 = 0, vF4 = 0, vF5 = 0, vF6 = 0;
        bool f3Led = false, f3Shared = false;
        bool f4Led = true, f5Led = true, f6Led = true;

        // L1 returns std::optional<NonDefaultValue> so cancellation needs no dummy NonDefaultValue.
        //
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            coop::Coordinator neverReleased(c);
            auto r = sf.DoKill(c, "handoff-key",
                [&](coop::Context* lc) -> std::optional<NonDefaultValue>
                {
                    l1Entered.Release(lc, false);
                    auto w = coop::CoordinateWithKill(lc, &neverReleased);
                    if (w.Killed())
                    {
                        return std::nullopt;
                    }
                    return NonDefaultValue(1, 1);
                });
            sL1 = r.Status();
            l1Exited.Release(c, false);
        }, &hL1));

        l1Entered.Acquire(ctx);
        l1Entered.Release(ctx, false);

        // Queue F2, F3, F4, F5 behind L1.
        //
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            coop::Coordinator neverReleased(c);
            auto r = sf.DoKill(c, "handoff-key",
                [&](coop::Context* lc) -> std::optional<NonDefaultValue>
                {
                    f2PromotedEntered.Release(lc, false);
                    auto w = coop::CoordinateWithKill(lc, &neverReleased);
                    if (w.Killed())
                    {
                        return std::nullopt;
                    }
                    return NonDefaultValue(2, 2);
                });
            sF2 = r.Status();
            f2Exited.Release(c, false);
        }, &hF2));

        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            auto r = sf.DoKill(c, "handoff-key",
                [&](coop::Context* lc) -> std::optional<NonDefaultValue>
                {
                    f3PromotedEntered.Release(lc, false);
                    auto w = coop::CoordinateWithKill(lc, &f3Gate);
                    if (w.Killed())
                    {
                        return std::nullopt;
                    }
                    f3Gate.Release(lc, false);
                    return NonDefaultValue(300, 33);
                });
            ASSERT_TRUE(r);
            f3Led = r.Led();
            f3Shared = r.Shared();
            vF3 = r->m_x + r->m_y;
        }));

        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            auto r = sf.Do(c, "handoff-key", [] { return NonDefaultValue(400, 44); });
            ASSERT_TRUE(r);
            f4Led = r.Led();
            vF4 = r->m_x + r->m_y;
        }));

        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            auto r = sf.DoKill(c, "handoff-key", [] { return NonDefaultValue(500, 55); });
            ASSERT_TRUE(r);
            f5Led = r.Led();
            vF5 = r->m_x + r->m_y;
        }));

        while (ctx->GetCooperator()->YieldedCount() > 0)
        {
            ctx->Yield(true);
        }

        // Kill L1 -> L1 transfers cohort to F2 and unwinds L1's stack frame completely.
        //
        hL1.Kill();
        l1Exited.Acquire(ctx);
        l1Exited.Release(ctx, false);
        EXPECT_EQ(sL1, coop::SingleFlightStatus::Cancelled);
        EXPECT_EQ(sf.InFlight(), 1u);

        f2PromotedEntered.Acquire(ctx);
        f2PromotedEntered.Release(ctx, false);

        // Kill promoted F2 -> F2 transfers cohort to F3 and unwinds F2's stack frame completely!
        //
        hF2.Kill();
        f2Exited.Acquire(ctx);
        f2Exited.Release(ctx, false);
        EXPECT_EQ(sF2, coop::SingleFlightStatus::Cancelled);
        EXPECT_EQ(sf.InFlight(), 1u);

        f3PromotedEntered.Acquire(ctx);
        f3PromotedEntered.Release(ctx, false);

        // Late arrival F6 joins "handoff-key" AFTER L1 and F2 have died — directory must point to
        // F3's stack FlightNode!
        //
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            auto r = sf.DoKill(c, "handoff-key", [] { return NonDefaultValue(600, 66); });
            ASSERT_TRUE(r);
            f6Led = r.Led();
            vF6 = r->m_x + r->m_y;
        }));
        while (ctx->GetCooperator()->YieldedCount() > 0)
        {
            ctx->Yield(true);
        }

        // Let F3 complete and deliver 333 to F3, F4, F5, and F6!
        //
        f3Gate.Release(ctx, false);
        ctx->JoinChildren();

        EXPECT_TRUE(f3Led);
        EXPECT_TRUE(f3Shared);
        EXPECT_FALSE(f4Led);
        EXPECT_FALSE(f5Led);
        EXPECT_FALSE(f6Led);
        EXPECT_EQ(vF3, 333);
        EXPECT_EQ(vF4, 333);
        EXPECT_EQ(vF5, 333);
        EXPECT_EQ(vF6, 333);
        EXPECT_EQ(sf.InFlight(), 0u);

        // Scenario B: All callers in a flight are killed -> clean directory removal, zero dangling
        // stack pointers.
        //
        coop::SingleFlight<int, void> voidSf;
        coop::Coordinator vEntered(ctx);
        coop::Context::Handle hA, hB;
        coop::SingleFlightStatus sA = coop::SingleFlightStatus::Completed;
        coop::SingleFlightStatus sB = coop::SingleFlightStatus::Completed;

        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            coop::Coordinator park(c);
            auto r = voidSf.DoKill(c, 1, [&](coop::Context* lc)
            {
                vEntered.Release(lc, false);
                (void)coop::CoordinateWithKill(lc, &park);
            });
            sA = r.Status();
        }, &hA));
        vEntered.Acquire(ctx);
        vEntered.Release(ctx, false);

        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            auto r = voidSf.DoKill(c, 1, [](coop::Context*) {});
            sB = r.Status();
        }, &hB));
        while (ctx->GetCooperator()->YieldedCount() > 0)
        {
            ctx->Yield(true);
        }

        // Kill both follower B and leader A in the same turn before either resumes.
        //
        hB.Kill();
        hA.Kill();
        ctx->JoinChildren();

        EXPECT_EQ(sA, coop::SingleFlightStatus::Cancelled);
        EXPECT_EQ(sB, coop::SingleFlightStatus::Cancelled);
        EXPECT_EQ(voidSf.InFlight(), 0u);
    });
}

TEST(SingleFlightTest, SteadyStateZeroHeapAllocationAcrossLeaderAndFollowers)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        // Test with a 64-byte non-SSO std::string key so even key bucket retention
        // (BucketState::EmptyConstructed) is verified to perform zero heap allocations in steady
        // state across both leader and followers!
        //
        coop::SingleFlight<std::string, uint64_t> sf(ctx->GetCooperator(), 16);
        std::string const longKeyA(64, 'A');
        std::string const longKeyB(64, 'B');

        // Warm up the two bucket slots once so their internal std::string buffers are allocated.
        //
        ASSERT_TRUE(sf.Do(ctx, longKeyA, [] { return uint64_t{1}; }));
        ASSERT_TRUE(sf.Do(ctx, longKeyB, [] { return uint64_t{2}; }));

        constexpr size_t kWorkers = 8;
        constexpr size_t kRounds = 40;
        bool start = false;
        bool done = false;
        size_t activeWorkers = kWorkers;
        coop::Coordinator allExited(ctx);
        uint64_t totalSum = 0;
        size_t leaderRuns = 0;

        // Spawn persistent worker fibers BEFORE arming the thread heap allocation probe so stack
        // allocations do not pollute the steady-state SingleFlight measurement.
        //
        for (size_t w = 0; w < kWorkers; ++w)
        {
            ASSERT_TRUE(ctx->GetCooperator()->Spawn([&, w](coop::Context* worker)
            {
                while (!start)
                {
                    worker->Yield(true);
                }
                for (size_t round = 0; round < kRounds; ++round)
                {
                    std::string const& key = ((round + (w & 1)) & 1) ? longKeyA : longKeyB;
                    auto res = sf.Do(worker, key, [&](coop::Context* lc) -> uint64_t
                    {
                        ++leaderRuns;
                        lc->Yield(true);
                        return static_cast<uint64_t>(round + 10);
                    });
                    ASSERT_TRUE(res);
                    totalSum += *res;
                }
                if (--activeWorkers == 0)
                {
                    done = true;
                    allExited.Release(worker, false);
                }
            }));
        }

        ctx->Yield(true);

        {
            test::ScopedAllocationProbe probe(0);
            start = true;
            while (!done)
            {
                allExited.Acquire(ctx);
                allExited.Release(ctx, false);
            }
            EXPECT_EQ(probe.Count(), 0u)
                << "Steady-state SingleFlight must perform zero heap allocations across leaders "
                   "and followers";
        }

        ctx->JoinChildren();
        EXPECT_GT(totalSum, 0u);
        EXPECT_LT(leaderRuns, kWorkers * kRounds);
        EXPECT_EQ(sf.InFlight(), 0u);
    });
}

TEST(SingleFlightTest, AdversarialMultiKeyContentionWithKillsAndForgets)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::SingleFlight<int, uint64_t> sf;
        constexpr size_t kWorkers = 24;
        constexpr size_t kRounds = 10;
        uint64_t totalCompleted = 0;

        for (size_t round = 0; round < kRounds; ++round)
        {
            std::array<coop::Context::Handle, kWorkers> handles{};
            std::array<coop::SingleFlightResult<uint64_t>, kWorkers> results{};

            for (size_t i = 0; i < kWorkers; ++i)
            {
                int const key = static_cast<int>(i % 3);
                bool const killAware = ((i + round) % 3 != 0);

                ASSERT_TRUE(ctx->GetCooperator()->Spawn(
                    [&, i, key, killAware, round](coop::Context* c)
                    {
                        c->SchedulingCheckpoint();
                        auto workFn = [&](coop::Context* lc) -> uint64_t
                        {
                            lc->SchedulingCheckpoint();
                            lc->Yield(true);
                            lc->SchedulingCheckpoint();
                            return static_cast<uint64_t>(round * 1000 + static_cast<size_t>(key));
                        };

                        if (killAware)
                        {
                            results[i] = sf.DoKill(c, key, workFn);
                        }
                        else
                        {
                            results[i] = sf.Do(c, key, workFn);
                        }
                    },
                    &handles[i]));
            }

            ctx->Yield(true);
            sf.Forget(static_cast<int>(round % 3));

            for (size_t i = 0; i < kWorkers; i += 3)
            {
                size_t const victim = (i + round) % kWorkers;
                if (((victim + round) % 3 != 0) && handles[victim])
                {
                    handles[victim].Kill();
                }
                ctx->SchedulingCheckpoint();
            }

            ctx->JoinChildren();
            EXPECT_EQ(sf.InFlight(), 0u);

            for (size_t i = 0; i < kWorkers; ++i)
            {
                int const key = static_cast<int>(i % 3);
                bool const killAware = ((i + round) % 3 != 0);
                if (!killAware)
                {
                    ASSERT_TRUE(results[i]);
                    EXPECT_EQ(*results[i],
                              static_cast<uint64_t>(round * 1000 + static_cast<size_t>(key)));
                    ++totalCompleted;
                }
                else if (results[i])
                {
                    EXPECT_EQ(*results[i],
                              static_cast<uint64_t>(round * 1000 + static_cast<size_t>(key)));
                    ++totalCompleted;
                }
                else
                {
                    EXPECT_TRUE(results[i].Cancelled());
                }
            }
        }

        EXPECT_GT(totalCompleted, 0u);
    });
}

TEST(SingleFlightTest, KilledDoFollowerIsPromotedWhenDoKillLeaderCancels)
{
    // Context A leads via DoKill(key) and Contexts B and C join via unconditional Do(key). All
    // via unconditional Do(key). All three contexts are killed mid-flight (e.g., during shutdown).
    // When A's DoKill cancels, HandoffOrAbortOnLeaderCancel MUST promote unconditional waiter B
    // (never marking B or C as NodeState::Aborted) so B executes its callable and shares the
    // constructed result with C.
    //
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::SingleFlight<int, NonDefaultValue> sf;
        coop::Coordinator leaderEntered(ctx);
        coop::Context::Handle hLeader;
        coop::Context::Handle hDo1;
        coop::Context::Handle hDo2;

        coop::SingleFlightStatus leaderStatus = coop::SingleFlightStatus::Completed;
        bool do1Ok = false, do1Led = false, do1Shared = false;
        int do1Sum = 0;
        bool do2Ok = false, do2Led = true, do2Shared = false;
        int do2Sum = 0;

        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            coop::Coordinator park(c);
            auto r = sf.DoKill(c, 7,
                [&](coop::Context* lc) -> std::optional<NonDefaultValue>
                {
                    leaderEntered.Release(lc, false);
                    auto w = coop::CoordinateWithKill(lc, &park);
                    if (w.Killed())
                    {
                        return std::nullopt;
                    }
                    return NonDefaultValue(1, 2);
                });
            leaderStatus = r.Status();
        }, &hLeader));

        leaderEntered.Acquire(ctx);
        leaderEntered.Release(ctx, false);

        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            auto r = sf.Do(c, 7, [](coop::Context* lc)
            {
                EXPECT_TRUE(lc->IsKilled());
                return NonDefaultValue(400, 20);
            });
            do1Ok = r.Ok();
            do1Led = r.Led();
            do1Shared = r.Shared();
            if (r)
            {
                do1Sum = r->m_x + r->m_y;
            }
        }, &hDo1));

        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            auto r = sf.Do(c, 7, [] { return NonDefaultValue(900, 99); });
            do2Ok = r.Ok();
            do2Led = r.Led();
            do2Shared = r.Shared();
            if (r)
            {
                do2Sum = r->m_x + r->m_y;
            }
        }, &hDo2));

        while (ctx->GetCooperator()->YieldedCount() > 0)
        {
            ctx->Yield(true);
        }

        // Kill both unconditional Do() followers BEFORE killing the DoKill leader!
        //
        hDo1.Kill();
        hDo2.Kill();
        hLeader.Kill();
        ctx->JoinChildren();

        EXPECT_EQ(leaderStatus, coop::SingleFlightStatus::Cancelled);
        EXPECT_TRUE(do1Ok);
        EXPECT_TRUE(do1Led);
        EXPECT_TRUE(do1Shared);
        EXPECT_EQ(do1Sum, 420);
        EXPECT_TRUE(do2Ok);
        EXPECT_FALSE(do2Led);
        EXPECT_TRUE(do2Shared);
        EXPECT_EQ(do2Sum, 420);
        EXPECT_EQ(sf.InFlight(), 0u);
    });
}

TEST(WatchTest, UnconditionalWaitChangedCompletesDuringShutdownViaRemotePublishAndClose)
{
    // A subscriber parked in unconditional WaitChanged() on cooperator B must hold a registered
    // cooperator B must hold a registered completion wait (preventing FailShutdownInvariant) and
    // receive PostCompletionNotification wakes from remote Publish() and Close() after
    // B.Shutdown() has already begun.
    //
    coop::chan::Watch<int> watch(1);
    std::binary_semaphore subParked(0);
    std::atomic<int> observedAfterShutdown{0};
    std::atomic<bool> exitedCleanly{false};

    {
        coop::Cooperator subCoop;
        coop::Thread subThread(&subCoop);

        ASSERT_TRUE(subCoop.Submit([&](coop::Context* ctx)
        {
            coop::chan::WatchSubscriber<int> sub(watch, ctx);
            subParked.release();

            ASSERT_TRUE(sub.WaitChanged(ctx));
            sub.Read([&](int const& v)
            {
                observedAfterShutdown.store(v, std::memory_order_release);
            });

            EXPECT_FALSE(sub.WaitChanged(ctx));
            exitedCleanly.store(true, std::memory_order_release);
        }));

        subParked.acquire();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));

        // Begin shutdown on subCoop BEFORE publishing or closing the watch!
        //
        subCoop.Shutdown();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));

        watch.Publish(2026);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        watch.Close();
    }

    EXPECT_EQ(observedAfterShutdown.load(std::memory_order_acquire), 2026);
    EXPECT_TRUE(exitedCleanly.load(std::memory_order_acquire));
}

TEST(WatchTest, PublishAndDestructionInsideOuterRcuGuardNeverPrematurelyQuiesceCaller)
{
    // In NDEBUG release builds, InNoYieldScope() is false even inside an active rcu::Guard.
    // inside an active rcu::Guard. Calling Watch::Publish() or ~Watch() while holding an outer
    // rcu::Guard on another RCU-protected pointer must NEVER call RcuQuiesce() or Synchronize(),
    // which would allow a sibling cooperator to reclaim the outer RCU object mid-read.
    //
    struct OuterRcuObject : coop::rcu::RetireEntry
    {
        uint64_t m_magic{0x1122334455667788ULL};
        std::atomic<bool>* m_reclaimed;

        explicit OuterRcuObject(std::atomic<bool>* flag) noexcept : m_reclaimed(flag)
        {
            m_reclaim = [](coop::rcu::RetireEntry* base) noexcept
            {
                auto* self = static_cast<OuterRcuObject*>(base);
                self->m_magic = 0xDEADDEADDEADDEADULL;
                self->m_reclaimed->store(true, std::memory_order_release);
                delete self;
            };
        }
    };

    std::atomic<bool> outerReclaimed{false};
    std::atomic<OuterRcuObject*> outerRoot{new OuterRcuObject(&outerReclaimed)};
    std::binary_semaphore guardEntered(0);
    std::binary_semaphore writerRetired(0);
    std::binary_semaphore guardExited(0);

    coop::Cooperator readerCoop;
    coop::Cooperator writerCoop;
    coop::Thread readerThread(&readerCoop);
    coop::Thread writerThread(&writerCoop);

    auto innerWatch = std::make_unique<coop::chan::Watch<int>>(10);

    ASSERT_TRUE(readerCoop.Submit([&](coop::Context*)
    {
        {
            coop::rcu::Guard outerGuard;
            OuterRcuObject const* snap = coop::rcu::Load(outerRoot, outerGuard);
            ASSERT_NE(snap, nullptr);
            EXPECT_EQ(snap->m_magic, 0x1122334455667788ULL);

            guardEntered.release();
            writerRetired.acquire();

            // Execute Watch::Publish and ~Watch() WHILE holding outerGuard after writerCoop has
            // already retired `snap`! If either call invoked RcuQuiesce(), writerCoop could
            // immediately reclaim `snap` while outerGuard is still live!
            //
            innerWatch->Publish(20);
            innerWatch->Publish(30);
            innerWatch.reset();

            // Give writerCoop's polling loop ample opportunity to reclaim if readerCoop's RCU
            // slot had erroneously advanced.
            //
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
            EXPECT_FALSE(outerReclaimed.load(std::memory_order_acquire));
            EXPECT_EQ(snap->m_magic, 0x1122334455667788ULL);
        }
        guardExited.release();
    }));

    ASSERT_TRUE(writerCoop.Submit([&](coop::Context* wCtx)
    {
        guardEntered.acquire();
        auto* displaced = coop::rcu::Exchange(outerRoot, new OuterRcuObject(&outerReclaimed));
        coop::rcu::Retire(displaced);
        writerRetired.release();

        while (!outerReclaimed.load(std::memory_order_acquire))
        {
            (void)coop::rcu::PollReclaim();
            wCtx->Yield(true);
        }
    }));

    guardExited.acquire();
    // Force readerCoop through a real scheduler quiescent turn so writerCoop finishes reclaiming.
    //
    ASSERT_TRUE(readerCoop.SubmitSync([](coop::Context* c) { c->Yield(true); }));
    while (!outerReclaimed.load(std::memory_order_acquire))
    {
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }

    readerCoop.Shutdown();
    writerCoop.Shutdown();
    delete outerRoot.load(std::memory_order_relaxed);
}

TEST(WatchTest, SubscriberDestructionInsideInlineNotificationDrainsSiblingBatchWake)
{
    // Destroying a WatchSubscriber on its owner thread from an inline notification callback
    // inline notification callback (Scheduled() == nullptr) while a cross-thread wake for that
    // subscriber sits later in the same detached batch must pump DrainSubmissions() re-entrantly
    // instead of sleeping forever on its own thread.
    //
    struct SubInlineDestroyer : coop::SubmissionEntry
    {
        std::unique_ptr<coop::chan::WatchSubscriber<int>>* m_sub;
        std::binary_semaphore* m_done;

        SubInlineDestroyer(
            std::unique_ptr<coop::chan::WatchSubscriber<int>>* s,
            std::binary_semaphore* d) noexcept
        : m_sub(s)
        , m_done(d)
        {
            m_inline = true;
            m_invoke = [](coop::SubmissionEntry* e, coop::Context* scheduled)
            {
                auto* self = static_cast<SubInlineDestroyer*>(e);
                EXPECT_EQ(scheduled, nullptr);
                EXPECT_FALSE(coop::CanYield());
                self->m_sub->reset();
                self->m_done->release();
            };
            m_destroy = [](coop::SubmissionEntry*) {};
        }
    };

    coop::chan::Watch<int> watch(1);
    coop::CooperatorConfiguration directCfg = coop::s_defaultCooperatorConfiguration;
    directCfg.directYield = true;
    directCfg.directYieldBudget = 64;
    directCfg.ioPresentLimit = 0; // direct switches do not poll or drain submissions mid-turn

    coop::Cooperator directOwner(directCfg);
    coop::Thread directThread(&directOwner);
    std::unique_ptr<coop::chan::WatchSubscriber<int>> directSub;

    std::binary_semaphore step1SubArmed(0);
    std::binary_semaphore step2ExternalPublished(0);
    std::binary_semaphore step3SubFiberExited(0);
    std::binary_semaphore step4BatchQueued(0);
    std::binary_semaphore directDestroyDone(0);

    SubInlineDestroyer directDestroyer(&directSub, &directDestroyDone);

    ASSERT_TRUE(directOwner.Submit([&](coop::Context* root)
    {
        directSub = std::make_unique<coop::chan::WatchSubscriber<int>>(watch, root);
        coop::Context::Handle waiterHandle;

        ASSERT_TRUE(directOwner.Spawn([&](coop::Context* waiter)
        {
            (void)directSub->WaitChangedKill(waiter);
        }, &waiterHandle));

        // Direct-switch into waiter so waiter arms m_waiting = true and blocks back to root
        // without running DrainSubmissions().
        //
        root->Yield(true);
        step1SubArmed.release();

        // Hold root on the OS thread while external thread posts [E1 = directDestroyer,
        // E2 = watch.Publish] onto directOwner's submission stack in that FIFO order.
        //
        step2ExternalPublished.acquire();

        // Cancel and join waiter via direct switches so no context remains parked on directSub
        // when root returns to the scheduler loop's DrainSubmissions().
        //
        waiterHandle.Kill();
        root->JoinChildren();
        step3SubFiberExited.release();
        step4BatchQueued.acquire();
    }));

    coop::Cooperator publisherCoop;
    coop::Thread publisherThread(&publisherCoop);

    step1SubArmed.acquire();
    ASSERT_TRUE(directOwner.PostNotification(&directDestroyer));
    // Publish from a peer cooperator (asynchronous rcu::Retire) so E2 (directSub->m_wakeEntry)
    // is queued behind E1 (directDestroyer) while directOwner's OS thread is held on
    // step2ExternalPublished; keep publisherCoop alive until directOwner resumes so
    // ~Cooperator()'s RcuTeardown does not wait on the frozen directOwner thread.
    //
    ASSERT_TRUE(publisherCoop.SubmitSync([&](coop::Context*)
    {
        watch.Publish(99);
    }));
    step2ExternalPublished.release();

    step3SubFiberExited.acquire();
    step4BatchQueued.release();

    directDestroyDone.acquire();
    directOwner.Shutdown();
    publisherCoop.Shutdown();
}

