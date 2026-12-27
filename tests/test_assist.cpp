#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <thread>
#include <unistd.h>
#include <vector>

#include <gtest/gtest.h>

#include "coop/context.h"
#include "coop/cooperator.h"
#include "coop/countdown_latch.h"
#include "coop/group.h"
#include "coop/io/descriptor.h"
#include "coop/io/read.h"
#include "coop/io/write.h"
#include "coop/self.h"
#include "coop/thread.h"
#include "coop/time/sleep.h"
#include "coop/work/assist.h"
#include "coop/work/grid.h"
#include "test_helpers.h"

using namespace coop;

namespace
{

struct GridFixture
{
    int count = 0;
    work::Grid grid;
    std::vector<std::unique_ptr<Cooperator>> coops;
    std::vector<std::unique_ptr<Thread>> threads;

    explicit GridFixture(
        int n,
        time::Interval recheckMin = std::chrono::microseconds(10),
        time::Interval recheckMax = std::chrono::microseconds(200))
    : count(n)
    {
        grid.Init(n, recheckMin, recheckMax);
        coops.resize(static_cast<size_t>(n));
        threads.resize(static_cast<size_t>(n));
        for (int i = 0; i < n; ++i)
        {
            coops[static_cast<size_t>(i)] = std::make_unique<Cooperator>();
            threads[static_cast<size_t>(i)] =
                std::make_unique<Thread>(coops[static_cast<size_t>(i)].get());
            grid.Join(coops[static_cast<size_t>(i)].get());
        }
        for (int i = 0; i < n; ++i)
        {
            EXPECT_TRUE(coops[static_cast<size_t>(i)]->SubmitSync([](Context*) {}));
        }
    }

    ~GridFixture()
    {
        Shutdown();
    }

