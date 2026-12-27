#pragma once

#include <atomic>
#include <cassert>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <span>

#include "coop/context.h"
#include "coop/cooperator.h"
#include "coop/countdown_latch.h"
#include "coop/io/uring.h"
#include "coop/time/interval.h"
#include "detail/hw_ticks.h"

namespace coop
{
namespace work
{

class Grid;
class AssistGroup;
struct AssistSlot;

// Return disposition of one bounded AssistStep turn.
//
//   Retire : Helper has no further work (or elects to step down); its logical slot transitions back
//            to Free so the owner may inspect its accumulated partials or re-offer it later.
//   Again  : Helper remains available for another bounded turn; unless withdrawn or closed, the
//            runtime re-offers the slot so either this shard (after any due IO/fiber service) or
//            another eligible peer may run the next turn.
//
enum class AssistNext : uint8_t
{
    Retire = 0,
    Again  = 1,
};

// Wake policy when publishing a helper offer via AssistGroup::TryOffer().
//
//   Opportunistic     : Publish the offer to the Grid assist scoreboard without sending a
//                       cross-thread wakeup; already-active stealers pick it up on their next work
//                       check.
//   WakeIdle          : Wake up to one parked eligible stealer (preferring same-LLC, then
//                       same-NUMA, then remote-NUMA relative to the caller) so help starts
//                       immediately.
//   WakeSchedulerIdle : Like WakeIdle, but skips parked stealers whose host cooperator is actively
//                       executing non-daemon CPU fibers (waking only unoccupied shards or shards
//                       parked in WaitTiered / WaitAndPoll on IO waits), and yields immediately on
//                       turn entry if a borrowed IO-wait shard's user fiber becomes runnable.
//
enum class AssistWake : uint8_t
{
    Opportunistic     = 0,
    WakeIdle          = 1,
    WakeSchedulerIdle = 2,
};

// Reason recorded when a bounded Turn completes or requests early return via ShouldReturn().
//
enum class AssistReturnReason : uint8_t
{
    None            = 0,
    Completed       = 1, // Step returned AssistNext::Retire without hitting a limit
    TurnBudget      = 2, // Turn's maxTurn tick budget expired
    QuantumBudget   = 3, // Stealer's 200us cumulative service quantum expired
    ServicePressure = 4, // Runnable peer fiber, submission, or pending io_uring work arrived
    Withdrawn       = 5, // Slot withdrawn, group closed, or host stealer shutting down
};

// Bitmask of Grid shard indices (0..63) permitted to claim and execute turns for an AssistGroup.
// Enforced continuously on initial claim, idle wakeup selection, and every AssistNext::Again
// renewal so unpermitted shards can never enter the group's Step callback.
//
struct Participants
{
    uint64_t mask = ~uint64_t{0};

    static constexpr Participants All() noexcept { return {~uint64_t{0}}; }
    static constexpr Participants None() noexcept { return {0}; }
    static constexpr Participants Mask(uint64_t bits) noexcept { return {bits}; }

