#include "assist.h"

#include <algorithm>
#include <cassert>

#include "coop/detail/doorbell.h"
#include "coop/self.h"
#include "coop/thunk.h"
#include "grid.h"

namespace coop
{
namespace work
{

AssistGroup::AssistGroup(
    Grid& grid,
    Participants eligible,
    std::span<AssistSlot> slots,
    AssistStep step,
    void* context) noexcept
: m_grid(grid)
, m_eligible(eligible)
, m_slots(slots.data())
, m_slotCount(static_cast<unsigned>(
      slots.size() <= kMaxSlots ? slots.size() : kMaxSlots))
, m_step(step)
, m_context(context)
{
    assert(m_step != nullptr && "AssistGroup requires a non-null AssistStep callback");
    assert(m_slotCount >= 1 && "AssistGroup requires at least slot 0 for the owner");
    assert(slots.size() <= kMaxSlots && "AssistGroup supports at most 64 slots");

    for (unsigned i = 0; i < m_slotCount; ++i)
    {
        m_slots[i].m_state.store(AssistSlot::kFree, std::memory_order_relaxed);
        m_slots[i].m_lastReturnReason = AssistReturnReason::None;
        m_slots[i].m_wakeSchedulerIdle = false;
        m_slots[i].m_offers = 0;
        m_slots[i].m_withdrawals = 0;
        m_slots[i].m_turns = 0;
        m_slots[i].m_renewals = 0;
        m_slots[i].m_lastShard = UINT_MAX;
        m_slots[i].m_turnBudgetTicks = 0;
        m_slots[i].m_offeredAtTicks = 0;
        m_slots[i].m_firstEntryDelayTicks = 0;
        m_slots[i].m_lastOfferDelayTicks = 0;
        m_slots[i].m_busyTicks = 0;
    }

    Cooperator* const caller = Cooperator::thread_cooperator;
    if (caller && caller->m_participation && caller->m_participation->grid == &m_grid)
    {
        m_ownerShard = caller->m_participation->shard;
    }

    int const gridSize = m_grid.Size();
    uint64_t const validGridMask =
        gridSize <= 0 ? 0ULL
                      : (gridSize >= 64 ? ~uint64_t{0} : ((uint64_t{1} << gridSize) - 1ULL));
    m_eligible.mask &= validGridMask;
    m_eligibleMask.store(m_eligible.mask, std::memory_order_release);

    if (m_slotCount > 1 && m_eligible.mask != 0)
    {
        m_boardSlot = m_grid.RegisterAssistGroup(this, m_eligible.mask);
    }
}

AssistGroup::~AssistGroup()
{
    if (!m_joined)
    {
        assert(false && "AssistGroup destroyed without calling Join() or JoinKill()");
        // Release fallback: even if miscalled inside a thunk or without a live Context, drain all
        // board references and concurrent Close() callers before stack storage unwinds.
        Close();
        if (m_boardSlot >= 0)
        {
            int const boardSlot = m_boardSlot;
            m_boardSlot = -1;
            if (!m_grid.BeginUnregisterAssistGroup(boardSlot, this))
            {
                Context* const waiter = coop::detail::InThunk() ? nullptr : Self();
                if (waiter != nullptr)
                {
                    m_joinLatch.Wait(waiter);
                }
                else
                {
                    while (!m_joinLatch.IsReady())
                    {
                        coop::detail::WakePause();
                    }
                }
            }
        }
        DrainInFlightClosers();
        m_joined = true;
    }
}

bool AssistGroup::UpdateParticipants(Participants eligible) noexcept
{
    if (m_boardSlot < 0 || m_closed.load(std::memory_order_acquire) ||
        m_offeredMask.load(std::memory_order_acquire) != 0 ||
        m_activeHelpers.load(std::memory_order_acquire) != 0)
    {
        return false;
    }
    for (unsigned s = 1; s < m_slotCount; ++s)
    {
        if (!m_slots[s].IsFree())
        {
            return false;
        }
    }
    int const gridSize = m_grid.Size();
    uint64_t const validGridMask =
        gridSize <= 0 ? 0ULL
                      : (gridSize >= 64 ? ~uint64_t{0} : ((uint64_t{1} << gridSize) - 1ULL));
    uint64_t const masked = eligible.mask & validGridMask;
    if (masked == 0)
    {
        return false;
    }
    m_eligible.mask = masked;
    m_eligibleMask.store(masked, std::memory_order_seq_cst);
    m_grid.UpdateAssistParticipants(m_boardSlot, masked);
    return true;
}

bool AssistGroup::TryOffer(
    unsigned slot,
    time::Interval maxTurn,
    AssistWake wake) noexcept
{
    if (slot == 0 || slot >= m_slotCount || m_boardSlot < 0 ||
        m_closed.load(std::memory_order_acquire))
    {
        return false;
    }

    AssistSlot& s = m_slots[slot];
    if (s.m_state.load(std::memory_order_acquire) != AssistSlot::kFree)
    {
        return false;
    }

    uint64_t const budgetTicks = detail::HwTicksForInterval(maxTurn);
    s.m_turnBudgetTicks = budgetTicks > 0 ? budgetTicks : 1;
    s.m_offeredAtTicks = detail::HwTicks();
    s.m_lastReturnReason = AssistReturnReason::None;
    s.m_wakeSchedulerIdle = (wake == AssistWake::WakeSchedulerIdle);
    ++s.m_offers;

    // seq_cst store pairs with Close()'s seq_cst m_closed store + Withdraw()'s seq_cst m_state
    // load so a racing Close() and TryOffer() cannot both miss each other.
    s.m_state.store(AssistSlot::kOffered, std::memory_order_seq_cst);
    uint64_t const bit = uint64_t{1} << slot;
    m_offeredMask.fetch_or(bit, std::memory_order_seq_cst);

    if (m_closed.load(std::memory_order_seq_cst)) [[unlikely]]
    {
        Withdraw(slot);
        return false;
    }

    if (wake == AssistWake::WakeIdle || wake == AssistWake::WakeSchedulerIdle)
    {
        bool const requireIdle = (wake == AssistWake::WakeSchedulerIdle);
        uint64_t const selfBit =
            (m_ownerShard >= 0 && m_ownerShard < 64) ? (uint64_t{1} << m_ownerShard) : 0ULL;
        size_t woken = 0;
        if ((m_eligible.mask & ~selfBit) != 0)
        {
            woken = m_grid.WakeEligiblePeers(m_ownerShard, m_eligible.mask, 1, requireIdle);
        }
        if (woken == 0 && selfBit != 0 && (m_eligible.mask & selfBit) != 0)
        {
            if (Cooperator* const caller = Cooperator::thread_cooperator;
                caller && caller->m_participation && caller->m_participation->grid == &m_grid)
            {
                caller->m_participation->doorbell.Release(nullptr, /*schedule=*/false);
            }
        }
    }
    return true;
}

void AssistGroup::Withdraw(unsigned slot) noexcept
{
    if (slot == 0 || slot >= m_slotCount)
    {
        return;
    }

    uint64_t const bit = uint64_t{1} << slot;
    m_offeredMask.fetch_and(~bit, std::memory_order_acq_rel);

    AssistSlot& s = m_slots[slot];
    uint8_t cur = s.m_state.load(std::memory_order_seq_cst);
    for (;;)
    {
        if (cur == AssistSlot::kFree || cur == AssistSlot::kRunningWithdraw)
        {
            return;
        }
        if (cur == AssistSlot::kWithdrawing)
        {
            coop::detail::WakePause();
            cur = s.m_state.load(std::memory_order_acquire);
            continue;
        }
        if (cur == AssistSlot::kOffered)
        {
            if (s.m_state.compare_exchange_weak(
                    cur,
                    AssistSlot::kWithdrawing,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire))
            {
                ++s.m_withdrawals;
                s.m_lastReturnReason = AssistReturnReason::Withdrawn;
                s.m_state.store(AssistSlot::kFree, std::memory_order_release);
                return;
            }
            continue;
        }
        if (cur == AssistSlot::kRunning)
        {
            if (s.m_state.compare_exchange_weak(
                    cur,
                    AssistSlot::kRunningWithdraw,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire))
            {
                return;
            }
            continue;
        }
    }
}

void AssistGroup::Close() noexcept
{
    m_closingCallers.fetch_add(1, std::memory_order_acq_rel);
    m_closed.store(true, std::memory_order_seq_cst);
    m_offeredMask.store(0, std::memory_order_seq_cst);
    for (unsigned slot = 1; slot < m_slotCount; ++slot)
    {
        Withdraw(slot);
    }
    m_closingCallers.fetch_sub(1, std::memory_order_acq_rel);
}

void AssistGroup::DrainInFlightClosers() noexcept
{
    while (m_closingCallers.load(std::memory_order_acquire) != 0)
    {
        coop::detail::WakePause();
    }
}

AssistNext AssistGroup::RunOwnerTurn(
    time::Interval maxTurn,
    AssistReturnReason* outReason) noexcept
{
    coop::detail::ThunkScope inThunk;
    Cooperator* const hostCoop = Cooperator::thread_cooperator;
    Context* const hostCtx = Self();
    unsigned const shard =
        m_ownerShard >= 0 ? static_cast<unsigned>(m_ownerShard) : Turn::kOwnerOutsideGrid;
    bool const hadYieldedPeers =
        hostCoop != nullptr && hostCoop->HasRunnableApplicationPeers();

    uint64_t const startTicks = detail::HwTicks();
    uint64_t const budgetTicks = std::max<uint64_t>(1, detail::HwTicksForInterval(maxTurn));
    uint64_t const turnDeadline = startTicks + budgetTicks;

    AssistSlot& s0 = m_slots[0];
    ++s0.m_turns;
    s0.m_lastShard = shard;

    Turn turn(this, &s0, hostCoop, hostCtx, 0, shard, turnDeadline, UINT64_MAX, hadYieldedPeers);
    AssistNext next = m_step(m_context, turn);
    uint64_t const endTicks = detail::HwTicks();
    if (endTicks > startTicks)
    {
        s0.m_busyTicks += (endTicks - startTicks);
    }
    AssistReturnReason const reason =
        (turn.ReturnReason() != AssistReturnReason::None)
            ? turn.ReturnReason()
            : (next == AssistNext::Retire ? AssistReturnReason::Completed
                                          : AssistReturnReason::TurnBudget);
    // Prevent `while (group.RunOwnerTurn(...) == Again)` livelock when the group is closed or the
    // owner fiber has been killed.
    if (reason == AssistReturnReason::Withdrawn)
    {
        next = AssistNext::Retire;
    }
    s0.m_lastReturnReason = reason;
    if (outReason)
    {
        *outReason = reason;
    }
    return next;
}

void AssistGroup::Join(Context* ctx) noexcept
{
    if (m_joined)
    {
        return;
    }
    assert(!m_joining && "AssistGroup::Join is owner-only and non-reentrant");
    coop::detail::AssertNotInThunk();
    m_joining = true;
    Close();
    if (m_boardSlot >= 0)
    {
        int const boardSlot = m_boardSlot;
        m_boardSlot = -1;
        if (!m_grid.BeginUnregisterAssistGroup(boardSlot, this))
        {
            Context* const waiter = ctx ? ctx : Self();
            assert(waiter != nullptr &&
                   "AssistGroup::Join with active remote turns requires a cooperator Context");
            if (waiter != nullptr)
            {
                m_joinLatch.Wait(waiter);
            }
            else
            {
                while (!m_joinLatch.IsReady())
                {
                    coop::detail::WakePause();
                }
            }
        }
    }
    DrainInFlightClosers();
    m_joined = true;
}

CountdownLatch::WaitStatus AssistGroup::JoinKill(Context* ctx) noexcept
{
    Context* const waiter = ctx ? ctx : Self();
    if (m_joined)
    {
        return (waiter && waiter->IsKilled()) ? CountdownLatch::WaitStatus::Killed
                                              : CountdownLatch::WaitStatus::Completed;
    }
    assert(!m_joining && "AssistGroup::JoinKill is owner-only and non-reentrant");
    coop::detail::AssertNotInThunk();
    m_joining = true;
    Close();
    CountdownLatch::WaitStatus status = CountdownLatch::WaitStatus::Completed;
    if (m_boardSlot >= 0)
    {
        int const boardSlot = m_boardSlot;
        m_boardSlot = -1;
        if (!m_grid.BeginUnregisterAssistGroup(boardSlot, this))
        {
            assert(waiter != nullptr &&
                   "AssistGroup::JoinKill with active remote turns requires a cooperator Context");
            if (waiter != nullptr)
            {
                status = m_joinLatch.WaitKill(
                    waiter,
                    +[](void* raw, CountdownLatch::WaitStatus) noexcept
                    {
                        static_cast<AssistGroup*>(raw)->Close();
                    },
                    this);
            }
            else
            {
                while (!m_joinLatch.IsReady())
                {
                    coop::detail::WakePause();
                }
            }
        }
        else if (waiter && waiter->IsKilled())
        {
            status = CountdownLatch::WaitStatus::Killed;
        }
    }
    else if (waiter && waiter->IsKilled())
    {
        status = CountdownLatch::WaitStatus::Killed;
    }
    DrainInFlightClosers();
    m_joined = true;
    return status;
}

int AssistGroup::ClaimOfferedSlot(unsigned shard) noexcept
{
    if (shard >= 64 || m_closed.load(std::memory_order_acquire))
    {
        return -1;
    }

    uint64_t mask = m_offeredMask.load(std::memory_order_acquire) & ~uint64_t{1};
    if (mask == 0)
    {
        return -1;
    }
    // Load m_eligibleMask AFTER observing m_offeredMask != 0: TryOffer publishes m_offeredMask
    // with seq_cst after any preceding UpdateParticipants' seq_cst m_eligibleMask store, so a
    // stealer that pinned the board slot under an older round's mask cannot claim an offer after
    // being excluded from the new round.
    if ((m_eligibleMask.load(std::memory_order_acquire) & (uint64_t{1} << shard)) == 0)
    {
        return -1;
    }

    uint32_t const rot = m_claimCursor.fetch_add(1, std::memory_order_relaxed) & 63u;
    while (mask != 0)
    {
        uint64_t const shifted = (rot == 0) ? mask : ((mask >> rot) | (mask << (64u - rot)));
        unsigned const bitOffset = static_cast<unsigned>(__builtin_ctzll(shifted));
        unsigned const slot = (bitOffset + rot) & 63u;
        uint64_t const bit = uint64_t{1} << slot;
        mask &= ~bit;
        if (slot == 0 || slot >= m_slotCount)
        {
            continue;
        }

        m_offeredMask.fetch_and(~bit, std::memory_order_acq_rel);
        uint8_t expected = AssistSlot::kOffered;
        if (m_slots[slot].m_state.compare_exchange_strong(
                expected,
                AssistSlot::kRunning,
                std::memory_order_acq_rel,
                std::memory_order_acquire))
        {
            return static_cast<int>(slot);
        }
    }
    return -1;
}

AssistReturnReason AssistGroup::ExecuteClaimedSlot(
    unsigned slot,
    Context* stealerCtx,
    unsigned shard,
    uint64_t quantumDeadlineTicks,
    bool* outRenewed,
    bool* outWakeSchedulerIdle) noexcept
{
    if (outRenewed)
    {
        *outRenewed = false;
    }
    AssistSlot& s = m_slots[slot];
    bool const wakeSchedulerIdle = s.m_wakeSchedulerIdle;
    if (outWakeSchedulerIdle)
    {
        *outWakeSchedulerIdle = wakeSchedulerIdle;
    }
    Cooperator* const hostCoop =
        stealerCtx ? stealerCtx->GetCooperator() : Cooperator::thread_cooperator;
    bool const hadYieldedPeers =
        hostCoop != nullptr && hostCoop->HasRunnableApplicationPeers();
    bool const allowEntryProgress =
        !wakeSchedulerIdle || hostCoop == nullptr || hostCoop->LiveUserContextsApprox() == 0;

    uint64_t const startTicks = detail::HwTicks();
    uint64_t const delay = startTicks > s.m_offeredAtTicks ? (startTicks - s.m_offeredAtTicks) : 0;
    s.m_lastOfferDelayTicks = delay;
    if (s.m_turns == 0)
    {
        s.m_firstEntryDelayTicks = delay;
    }
    ++s.m_turns;
    s.m_lastShard = shard;

    if (shard < 64)
    {
        m_observedShardsMask.fetch_or(uint64_t{1} << shard, std::memory_order_relaxed);
    }

    uint32_t const activeNow = m_activeHelpers.fetch_add(1, std::memory_order_relaxed) + 1;
    uint32_t prevPeak = m_peakActiveHelpers.load(std::memory_order_relaxed);
    while (activeNow > prevPeak &&
           !m_peakActiveHelpers.compare_exchange_weak(
               prevPeak, activeNow, std::memory_order_relaxed, std::memory_order_relaxed))
    {
    }

    uint64_t const turnDeadline = startTicks + s.m_turnBudgetTicks;
    AssistNext disposition = AssistNext::Retire;
    AssistReturnReason reason = AssistReturnReason::Completed;
    {
        coop::detail::ThunkScope inThunk;
        Turn turn(
            this,
            &s,
            hostCoop,
            stealerCtx,
            slot,
            shard,
            turnDeadline,
            quantumDeadlineTicks,
            hadYieldedPeers,
            allowEntryProgress);
        disposition = m_step(m_context, turn);
        reason = turn.ReturnReason();
    }

    uint64_t const endTicks = detail::HwTicks();
    if (endTicks > startTicks)
    {
        s.m_busyTicks += (endTicks - startTicks);
    }

    m_activeHelpers.fetch_sub(1, std::memory_order_relaxed);

    // Even if this host stealer is shutting down, a still-open group must re-offer an `Again` slot
    // (unless the owner withdrew it) so another live eligible shard can take over instead of
    // silently shrinking the group's helper width.
    if (disposition == AssistNext::Again && !m_closed.load(std::memory_order_acquire))
    {
        AssistReturnReason const savedReason =
            (reason != AssistReturnReason::None) ? reason : AssistReturnReason::TurnBudget;
        s.m_lastReturnReason = savedReason;
        s.m_offeredAtTicks = endTicks;
        ++s.m_renewals;
        uint8_t expected = AssistSlot::kRunning;
        if (s.m_state.compare_exchange_strong(
                expected,
                AssistSlot::kOffered,
                std::memory_order_acq_rel,
                std::memory_order_acquire))
        {
            uint64_t const bit = uint64_t{1} << slot;
            m_offeredMask.fetch_or(bit, std::memory_order_seq_cst);
            if (m_closed.load(std::memory_order_seq_cst)) [[unlikely]]
            {
                Withdraw(slot);
                return AssistReturnReason::Withdrawn;
            }
            if (outRenewed)
            {
                *outRenewed = true;
            }
            return savedReason;
        }
        // Owner called Withdraw(slot) while we ran (`expected == kRunningWithdraw`): roll back the
        // tentative renewal increment while we still own `s` exclusively and retire below.
        --s.m_renewals;
    }

    // Atomically transition out of kRunning / kRunningWithdraw into kWithdrawing so any concurrent
    // Withdraw() that arrived before terminal retirement is counted once regardless of whether the
    // callback returned Again or Retire.
    uint8_t const prevState =
        s.m_state.exchange(AssistSlot::kWithdrawing, std::memory_order_acq_rel);
    if (prevState == AssistSlot::kRunningWithdraw || disposition == AssistNext::Again)
    {
        ++s.m_withdrawals;
        reason = AssistReturnReason::Withdrawn;
    }
    else if (reason == AssistReturnReason::None)
    {
        reason = AssistReturnReason::Completed;
    }

    s.m_lastReturnReason = reason;
    s.m_state.store(AssistSlot::kFree, std::memory_order_release);
    return reason;
}

} // end namespace work
} // end namespace coop