    void Shutdown()
    {
        for (auto& co : coops)
        {
            if (co)
            {
                co->Shutdown();
            }
        }
        threads.clear();
        coops.clear();
    }
};

inline void SpinForTicks(uint64_t deltaTicks) noexcept
{
    uint64_t const start = work::AssistTicksNow();
    while (work::AssistTicksNow() - start < deltaTicks)
    {
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
}

} // end anonymous namespace

TEST(AssistGroupTest, TickCalibrationMonotonicAndPlausible)
{
    uint64_t const hz = work::AssistTickFreqHz();
    EXPECT_GT(hz, 1'000'000ULL);

    uint64_t const t0 = work::AssistTicksNow();
    uint64_t const target = work::AssistTicksFor(std::chrono::microseconds(100));
    EXPECT_GT(target, 0ULL);
    SpinForTicks(target);
    uint64_t const t1 = work::AssistTicksNow();
    EXPECT_GE(t1 - t0, target);

    uint64_t const ns = work::AssistTicksToNanos(target);
    EXPECT_GE(ns, 80'000ULL);
    EXPECT_LE(ns, 150'000ULL);
}

TEST(AssistGroupTest, ZeroHelpersOwnerOnlyAndScoreboardExhaustionFallback)
{
    GridFixture gf(2);

    struct RangeState
    {
        std::atomic<uint32_t> cursor{0};
        uint32_t total = 256;
        std::array<uint64_t, 4> partialSum{};
        std::atomic<bool> yieldIllegalObserved{true};
    };

    auto step = +[](void* raw, work::Turn& turn) noexcept -> work::AssistNext
    {
        auto* st = static_cast<RangeState*>(raw);
        if (coop::CanYield())
        {
            st->yieldIllegalObserved.store(false, std::memory_order_relaxed);
        }
        while (!turn.ShouldReturn())
        {
            uint32_t const idx = st->cursor.fetch_add(8, std::memory_order_relaxed);
            if (idx >= st->total)
            {
                return work::AssistNext::Retire;
            }
            uint32_t const end = std::min(st->total, idx + 8u);
            uint64_t acc = 0;
            for (uint32_t i = idx; i < end; ++i)
            {
                acc += static_cast<uint64_t>(i + 1);
            }
            st->partialSum[turn.Slot()] += acc;
        }
        return work::AssistNext::Again;
    };

    // 1. Empty participant mask: group does not register on the scoreboard and TryOffer fails
    //    cleanly while the owner finishes all work on slot 0.
    gf.coops[0]->SubmitSync([&](Context* ctx)
    {
        RangeState st{};
        std::array<work::AssistSlot, 4> slots{};
        work::AssistGroup group(gf.grid, work::Participants::None(), slots, step, &st);
        EXPECT_FALSE(group.Registered());
        EXPECT_FALSE(group.TryOffer(1, std::chrono::microseconds(20)));
        EXPECT_FALSE(group.TryOffer(0, std::chrono::microseconds(20)));

        while (group.RunOwnerTurn(std::chrono::microseconds(50)) == work::AssistNext::Again)
        {
            ctx->Yield(true);
        }
        group.Join(ctx);

        EXPECT_TRUE(st.yieldIllegalObserved.load());
        EXPECT_EQ(group.PeakActiveHelpers(), 0u);
        EXPECT_EQ(st.partialSum[0], static_cast<uint64_t>(st.total) * (st.total + 1) / 2);
        EXPECT_GE(slots[0].Turns(), 1u);
    });

    // 2. Scoreboard exhaustion (64 active registrations): the 65th group degrades gracefully to
    //    owner-only execution, and once the 64 groups join, a new group registers normally.
    gf.coops[0]->SubmitSync([&](Context* ctx)
    {
        constexpr size_t kCap = 64;
        std::vector<std::array<work::AssistSlot, 2>> dummySlots(kCap);
        std::vector<std::unique_ptr<work::AssistGroup>> held;
        held.reserve(kCap);
        RangeState dummyState{};
        dummyState.cursor.store(dummyState.total, std::memory_order_relaxed);

        for (size_t i = 0; i < kCap; ++i)
        {
            auto g = std::make_unique<work::AssistGroup>(
                gf.grid, work::Participants::All(), dummySlots[i], step, &dummyState);
            EXPECT_TRUE(g->Registered());
            held.push_back(std::move(g));
        }

        RangeState overflowState{};
        std::array<work::AssistSlot, 4> overflowSlots{};
        work::AssistGroup overflow(
            gf.grid, work::Participants::All(), overflowSlots, step, &overflowState);
        EXPECT_FALSE(overflow.Registered());
        EXPECT_FALSE(overflow.TryOffer(1, std::chrono::microseconds(20)));
        while (overflow.RunOwnerTurn(std::chrono::microseconds(50)) == work::AssistNext::Again)
        {
            ctx->Yield(true);
        }
        overflow.Join(ctx);
        EXPECT_EQ(
            overflowState.partialSum[0],
            static_cast<uint64_t>(overflowState.total) * (overflowState.total + 1) / 2);

        for (auto& g : held)
        {
            g->Join(ctx);
        }

        std::array<work::AssistSlot, 2> freshSlots{};
        work::AssistGroup fresh(
            gf.grid, work::Participants::All(), freshSlots, step, &dummyState);
        EXPECT_TRUE(fresh.Registered());
        fresh.Join(ctx);
    });
}

TEST(AssistGroupTest, ExternalNonGridOwnerDispatchesToGridAndFoldsSlots)
{
    GridFixture gf(4);
    Cooperator externalOwner;
    Thread externalThread(&externalOwner);

    struct EncodeLikeState
    {
        enum : uint32_t
        {
            kItems = 4096,
        };
        std::atomic<uint32_t> cursor{0};
        std::vector<uint32_t> out = std::vector<uint32_t>(kItems, 0);
        std::array<uint64_t, 5> slotXor{};
        std::array<uint64_t, 5> slotSum{};
        std::atomic<bool> badYieldFlag{false};
        std::atomic<bool> badShardFlag{false};
    };

    auto step = +[](void* raw, work::Turn& turn) noexcept -> work::AssistNext
    {
        auto* st = static_cast<EncodeLikeState*>(raw);
        if (coop::CanYield())
        {
            st->badYieldFlag.store(true, std::memory_order_relaxed);
        }
        if (turn.Slot() == 0)
        {
            if (turn.Shard() != work::Turn::kOwnerOutsideGrid)
            {
                st->badShardFlag.store(true, std::memory_order_relaxed);
            }
        }
        else if (turn.Shard() >= 4)
        {
            st->badShardFlag.store(true, std::memory_order_relaxed);
        }

        uint64_t const perTileSpin = work::AssistTicksFor(std::chrono::microseconds(2));
        while (!turn.ShouldReturn())
        {
            uint32_t const begin = st->cursor.fetch_add(32, std::memory_order_relaxed);
            if (begin >= EncodeLikeState::kItems)
            {
                return work::AssistNext::Retire;
            }
            uint32_t const end = std::min<uint32_t>(EncodeLikeState::kItems, begin + 32u);
            SpinForTicks(perTileSpin);
            uint64_t localXor = 0;
            uint64_t localSum = 0;
            for (uint32_t i = begin; i < end; ++i)
            {
                uint32_t const encoded = (i * 2654435761u) ^ 0x5A5AA5A5u;
                st->out[i] = encoded;
                localXor ^= encoded;
                localSum += (i + 1u);
            }
            st->slotXor[turn.Slot()] ^= localXor;
            st->slotSum[turn.Slot()] += localSum;
        }
        return work::AssistNext::Again;
    };

    externalOwner.SubmitSync([&](Context* ctx)
    {
        EncodeLikeState st{};
        std::array<work::AssistSlot, 5> slots{};
        work::AssistGroup group(gf.grid, work::Participants::All(), slots, step, &st);
        ASSERT_TRUE(group.Registered());

        for (unsigned s = 1; s <= 4; ++s)
        {
            EXPECT_TRUE(group.TryOffer(s, std::chrono::microseconds(15), work::AssistWake::WakeIdle));
        }

        while (st.cursor.load(std::memory_order_relaxed) < EncodeLikeState::kItems)
        {
            work::AssistReturnReason reason{};
            if (group.RunOwnerTurn(std::chrono::microseconds(15), &reason) ==
                work::AssistNext::Retire)
            {
                break;
            }
            if (reason == work::AssistReturnReason::ServicePressure)
            {
                ctx->Yield(true);
            }
        }
        group.Join(ctx);

        EXPECT_FALSE(st.badYieldFlag.load());
        EXPECT_FALSE(st.badShardFlag.load());
        EXPECT_GE(group.DistinctObservedShards(), 1u);

        uint64_t foldedXor = 0;
        uint64_t foldedSum = 0;
        for (size_t s = 0; s < slots.size(); ++s)
        {
            EXPECT_TRUE(group.IsSlotFree(static_cast<unsigned>(s)));
            foldedXor ^= st.slotXor[s];
            foldedSum += st.slotSum[s];
        }

        uint64_t expectedXor = 0;
        for (uint32_t i = 0; i < EncodeLikeState::kItems; ++i)
        {
            uint32_t const expected = (i * 2654435761u) ^ 0x5A5AA5A5u;
            EXPECT_EQ(st.out[i], expected);
            expectedXor ^= expected;
        }
        EXPECT_EQ(foldedXor, expectedXor);
        EXPECT_EQ(
            foldedSum,
            static_cast<uint64_t>(EncodeLikeState::kItems) * (EncodeLikeState::kItems + 1) / 2);
    });

    externalOwner.Shutdown();
}

TEST(AssistGroupTest, ParticipantsBitmaskEnforcedAcrossOfferWakeAndRenewal)
{
    // Long recheck timers prove that WakeIdle wakes the permitted shards promptly instead of
    // waiting on background timer polling, while forbidden shards never enter the step callback.
    GridFixture gf(6, std::chrono::milliseconds(50), std::chrono::milliseconds(100));
    constexpr uint64_t kAllowedMask = (uint64_t{1} << 2) | (uint64_t{1} << 4);

    struct MaskState
    {
        std::atomic<uint32_t> remaining{120};
        std::atomic<uint64_t> badShards{0};
        std::atomic<uint32_t> renewalsSeen{0};
    };

    auto step = +[](void* raw, work::Turn& turn) noexcept -> work::AssistNext
    {
        auto* st = static_cast<MaskState*>(raw);
        if (turn.Shard() >= 64 || ((kAllowedMask & (uint64_t{1} << turn.Shard())) == 0))
        {
            st->badShards.fetch_or(uint64_t{1} << (turn.Shard() & 63u), std::memory_order_relaxed);
        }

        uint64_t const chunkTicks = work::AssistTicksFor(std::chrono::microseconds(6));
        while (!turn.ShouldReturn())
        {
            uint32_t cur = st->remaining.load(std::memory_order_relaxed);
            while (cur > 0 &&
                   !st->remaining.compare_exchange_weak(
                       cur, cur - 1, std::memory_order_relaxed, std::memory_order_relaxed))
            {
            }
            if (cur == 0)
            {
                return work::AssistNext::Retire;
            }
            SpinForTicks(chunkTicks);
        }
        st->renewalsSeen.fetch_add(1, std::memory_order_relaxed);
        return work::AssistNext::Again;
    };

    // Owner runs on shard 0 (which is NOT in kAllowedMask) and does not run owner turns, proving
    // only shards 2 and 4 execute the offered slots across initial wakeups and renewals.
    gf.coops[0]->SubmitSync([&](Context* ctx)
    {
        // Also inject regular Ergs on forbidden shards 1 and 3 so their stealers wake and scan.
        gf.coops[1]->Submit([](Context*) { Shed([] {}); });
        gf.coops[3]->Submit([](Context*) { Shed([] {}); });

        MaskState st{};
        std::array<work::AssistSlot, 4> slots{};
        work::AssistGroup group(
            gf.grid, work::Participants::Mask(kAllowedMask), slots, step, &st);
        ASSERT_TRUE(group.Registered());

        EXPECT_TRUE(group.TryOffer(1, std::chrono::microseconds(12), work::AssistWake::WakeIdle));
        EXPECT_TRUE(group.TryOffer(2, std::chrono::microseconds(12), work::AssistWake::WakeIdle));

        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (st.remaining.load(std::memory_order_acquire) > 0 &&
               std::chrono::steady_clock::now() < deadline)
        {
            time::Sleep(ctx, std::chrono::microseconds(200));
        }
        group.Join(ctx);

        EXPECT_EQ(st.remaining.load(), 0u);
        EXPECT_EQ(st.badShards.load(), 0ULL);
        EXPECT_EQ(group.ObservedShardsMask() & ~kAllowedMask, 0ULL);
        EXPECT_NE(group.ObservedShardsMask(), 0ULL);
        EXPECT_GT(st.renewalsSeen.load(), 0u);
    });
}

TEST(AssistGroupTest, NoWidthCollapseSpreadsOffersAcrossDistinctShards)
{
    GridFixture gf(4, std::chrono::milliseconds(50), std::chrono::milliseconds(100));
    Cooperator externalOwner;
    Thread externalThread(&externalOwner);

    struct SpreadState
    {
        std::atomic<uint32_t> entered{0};
        std::atomic<uint32_t> done{0};
    };

    auto step = +[](void* raw, work::Turn& turn) noexcept -> work::AssistNext
    {
        auto* st = static_cast<SpreadState*>(raw);
        st->entered.fetch_add(1, std::memory_order_acq_rel);
        // Stay occupied until either all 4 shards enter simultaneously or the 40us turn expires,
        // so one stealer cannot hoard all 4 offers sequentially in a private steal batch.
        while (!turn.ShouldReturn() &&
               st->entered.load(std::memory_order_acquire) < 4)
        {
            SpinForTicks(work::AssistTicksFor(std::chrono::microseconds(2)));
        }
        st->done.fetch_add(1, std::memory_order_release);
        return work::AssistNext::Retire;
    };

    externalOwner.SubmitSync([&](Context* ctx)
    {
        SpreadState st{};
        std::array<work::AssistSlot, 5> slots{};
        work::AssistGroup group(gf.grid, work::Participants::All(), slots, step, &st);
        ASSERT_TRUE(group.Registered());

        for (unsigned s = 1; s <= 4; ++s)
        {
            ASSERT_TRUE(group.TryOffer(s, std::chrono::microseconds(80), work::AssistWake::WakeIdle));
        }

        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (st.done.load(std::memory_order_acquire) < 4 &&
               std::chrono::steady_clock::now() < deadline)
        {
            time::Sleep(ctx, std::chrono::microseconds(200));
        }
        group.Join(ctx);

        EXPECT_EQ(st.done.load(), 4u);
        // Each slot retired in 1 turn; if any thief could batch-hoard multiple offers before
        // peers woke, DistinctObservedShards() would collapse to 1 when 4 hardware threads exist.
        if (std::thread::hardware_concurrency() >= 4)
        {
            EXPECT_GE(group.DistinctObservedShards(), 2u);
            EXPECT_GE(group.PeakActiveHelpers(), 2u);
        }
    });

    externalOwner.Shutdown();
}

TEST(AssistGroupTest, WithdrawPendingRunningAndReuseSlotPreservesPartials)
{
    GridFixture gf(2, std::chrono::milliseconds(50), std::chrono::milliseconds(100));
    Cooperator externalOwner;
    Thread externalThread(&externalOwner);

    struct WithdrawState
    {
        std::atomic<int> phase{1};
        std::atomic<bool> inRunningTurn{false};
        std::atomic<bool> sawWithdrawSignal{false};
        std::atomic<uint32_t> phase2Remaining{16};
        std::array<uint64_t, 3> slotPartials{};
    };

    auto step = +[](void* raw, work::Turn& turn) noexcept -> work::AssistNext
    {
        auto* st = static_cast<WithdrawState*>(raw);
        if (st->phase.load(std::memory_order_acquire) == 1)
        {
            st->slotPartials[turn.Slot()] += 100;
            st->inRunningTurn.store(true, std::memory_order_release);
            while (!turn.ShouldReturn())
            {
                SpinForTicks(work::AssistTicksFor(std::chrono::microseconds(2)));
            }
            if (turn.ReturnReason() == work::AssistReturnReason::Withdrawn)
            {
                st->sawWithdrawSignal.store(true, std::memory_order_release);
            }
            // Deliberately ask for renewal (`Again`) even though withdrawn; ExecuteClaimedSlot
            // must honor Withdraw() and transition the slot back to Free instead of renewing!
            return work::AssistNext::Again;
        }

        while (!turn.ShouldReturn())
        {
            uint32_t cur = st->phase2Remaining.load(std::memory_order_relaxed);
            while (cur > 0 &&
                   !st->phase2Remaining.compare_exchange_weak(
                       cur, cur - 1, std::memory_order_relaxed, std::memory_order_relaxed))
            {
            }
            if (cur == 0)
            {
                return work::AssistNext::Retire;
            }
            st->slotPartials[turn.Slot()] += 10;
        }
        return work::AssistNext::Again;
    };

    externalOwner.SubmitSync([&](Context* ctx)
    {
        WithdrawState st{};
        std::array<work::AssistSlot, 3> slots{};

        // Test 1: Withdraw an unstarted Opportunistic offer on parked shards (shards have 50ms
        // recheck interval so an Opportunistic offer stays kOffered until withdrawn).
        {
            work::AssistGroup g1(gf.grid, work::Participants::All(), slots, step, &st);
            ASSERT_TRUE(g1.TryOffer(1, std::chrono::microseconds(50), work::AssistWake::Opportunistic));
            g1.Withdraw(1);
            EXPECT_TRUE(g1.IsSlotFree(1));
            EXPECT_EQ(slots[1].Offers(), 1u);
            EXPECT_EQ(slots[1].Withdrawals(), 1u);
            EXPECT_EQ(slots[1].LastReturnReason(), work::AssistReturnReason::Withdrawn);
            g1.Join(ctx);
        }

        // Test 2: Withdraw a running slot mid-turn, verify it retires to Free without renewing,
        // and then re-offer that exact slot in phase 2 while retaining its partial accumulator!
        {
            work::AssistGroup g2(gf.grid, work::Participants::All(), slots, step, &st);
            ASSERT_TRUE(g2.TryOffer(1, std::chrono::milliseconds(20), work::AssistWake::WakeIdle));

            auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (!st.inRunningTurn.load(std::memory_order_acquire) &&
                   std::chrono::steady_clock::now() < deadline)
            {
                time::Sleep(ctx, std::chrono::microseconds(100));
            }
            ASSERT_TRUE(st.inRunningTurn.load());

            g2.Withdraw(1);
            while (!g2.IsSlotFree(1) && std::chrono::steady_clock::now() < deadline)
            {
                time::Sleep(ctx, std::chrono::microseconds(100));
            }
            ASSERT_TRUE(g2.IsSlotFree(1));
            EXPECT_TRUE(st.sawWithdrawSignal.load());
            EXPECT_EQ(slots[1].Withdrawals(), 1u);
            uint64_t const phase1Partial = st.slotPartials[1];
            EXPECT_GE(phase1Partial, 100ULL);
            EXPECT_EQ(phase1Partial % 100ULL, 0ULL);

            // Re-offer retired slot 1 for phase 2; its partial from phase 1 must stay intact and
            // accumulate 16 * 10 = 160 on top.
            st.phase.store(2, std::memory_order_release);
            ASSERT_TRUE(g2.TryOffer(1, std::chrono::microseconds(50), work::AssistWake::WakeIdle));
            while (st.phase2Remaining.load(std::memory_order_acquire) > 0 &&
                   std::chrono::steady_clock::now() < deadline)
            {
                time::Sleep(ctx, std::chrono::microseconds(100));
            }
            g2.Join(ctx);
            EXPECT_EQ(st.slotPartials[1], phase1Partial + 160ULL);
            EXPECT_GE(slots[1].Turns(), 2u);
        }
    });

    externalOwner.Shutdown();
}

TEST(AssistGroupTest, CumulativeQuantumNotResetByRepeatedShortTurns)
{
    GridFixture gf(1);
    Cooperator externalOwner;
    Thread externalThread(&externalOwner);

    struct QuantumState
    {
        std::atomic<uint32_t> turnBudgetHits{0};
        std::atomic<uint32_t> quantumOrServiceHits{0};
        std::atomic<bool> done{false};
    };

    auto step = +[](void* raw, work::Turn& turn) noexcept -> work::AssistNext
    {
        auto* st = static_cast<QuantumState*>(raw);
        while (!turn.ShouldReturn())
        {
            SpinForTicks(work::AssistTicksFor(std::chrono::microseconds(3)));
        }
        if (turn.ReturnReason() == work::AssistReturnReason::TurnBudget)
        {
            st->turnBudgetHits.fetch_add(1, std::memory_order_relaxed);
        }
        else if (turn.ReturnReason() == work::AssistReturnReason::QuantumBudget ||
                 turn.ReturnReason() == work::AssistReturnReason::ServicePressure)
        {
            if (st->quantumOrServiceHits.fetch_add(1, std::memory_order_acq_rel) + 1 >= 2)
            {
                st->done.store(true, std::memory_order_release);
                return work::AssistNext::Retire;
            }
        }
        return st->done.load(std::memory_order_relaxed) ? work::AssistNext::Retire
                                                        : work::AssistNext::Again;
    };

    externalOwner.SubmitSync([&](Context* ctx)
    {
        QuantumState st{};
        std::array<work::AssistSlot, 2> slots{};
        work::AssistGroup group(gf.grid, work::Participants::All(), slots, step, &st);

        // Offer 15us turns on a 200us stealer quantum: repeated 15us renewals must accumulate
        // against the 200us stealer quantum and hit QuantumBudget rather than starving the core.
        ASSERT_TRUE(group.TryOffer(1, std::chrono::microseconds(15), work::AssistWake::WakeIdle));

        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!st.done.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline)
        {
            time::Sleep(ctx, std::chrono::microseconds(200));
        }
        group.Join(ctx);

        EXPECT_TRUE(st.done.load());
        EXPECT_GT(st.turnBudgetHits.load(), 0u);
        EXPECT_GE(st.quantumOrServiceHits.load(), 2u);
        EXPECT_GT(slots[1].Renewals(), 4u);
    });

    externalOwner.Shutdown();
}

TEST(AssistGroupTest, ServicePressureYieldsPromptlyToIoCompletionOnBorrowedShard)
{
    GridFixture gf(2, std::chrono::milliseconds(50), std::chrono::milliseconds(100));
    Cooperator externalOwner;
    Thread externalThread(&externalOwner);

    int pipeFds[2] = {-1, -1};
    ASSERT_EQ(::pipe(pipeFds), 0);

    std::atomic<bool> helperEntered{false};
    std::atomic<bool> sawServicePressure{false};
    std::atomic<bool> pipeReadDone{false};
    std::atomic<uint64_t> pipeWakeLatencyNs{0};
    std::atomic<bool> stopHelper{false};

    // Park an io_uring Read fiber on shard 0.
    gf.coops[0]->Submit([&](Context*)
    {
        io::Descriptor desc(pipeFds[0]);
        pipeFds[0] = -1;
        char byte = 0;
        int const n = io::Read(desc, &byte, 1);
        EXPECT_EQ(n, 1);
        pipeReadDone.store(true, std::memory_order_release);
    });

    // Give shard 0's reader fiber a moment to submit its io_uring Read and block.
    std::this_thread::sleep_for(std::chrono::milliseconds(5));

    auto step = +[](void* raw, work::Turn& turn) noexcept -> work::AssistNext
    {
        struct Ctx
        {
            std::atomic<bool>* entered;
            std::atomic<bool>* sawPressure;
            std::atomic<bool>* stop;
        };
        auto* c = static_cast<Ctx*>(raw);
        if (turn.Shard() == 0)
        {
            c->entered->store(true, std::memory_order_release);
        }
        while (!turn.ShouldReturn())
        {
            if (c->stop->load(std::memory_order_acquire))
            {
                return work::AssistNext::Retire;
            }
            SpinForTicks(work::AssistTicksFor(std::chrono::microseconds(2)));
        }
        if (turn.ReturnReason() == work::AssistReturnReason::ServicePressure)
        {
            c->sawPressure->store(true, std::memory_order_release);
        }
        return c->stop->load(std::memory_order_acquire) ? work::AssistNext::Retire
                                                        : work::AssistNext::Again;
    };

    struct StepCtx
    {
        std::atomic<bool>* entered;
        std::atomic<bool>* sawPressure;
        std::atomic<bool>* stop;
    } stepCtx{&helperEntered, &sawServicePressure, &stopHelper};

    externalOwner.SubmitSync([&](Context* ctx)
    {
        std::array<work::AssistSlot, 2> slots{};
        // Offer a huge 50ms turn budget initially restricted to shard 0, so WITHOUT ServicePressure
        // detection the pipe read completion on shard 0 would be delayed by tens of milliseconds!
        work::AssistGroup group(
            gf.grid, work::Participants::Mask(0b01), slots, step, &stepCtx);
        ASSERT_TRUE(group.TryOffer(1, std::chrono::milliseconds(50), work::AssistWake::WakeIdle));

        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!helperEntered.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline)
        {
            time::Sleep(ctx, std::chrono::microseconds(50));
        }
        ASSERT_TRUE(helperEntered.load());

        auto const writeAt = std::chrono::steady_clock::now();
        char const payload = 'x';
        ASSERT_EQ(::write(pipeFds[1], &payload, 1), 1);

        while (!pipeReadDone.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::yield();
        }
        auto const readAt = std::chrono::steady_clock::now();
        pipeWakeLatencyNs.store(
            static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(readAt - writeAt).count()),
            std::memory_order_relaxed);

        stopHelper.store(true, std::memory_order_release);
        group.Join(ctx);
    });