    constexpr bool Empty() const noexcept { return mask == 0; }
    constexpr bool Contains(unsigned shard) const noexcept
    {
        return shard < 64 && ((mask & (uint64_t{1} << shard)) != 0);
    }
};

// Calibrated monotonic hardware tick helpers exposed to AssistGroup consumers for zero-syscall
// prefix sampling and per-claim cost estimation (~4ns rdtsc / cntvct_el0, calibrated once per
// process). Elapsed ticks measure wall-clock hardware counter progression (including stalls or OS
// preemption), not retired CPU instructions.
//
inline uint64_t AssistTicksNow() noexcept { return detail::HwTicks(); }
inline uint64_t AssistTickFreqHz() noexcept { return detail::HwTickFreqHz(); }
inline uint64_t AssistTicksFor(time::Interval duration) noexcept
{
    return detail::HwTicksForInterval(duration);
}
inline uint64_t AssistTicksToNanos(uint64_t ticks) noexcept
{
    uint64_t const hz = detail::HwTickFreqHz();
    if (hz == 0 || ticks == 0)
    {
        return 0;
    }
    return static_cast<uint64_t>(
        (static_cast<unsigned __int128>(ticks) * 1'000'000'000ULL) /
        static_cast<unsigned __int128>(hz));
}

// Cache-line-isolated per-slot state and sampled telemetry supplied by the AssistGroup caller.
//
// Slot 0 is reserved for the owner (never offered to Grid stealers). Helper offers use slots
// 1 .. slotCount - 1. At most one core executes a given logical slot at any instant, allowing the
// consumer to index slot-private reduction accumulators by Turn::Slot() without locks or atomics
// even as a slot migrates across eligible Grid shards between turns.
//
struct alignas(64) AssistSlot
{
    enum State : uint8_t
    {
        kFree            = 0,
        kOffered         = 1,
        kRunning         = 2,
        kRunningWithdraw = 3,
        kWithdrawing     = 4,
    };

    bool IsFree() const noexcept
    {
        return m_state.load(std::memory_order_acquire) == kFree;
    }

    bool IsWithdrawRequested() const noexcept
    {
        return m_state.load(std::memory_order_relaxed) == kRunningWithdraw;
    }

    // Telemetry accessors. Safe for the owner to read whenever IsFree() is true (or after Join()).
    //
    uint32_t Offers() const noexcept { return m_offers; }
    uint32_t Withdrawals() const noexcept { return m_withdrawals; }
    uint32_t Turns() const noexcept { return m_turns; }
    uint32_t Renewals() const noexcept { return m_renewals; }
    unsigned LastShard() const noexcept { return m_lastShard; }
    uint64_t FirstEntryDelayTicks() const noexcept { return m_firstEntryDelayTicks; }
    uint64_t LastOfferDelayTicks() const noexcept { return m_lastOfferDelayTicks; }
    uint64_t BusyTicks() const noexcept { return m_busyTicks; }
    AssistReturnReason LastReturnReason() const noexcept { return m_lastReturnReason; }

  private:
    friend class AssistGroup;
    friend class Turn;

    std::atomic<uint8_t> m_state{kFree};
    AssistReturnReason   m_lastReturnReason{AssistReturnReason::None};
    bool                 m_wakeSchedulerIdle{false};
    uint32_t             m_offers{0};
    uint32_t             m_withdrawals{0};
    uint32_t             m_turns{0};
    uint32_t             m_renewals{0};
    unsigned             m_lastShard{UINT_MAX};
    uint64_t             m_turnBudgetTicks{0};
    uint64_t             m_offeredAtTicks{0};
    uint64_t             m_firstEntryDelayTicks{0};
    uint64_t             m_lastOfferDelayTicks{0};
    uint64_t             m_busyTicks{0};
};

static_assert(alignof(AssistSlot) == 64);
static_assert(sizeof(AssistSlot) == 64);

// Per-invocation execution handle passed to an AssistStep callback.
//
// Helpers execute inside a non-suspending ThunkScope on the host cooperator's Grid stealer (or on
// the owner via RunOwnerTurn): they MUST NOT call Yield, Block, blocking coop::io, or carry an RCU
// or epoch traversal guard across a return. Between bounded claims, the kernel polls
// turn.ShouldReturn() (~5ns: cached L1 pressure/close flags + one hardware tick read) and finishes
// its current claim before returning AssistNext::Again or AssistNext::Retire.
//
class Turn
{
  public:
    static constexpr unsigned kOwnerOutsideGrid = UINT_MAX;

    unsigned Slot() const noexcept { return m_slot; }
    unsigned Shard() const noexcept { return m_shard; }
    AssistReturnReason ReturnReason() const noexcept { return m_reason; }

    uint64_t RemainingTicks() const noexcept
    {
        uint64_t const now = detail::HwTicks();
        return now < m_effectiveDeadlineTicks ? (m_effectiveDeadlineTicks - now) : 0;
    }

    bool ShouldReturn() noexcept;

  private:
    friend class AssistGroup;

    Turn(
        AssistGroup const* group,
        AssistSlot const* slotPtr,
        Cooperator* hostCoop,
        Context const* hostCtx,
        unsigned slotIdx,
        unsigned shardIdx,
        uint64_t turnDeadlineTicks,
        uint64_t quantumDeadlineTicks,
        bool hadYieldedPeersAtEntry,
        bool allowEntryProgress = true) noexcept
    : m_group(group)
    , m_slotPtr(slotPtr)
    , m_hostCoop(hostCoop)
    , m_hostCtx(hostCtx)
    , m_turnDeadlineTicks(turnDeadlineTicks)
    , m_quantumDeadlineTicks(quantumDeadlineTicks)
    , m_effectiveDeadlineTicks(
          turnDeadlineTicks < quantumDeadlineTicks ? turnDeadlineTicks : quantumDeadlineTicks)
    , m_slot(slotIdx)
    , m_shard(shardIdx)
    , m_hadYieldedPeersAtEntry(hadYieldedPeersAtEntry)
    , m_allowEntryProgress(allowEntryProgress)
    {
    }

    AssistGroup const* m_group;
    AssistSlot const*  m_slotPtr;
    Cooperator*        m_hostCoop;
    Context const*     m_hostCtx;
    uint64_t           m_turnDeadlineTicks;
    uint64_t           m_quantumDeadlineTicks;
    uint64_t           m_effectiveDeadlineTicks;
    unsigned           m_slot;
    unsigned           m_shard;
    uint32_t           m_checks{0};
    bool               m_hadYieldedPeersAtEntry{false};
    bool               m_allowEntryProgress{true};
    AssistReturnReason m_reason{AssistReturnReason::None};
};

using AssistStep = AssistNext (*)(void* context, Turn& turn) noexcept;

// Bounded-turn, zero-allocation cross-core work-assisting group on a work::Grid.
//
// Unlike ParallelFor (which pre-commits worker Ergs that drain an entire range inside one
// indivisible Erg) or ShedContext (which allocates and switches into stackful fibers), AssistGroup
// lets an owner context (inside or outside the Grid) start computing immediately on slot 0 and
// dynamically offer, withdraw, or reuse bounded non-suspending helper slots 1..K-1 on a Grid-owned
// assist scoreboard:
//
//   - Zero width collapse: each stealer claims at most one active slot at a time (no private
//     batch hoarding across sibling offers).
//   - Exact participant masking: `eligible` is enforced on wakeups, initial claims, and renewals.
//   - Service-pressure aware turns: Turn::ShouldReturn() observes the turn budget, the stealer's
//     cumulative 200us fairness quantum (never reset by repeated short turns), and local runnable
//     fibers / cross-thread submissions / pending io_uring work on the borrowed cooperator.
//   - Stack-safe revocable lifetime: Close() and Withdraw() revoke unstarted offers in place with
//     zero zombie notifications left in shard deques, and Join() drains any in-flight turn before
//     caller-supplied storage unwinds (even when the owner context is killed).
//
class AssistGroup
{
  public:
    static constexpr unsigned kMaxSlots = 64;

    AssistGroup(
        Grid& grid,
        Participants eligible,
        std::span<AssistSlot> slots,
        AssistStep step,
        void* context) noexcept;

    AssistGroup(AssistGroup const&) = delete;
    AssistGroup& operator=(AssistGroup const&) = delete;
    AssistGroup(AssistGroup&&) = delete;
    AssistGroup& operator=(AssistGroup&&) = delete;

    ~AssistGroup();

    // True when the group holds an active scoreboard registration on its Grid. When false (e.g.
    // empty participant mask or all 64 Grid scoreboard slots occupied), TryOffer() returns false
    // cleanly and the owner completes all work locally on slot 0.
    //
    bool Registered() const noexcept { return m_boardSlot >= 0; }

    unsigned SlotCount() const noexcept { return m_slotCount; }
    Participants EligibleParticipants() const noexcept { return m_eligible; }
    bool IsClosing() const noexcept { return m_closed.load(std::memory_order_acquire); }

    // Update the eligible participant mask between rounds when no helper slots are currently
    // offered or running. Returns false if the group is closed, unregistered, active/offered, or
    // the new mask has no valid Grid shards.
    //
    bool UpdateParticipants(Participants eligible) noexcept;

    // True when `slot` is in Free state; acquire-ordered so any partials written by the slot's
    // prior turns are visible to the owner once this returns true.
    //
    bool IsSlotFree(unsigned slot) const noexcept
    {
        assert(slot < m_slotCount);
        return m_slots[slot].IsFree();
    }

    // Offer helper `slot` (1 <= slot < SlotCount()) for bounded turns of up to `maxTurn`.
    // Owner-only. Returns false if `slot` is not Free, the group is closed/unregistered, or no
    // eligible Grid shard exists. Note that if Close() races concurrently from a cancellation
    // callback, an offered slot may briefly execute and retire even when TryOffer() returns false.
    //
    bool TryOffer(
        unsigned slot,
        time::Interval maxTurn,
        AssistWake wake = AssistWake::WakeIdle) noexcept;

    // Revoke a pending offer immediately, or mark a currently running slot to retire at the end
    // of its in-flight turn without renewing. Safe to call from the owner or via Close().
    //
    void Withdraw(unsigned slot) noexcept;

    // Stop all new offers and renewals and withdraw every non-free helper slot. Safe to call from
    // the owner or a cancellation callback whose admission is disabled before Join()/destruction
    // completes; Join() drains any Close() call already in flight on entry.
    //
    void Close() noexcept;

    // Execute one bounded turn directly on the owner's reserved slot 0 inside ThunkScope, using
    // the same Step callback and service-pressure checks. Returns AssistNext::Retire immediately if
    // the group is closing or the owner context is killed so `while (RunOwnerTurn(...) == Again)`
    // loops never livelock after cancellation.
    //
    AssistNext RunOwnerTurn(time::Interval maxTurn, AssistReturnReason* outReason = nullptr) noexcept;

    // Close the group and cooperatively drain any in-flight stealer turns (and any already-entered
    // Close() calls) so caller-owned slot and group storage is safe to destroy on return.
    // Owner-only and non-reentrant; unconditional (drains even if `ctx` is already killed).
    // Passing nullptr resolves `coop::Self()`.
    //
    void Join(Context* ctx = nullptr) noexcept;

    // Kill-aware sibling of Join(): owner-only and non-reentrant. If `ctx` is killed while
    // waiting, immediately closes/withdraws all slots and still drains every in-flight stealer
    // turn before returning WaitStatus::Killed.
    //
    CountdownLatch::WaitStatus JoinKill(Context* ctx = nullptr) noexcept;

    // Sampled group-wide concurrency telemetry.
    //
    uint32_t ActiveHelpers() const noexcept
    {
        return m_activeHelpers.load(std::memory_order_relaxed);
    }
    uint32_t PeakActiveHelpers() const noexcept
    {
        return m_peakActiveHelpers.load(std::memory_order_relaxed);
    }
    uint64_t ObservedShardsMask() const noexcept
    {
        return m_observedShardsMask.load(std::memory_order_relaxed);
    }
    uint32_t DistinctObservedShards() const noexcept
    {
        return static_cast<uint32_t>(
            __builtin_popcountll(m_observedShardsMask.load(std::memory_order_relaxed)));
    }

  private:
    friend class Grid;

    bool HasOfferedSlots() const noexcept
    {
        return m_offeredMask.load(std::memory_order_acquire) != 0 &&
               !m_closed.load(std::memory_order_relaxed);
    }

    int ClaimOfferedSlot(unsigned shard) noexcept;

    AssistReturnReason ExecuteClaimedSlot(
        unsigned slot,
        Context* stealerCtx,
        unsigned shard,
        uint64_t quantumDeadlineTicks,
        bool* outRenewed,
        bool* outWakeSchedulerIdle = nullptr) noexcept;

    Grid&                 m_grid;
    Participants          m_eligible;
    std::atomic<uint64_t> m_eligibleMask{0};
    AssistSlot*           m_slots{nullptr};
    unsigned              m_slotCount{0};
    AssistStep            m_step{nullptr};
    void*                 m_context{nullptr};
    void DrainInFlightClosers() noexcept;

    int                   m_ownerShard{-1};
    int                   m_boardSlot{-1};
    bool                  m_joining{false};
    bool                  m_joined{false};
    std::atomic<bool>     m_closed{false};
    std::atomic<uint32_t> m_closingCallers{0};
    CountdownLatch        m_joinLatch{0};

    alignas(64) std::atomic<uint64_t> m_offeredMask{0};
    std::atomic<uint32_t>             m_claimCursor{0};
    std::atomic<uint32_t>             m_activeHelpers{0};
    std::atomic<uint32_t>             m_peakActiveHelpers{0};
    std::atomic<uint64_t>             m_observedShardsMask{0};
};

inline bool Turn::ShouldReturn() noexcept
{
    if (m_reason != AssistReturnReason::None) [[unlikely]]
    {
        return true;
    }
    if (m_group->IsClosing() || m_slotPtr->IsWithdrawRequested() ||
        (m_hostCtx != nullptr && m_hostCtx->IsKilled()) ||
        (m_hostCoop != nullptr && m_hostCoop->IsShuttingDown())) [[unlikely]]
    {
        m_reason = AssistReturnReason::Withdrawn;
        return true;
    }
    uint32_t const checkIdx = m_checks++;
    if (m_hostCoop != nullptr)
    {
        // On the owner context (slot 0), non-bubble offers, or unoccupied helper shards, allow at
        // least one unit of progress before yielding to pre-existing yielded peers. On a
        // WakeSchedulerIdle slot borrowing an IO-wait bubble shard (LiveUserContextsApprox() > 0),
        // m_allowEntryProgress is false so we yield immediately even on checkIdx == 0 if that user
        // fiber has already become runnable.
        bool const skipEntryYieldedCheck =
            m_hadYieldedPeersAtEntry && checkIdx == 0 && m_allowEntryProgress;
        if (m_hostCoop->HasImmediateIoOrSubmissionPressure() ||
            (!skipEntryYieldedCheck && m_hostCoop->HasRunnableApplicationPeers()))
        {
            m_reason = AssistReturnReason::ServicePressure;
            return true;
        }
    }
    uint64_t const now = detail::HwTicks();
    if (now >= m_effectiveDeadlineTicks)
    {
        m_reason = (m_turnDeadlineTicks <= m_quantumDeadlineTicks)
                       ? AssistReturnReason::TurnBudget
                       : AssistReturnReason::QuantumBudget;
        return true;
    }
    return false;
}

} // end namespace work
} // end namespace coop