    if (pipeFds[0] >= 0) ::close(pipeFds[0]);
    if (pipeFds[1] >= 0) ::close(pipeFds[1]);

    EXPECT_TRUE(pipeReadDone.load());
    EXPECT_TRUE(sawServicePressure.load());
    // Must complete well below the 50ms turn budget (even under sanitizer overhead, < 15ms).
    EXPECT_LT(pipeWakeLatencyNs.load(), 15'000'000ULL);

    externalOwner.Shutdown();
}

TEST(AssistGroupTest, JoinKillDrainsInFlightTurnsBeforeStackUnwinds)
{
    GridFixture gf(4);

    gf.coops[0]->SubmitSync([&](Context* parent)
    {
        std::atomic<uint32_t> inFlight{0};
        std::atomic<uint32_t> activeAtKill{0};
        std::atomic<bool> childDone{false};
        CountdownLatch::WaitStatus joinStatus = CountdownLatch::WaitStatus::Completed;

        Context::Handle childHandle;
        bool const spawned = parent->GetCooperator()->Spawn(
            s_defaultConfiguration,
            [&](Context* child)
            {
                struct StackOwnedState
                {
                    uint64_t magic = 0xC0DEC0DEF00DF00DULL;
                    std::atomic<uint32_t>* inFlight = nullptr;
                    std::array<uint64_t, 4> slotCanaries{};
                } state{0xC0DEC0DEF00DF00DULL, &inFlight, {}};

                std::array<work::AssistSlot, 4> stackSlots{};

                auto step = +[](void* raw, work::Turn& turn) noexcept -> work::AssistNext
                {
                    auto* st = static_cast<StackOwnedState*>(raw);
                    EXPECT_EQ(st->magic, 0xC0DEC0DEF00DF00DULL);
                    st->inFlight->fetch_add(1, std::memory_order_acq_rel);
                    // Simulate an unsplittable 500us tile that runs past Close()/Kill() before
                    // returning, writing into the child fiber's stack frame right at the end.
                    SpinForTicks(work::AssistTicksFor(std::chrono::microseconds(500)));
                    EXPECT_EQ(st->magic, 0xC0DEC0DEF00DF00DULL);
                    st->slotCanaries[turn.Slot()] = 0xABCD0000ULL + turn.Slot();
                    st->inFlight->fetch_sub(1, std::memory_order_acq_rel);
                    return work::AssistNext::Again;
                };

                work::AssistGroup group(
                    gf.grid,
                    work::Participants::Mask(0b1110), // shards 1, 2, 3
                    stackSlots,
                    step,
                    &state);

                for (unsigned s = 1; s <= 3; ++s)
                {
                    EXPECT_TRUE(group.TryOffer(
                        s, std::chrono::milliseconds(10), work::AssistWake::WakeIdle));
                }

                // Wait until at least one remote stealer is mid-tile, then block in JoinKill
                // (or let parent kill us while remote stealers are mid-tile!).
                while (inFlight.load(std::memory_order_acquire) == 0 && !child->IsKilled())
                {
                    time::Sleep(child, std::chrono::microseconds(25));
                }
                joinStatus = group.JoinKill(child);

                // Every in-flight turn MUST have drained before stackOwnedState unwinds!
                EXPECT_EQ(inFlight.load(std::memory_order_acquire), 0u);
                state.magic = 0xDEADDEADDEADDEADULL;
                childDone.store(true, std::memory_order_release);
            },
            &childHandle);
        ASSERT_TRUE(spawned);

        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (inFlight.load(std::memory_order_acquire) == 0 &&
               std::chrono::steady_clock::now() < deadline)
        {
            time::Sleep(parent, std::chrono::microseconds(25));
        }
        activeAtKill.store(inFlight.load(std::memory_order_acquire), std::memory_order_relaxed);
        EXPECT_GT(activeAtKill.load(), 0u);

        parent->GetCooperator()->BoundarySafeKill(&childHandle);
        while (!childDone.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline)
        {
            time::Sleep(parent, std::chrono::microseconds(50));
        }
        EXPECT_TRUE(childDone.load());
        EXPECT_EQ(inFlight.load(std::memory_order_acquire), 0u);
        EXPECT_EQ(joinStatus, CountdownLatch::WaitStatus::Killed);
    });
}

TEST(AssistGroupTest, KilledOwnerRunOwnerTurnReturnsRetireWithoutLivelock)
{
    GridFixture gf(1);

    gf.coops[0]->SubmitSync([&](Context* parent)
    {
        std::atomic<bool> childEntered{false};
        std::atomic<bool> childFinished{false};
        std::atomic<uint32_t> ownerTurnsAfterKill{0};

        Context::Handle childHandle;
        ASSERT_TRUE(parent->GetCooperator()->Spawn(
            s_defaultConfiguration,
            [&](Context* child)
            {
                struct InfiniteState
                {
                    std::atomic<uint32_t>* postKillTurns;
                    Context* owner;
                } st{&ownerTurnsAfterKill, child};

                auto step = +[](void* raw, work::Turn& turn) noexcept -> work::AssistNext
                {
                    auto* s = static_cast<InfiniteState*>(raw);
                    if (s->owner->IsKilled())
                    {
                        s->postKillTurns->fetch_add(1, std::memory_order_relaxed);
                    }
                    while (!turn.ShouldReturn())
                    {
                        SpinForTicks(work::AssistTicksFor(std::chrono::microseconds(2)));
                    }
                    return work::AssistNext::Again;
                };

                std::array<work::AssistSlot, 2> slots{};
                work::AssistGroup group(gf.grid, work::Participants::None(), slots, step, &st);
                childEntered.store(true, std::memory_order_release);

                while (group.RunOwnerTurn(std::chrono::microseconds(20)) ==
                       work::AssistNext::Again)
                {
                    child->Yield(true);
                }
                group.Join(child);
                childFinished.store(true, std::memory_order_release);
            },
            &childHandle));

        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!childEntered.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline)
        {
            time::Sleep(parent, std::chrono::microseconds(50));
        }
        parent->GetCooperator()->BoundarySafeKill(&childHandle);
        while (!childFinished.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline)
        {
            time::Sleep(parent, std::chrono::microseconds(50));
        }
        EXPECT_TRUE(childFinished.load());
        EXPECT_LE(ownerTurnsAfterKill.load(), 1u);
    });
}

// Verify Grid::ParkedPeerCount, Grid::UnoccupiedPeerCount, and Grid::ActiveAssistGroupCount
// cleanly distinguish:
//   (1) completely idle peer shards (Unoccupied == true, Parked == true),
//   (2) peer shards hosting a blocked user fiber (Unoccupied == false, Parked == true — IO bubble),
//   (3) peer shards actively running CPU work (Unoccupied == false, Parked == false).
//
TEST(AssistGroupTest, GridOccupancyDistinguishesIdleBlockedAndCpuBusyPeers)
{
    // Declared before GridFixture so captured atomics outlive GridFixture's thread join, and
    // guarded by RAII StopWorkers so early fatal assertions release both workers before teardown.
    std::atomic<bool> releaseBlocked{false};
    std::atomic<bool> blockedEntered{false};
    std::atomic<bool> stopSpinner{false};
    std::atomic<bool> spinnerEntered{false};

    GridFixture gf(4);
    struct StopWorkers
    {
        std::atomic<bool>& release;
        std::atomic<bool>& stop;
        ~StopWorkers()
        {
            release.store(true, std::memory_order_release);
            stop.store(true, std::memory_order_release);
        }
    } stopGuard{releaseBlocked, stopSpinner};

    // Park a blocking user fiber on shard 1 (simulating a peer waiting on an IO / timer event).
    ASSERT_TRUE(gf.coops[1]->Submit([&](Context* ctx)
    {
        blockedEntered.store(true, std::memory_order_release);
        while (!releaseBlocked.load(std::memory_order_acquire) && !ctx->IsKilled())
        {
            time::Sleep(ctx, std::chrono::milliseconds(5));
        }
    }));

    // Run an active CPU-yielding user fiber on shard 2.
    ASSERT_TRUE(gf.coops[2]->Submit([&](Context* ctx)
    {
        spinnerEntered.store(true, std::memory_order_release);
        while (!stopSpinner.load(std::memory_order_acquire) && !ctx->IsKilled())
        {
            SpinForTicks(work::AssistTicksFor(std::chrono::microseconds(25)));
            ctx->Yield(true);
        }
    }));

    ASSERT_TRUE(gf.coops[0]->SubmitSync([&](Context* ctx)
    {
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while ((!blockedEntered.load(std::memory_order_acquire) ||
                !spinnerEntered.load(std::memory_order_acquire)) &&
               std::chrono::steady_clock::now() < deadline)
        {
            time::Sleep(ctx, std::chrono::microseconds(100));
        }
        ASSERT_TRUE(blockedEntered.load());
        ASSERT_TRUE(spinnerEntered.load());

        // Let shard 1's stealer and scheduler enter their idle wait while shard 1's user fiber
        // sleeps, and let shard 3 settle completely unoccupied & idle.
        while (std::chrono::steady_clock::now() < deadline)
        {
            uint64_t const idle  = gf.grid.IdlePeerMask(~uint64_t{0}, /*excludeShard=*/0);
            uint64_t const unocc = gf.grid.UnoccupiedPeerMask(~uint64_t{0}, /*excludeShard=*/0);
            if ((idle & (1ULL << 1)) != 0 && (idle & (1ULL << 3)) != 0 &&
                (idle & (1ULL << 2)) == 0 && unocc == (1ULL << 3))
            {
                break;
            }
            time::Sleep(ctx, std::chrono::microseconds(100));
        }

        // Shard 0 owns our caller fiber -> not unoccupied, not scheduler-idle.
        EXPECT_FALSE(gf.grid.IsShardUnoccupied(0));
        EXPECT_FALSE(gf.coops[0]->IsSchedulerIdleApprox());
        EXPECT_EQ(gf.coops[0]->LiveUserContextsApprox(), 1u);

        // Shard 1 has a blocked user fiber -> NOT unoccupied for long-lived fibers,
        // BUT its stealer AND scheduler ARE idle (available for short AssistGroup bubble turns).
        EXPECT_FALSE(gf.grid.IsShardUnoccupied(1));
        EXPECT_EQ(gf.coops[1]->LiveUserContextsApprox(), 1u);
        EXPECT_TRUE(gf.coops[1]->IsSchedulerIdleApprox());
        EXPECT_NE(gf.grid.IdlePeerMask(~uint64_t{0}, 0) & (1ULL << 1), 0ULL);

        // Shard 2 is actively spinning -> neither unoccupied NOR scheduler-idle, even though its
        // stealer had nothing to pull from the Grid! WakeEligiblePeers with requireSchedulerIdle
        // must refuse to send a wakeup to shard 2.
        EXPECT_FALSE(gf.grid.IsShardUnoccupied(2));
        EXPECT_EQ(gf.coops[2]->LiveUserContextsApprox(), 1u);
        EXPECT_FALSE(gf.coops[2]->IsSchedulerIdleApprox());
        EXPECT_EQ(gf.grid.IdlePeerMask(~uint64_t{0}, 0) & (1ULL << 2), 0ULL);
        EXPECT_EQ(
            gf.grid.WakeEligiblePeers(0, 1ULL << 2, 1, /*requireSchedulerIdle=*/true),
            0u);

        // Shard 3 has zero user fibers -> both unoccupied AND scheduler-idle.
        EXPECT_TRUE(gf.grid.IsShardUnoccupied(3));
        EXPECT_EQ(gf.coops[3]->LiveUserContextsApprox(), 0u);
        EXPECT_TRUE(gf.coops[3]->IsSchedulerIdleApprox());
        EXPECT_EQ(gf.grid.UnoccupiedPeerCount(~uint64_t{0}, 0), 1u);
        EXPECT_EQ(gf.grid.IdlePeerMask(~uint64_t{0}, 0), (1ULL << 1) | (1ULL << 3));

        // ActiveAssistGroupCount stays 0 for an owner-only (1-slot) group, rises to 1 when a
        // multi-slot group registers on the board, and drops back to 0 on Join.
        EXPECT_EQ(gf.grid.ActiveAssistGroupCount(), 0u);
        auto noopStep = +[](void*, work::Turn&) noexcept -> work::AssistNext
        {
            return work::AssistNext::Retire;
        };
        {
            std::array<work::AssistSlot, 1> ownerOnlySlots{};
            work::AssistGroup ownerOnly(
                gf.grid, work::Participants::Mask(1ULL << 3), ownerOnlySlots, noopStep, nullptr);
            EXPECT_EQ(gf.grid.ActiveAssistGroupCount(), 0u);
            ownerOnly.Join(ctx);
        }
        std::array<work::AssistSlot, 2> slots{};
        work::AssistGroup group(gf.grid, work::Participants::Mask(1ULL << 3), slots, noopStep, nullptr);
        EXPECT_EQ(gf.grid.ActiveAssistGroupCount(), 1u);
        EXPECT_EQ(gf.grid.OfferedAssistGroupCount(), 0u);
        EXPECT_TRUE(group.UpdateParticipants(work::Participants::Mask((1ULL << 1) | (1ULL << 3))));
        EXPECT_EQ(group.EligibleParticipants().mask, (1ULL << 1) | (1ULL << 3));
        EXPECT_TRUE(group.TryOffer(
            1, std::chrono::microseconds(20), work::AssistWake::Opportunistic));
        EXPECT_EQ(gf.grid.OfferedAssistGroupCount(), 1u);
        EXPECT_FALSE(group.UpdateParticipants(work::Participants::Mask(1ULL << 3)));
        group.Withdraw(1);
        EXPECT_EQ(gf.grid.OfferedAssistGroupCount(), 0u);
        EXPECT_TRUE(group.UpdateParticipants(work::Participants::Mask(1ULL << 3)));
        group.Join(ctx);
        EXPECT_EQ(gf.grid.ActiveAssistGroupCount(), 0u);
        EXPECT_EQ(gf.grid.OfferedAssistGroupCount(), 0u);

        releaseBlocked.store(true, std::memory_order_release);
        stopSpinner.store(true, std::memory_order_release);
    }));
}


