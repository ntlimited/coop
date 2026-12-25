#include "coop/rcu.h"

#include <chrono>
#include <new>
#include <thread>

#include "coop/coordinator.h"
#include "coop/io/handle.h"
#include "coop/io/timeout.h"
#include "coop/time/sleep.h"

namespace coop
{

namespace rcu
{
namespace detail
{

// Isolated onto its own 64-byte cache line so every cooperator's RcuQuiesce() fast path keeps this
// line in Shared (S) L1 state whenever no writer is advancing a grace period. Always positive and
// even (2, 4, 6, ...); bit 0 is reserved in per-slot values to mark online cooperators.
//
alignas(64) std::atomic<uint64_t> g_rcuGlobalEpoch{2};

} // end namespace detail
} // end namespace rcu

namespace
{

constexpr int kSlotsPerChunk = 64;

struct alignas(64) RcuSlot
{
    // 0 = offline / idle / unclaimed; (evenEpoch | 1) = online having observed evenEpoch.
    //
    std::atomic<uint64_t> epoch{0};
    std::atomic<bool>     claimed{false};
};

static_assert(sizeof(RcuSlot) == 64);

struct alignas(64) RcuSlotChunk
{
    RcuSlot                    slots[kSlotsPerChunk];
    std::atomic<RcuSlotChunk*> next{nullptr};
};

alignas(64) std::atomic<int> s_maxSlotBound{0};
alignas(64) RcuSlotChunk     s_inlineChunk{};

RcuSlot* SlotAt(int index) noexcept
{
    assert(index >= 0);
    if (index < kSlotsPerChunk) [[likely]]
    {
        return &s_inlineChunk.slots[index];
    }

    RcuSlotChunk* chunk = s_inlineChunk.next.load(std::memory_order_acquire);
    int offset = index - kSlotsPerChunk;
    while (offset >= kSlotsPerChunk)
    {
        assert(chunk != nullptr);
        chunk = chunk->next.load(std::memory_order_acquire);
        offset -= kSlotsPerChunk;
    }
    assert(chunk != nullptr);
    return &chunk->slots[offset];
}

int AcquireRcuSlot(RcuSlot*& slotOut) noexcept
{
    RcuSlotChunk* chunk = &s_inlineChunk;
    int baseIndex = 0;

    while (true)
    {
        for (int i = 0; i < kSlotsPerChunk; ++i)
        {
            RcuSlot& slot = chunk->slots[i];
            if (!slot.claimed.load(std::memory_order_relaxed) &&
                !slot.claimed.exchange(true, std::memory_order_acq_rel))
            {
                int const idx = baseIndex + i;
                int prevBound = s_maxSlotBound.load(std::memory_order_relaxed);
                while (idx + 1 > prevBound &&
                       !s_maxSlotBound.compare_exchange_weak(
                           prevBound, idx + 1,
                           std::memory_order_release,
                           std::memory_order_relaxed))
                {
                }
                slotOut = &slot;
                return idx;
            }
        }

        RcuSlotChunk* next = chunk->next.load(std::memory_order_acquire);
        if (next == nullptr)
        {
            auto* allocated = new RcuSlotChunk();
            RcuSlotChunk* expected = nullptr;
            if (chunk->next.compare_exchange_strong(
                    expected, allocated,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire))
            {
                next = allocated;
            }
            else
            {
                delete allocated;
                next = expected;
            }
        }
        chunk = next;
        baseIndex += kSlotsPerChunk;
    }
}

uint64_t AdvanceGlobalEpoch() noexcept
{
    // Full barrier before advancing ensures the caller's pointer unlink store is globally ordered
    // ahead of the new grace epoch that active cooperators will subsequently observe.
    //
    std::atomic_thread_fence(std::memory_order_seq_cst);
    uint64_t const target =
        rcu::detail::g_rcuGlobalEpoch.fetch_add(2, std::memory_order_acq_rel) + 2;
    std::atomic_thread_fence(std::memory_order_seq_cst);
    return target;
}

uint64_t ComputeCompletedGraceEpoch() noexcept
{
    std::atomic_thread_fence(std::memory_order_seq_cst);

    uint64_t minActive = rcu::detail::g_rcuGlobalEpoch.load(std::memory_order_acquire);
    int const bound = s_maxSlotBound.load(std::memory_order_acquire);
    if (bound <= 0)
    {
        return minActive;
    }

    RcuSlotChunk* chunk = &s_inlineChunk;
    int scanned = 0;
    while (chunk != nullptr && scanned < bound)
    {
        int const limit = (bound - scanned < kSlotsPerChunk) ? (bound - scanned) : kSlotsPerChunk;
        for (int i = 0; i < limit; ++i)
        {
            uint64_t const val = chunk->slots[i].epoch.load(std::memory_order_acquire);
            if (val == 0)
            {
                continue;
            }
            uint64_t const observed = val & ~uint64_t(1);
            if (observed < minActive)
            {
                minActive = observed;
            }
        }
        scanned += limit;
        chunk = chunk->next.load(std::memory_order_acquire);
    }

    return minActive;
}

size_t ReclaimEligibleEntries(
    rcu::RetireEntry*& headRef,
    rcu::RetireEntry*& tailRef,
    size_t& countRef,
    uint64_t completedEpoch) noexcept
{
    rcu::RetireEntry* batch = headRef;
    rcu::RetireEntry* remaining = batch;
    rcu::RetireEntry* last = nullptr;
    size_t reclaimed = 0;

    while (remaining != nullptr && remaining->m_graceEpoch <= completedEpoch)
    {
        last = remaining;
        remaining = remaining->m_next;
        ++reclaimed;
    }

    if (last == nullptr)
    {
        return 0;
    }

    // Detach the admitted batch before invoking callbacks so reentrant Retire() or PollReclaim()
    // calls inside a destructor observe a consistent live queue.
    //
    headRef = remaining;
    if (remaining == nullptr)
    {
        tailRef = nullptr;
    }
    last->m_next = nullptr;
    countRef -= reclaimed;

    while (batch != nullptr)
    {
        rcu::RetireEntry* next = batch->m_next;
        batch->m_reclaim(batch);
        batch = next;
    }

    return reclaimed;
}

} // end anonymous namespace

void Cooperator::RcuRegister() noexcept
{
    assert(m_rcuSlot < 0 && "Cooperator already registered in RCU slot table");
    RcuSlot* slot = nullptr;
    m_rcuSlot = AcquireRcuSlot(slot);
    uint64_t const global = rcu::detail::g_rcuGlobalEpoch.load(std::memory_order_acquire);
    m_rcuLocalEpoch = global;
    slot->epoch.store(global | 1ULL, std::memory_order_seq_cst);
    std::atomic_thread_fence(std::memory_order_seq_cst);
}

void Cooperator::RcuUnregister() noexcept
{
    if (m_rcuSlot >= 0)
    {
        RcuSlot* slot = SlotAt(m_rcuSlot);
        slot->epoch.store(0ULL, std::memory_order_seq_cst);
        slot->claimed.store(false, std::memory_order_release);
        m_rcuSlot = -1;
        m_rcuLocalEpoch = 0;
    }

    if (m_rcuRetireHead != nullptr)
    {
        uint64_t const completed = ComputeCompletedGraceEpoch();
        (void)ReclaimEligibleEntries(
            m_rcuRetireHead, m_rcuRetireTail, m_rcuRetireCount, completed);
    }
}

[[gnu::noinline]] void Cooperator::RcuQuiesceSlow(uint64_t /*observedHint*/) noexcept
{
    // Acquire-load the authoritative global epoch so observing >= target synchronizes-with the
    // writer's AdvanceGlobalEpoch() release before any subsequent rcu::Guard runs on this thread.
    //
    uint64_t const global = rcu::detail::g_rcuGlobalEpoch.load(std::memory_order_acquire);
    m_rcuLocalEpoch = global;
    if (m_rcuSlot >= 0) [[likely]]
    {
        // Release semantics order all prior rcu::Guard accesses on this cooperator ahead of a
        // reclaimer's acquire observation of (global | 1).
        //
        SlotAt(m_rcuSlot)->epoch.store(global | 1ULL, std::memory_order_release);
    }
}

void Cooperator::RcuOffline() noexcept
{
    if (m_rcuSlot >= 0) [[likely]]
    {
        SlotAt(m_rcuSlot)->epoch.store(0ULL, std::memory_order_seq_cst);
    }
}

void Cooperator::RcuOnline() noexcept
{
    uint64_t const global = rcu::detail::g_rcuGlobalEpoch.load(std::memory_order_acquire);
    m_rcuLocalEpoch = global;
    if (m_rcuSlot >= 0) [[likely]]
    {
        SlotAt(m_rcuSlot)->epoch.store(global | 1ULL, std::memory_order_seq_cst);
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
}

void Cooperator::RcuReclaimCompleted() noexcept
{
    if (m_rcuRetireHead == nullptr)
    {
        return;
    }
    uint64_t const completed = ComputeCompletedGraceEpoch();
    if (m_rcuRetireHead->m_graceEpoch <= completed)
    {
        (void)ReclaimEligibleEntries(
            m_rcuRetireHead, m_rcuRetireTail, m_rcuRetireCount, completed);
    }
}

void Cooperator::RcuTeardown() noexcept
{
    if (m_rcuSlot >= 0)
    {
        RcuUnregister();
    }

    Cooperator* const caller = Cooperator::thread_cooperator;
    while (m_rcuRetireHead != nullptr)
    {
        // When ~Cooperator() of `this` runs ON another live cooperator `caller`, `caller`'s own
        // RCU slot may still predate `this`'s final retirements. Advance `caller` cooperatively
        // instead of sleeping its OS thread in a non-quiescing loop that would self-deadlock.
        //
        if (caller != nullptr && caller != this)
        {
            if (coop::CanYield())
            {
                caller->Scheduled()->Yield(true);
            }
            else if (caller->Scheduled() == nullptr &&
                     caller->NoYieldDepth() == 0 &&
                     !detail::InThunk())
            {
                caller->RcuQuiesce();
            }
        }

        uint64_t const completed = ComputeCompletedGraceEpoch();
        (void)ReclaimEligibleEntries(
            m_rcuRetireHead, m_rcuRetireTail, m_rcuRetireCount, completed);
        if (m_rcuRetireHead != nullptr)
        {
            constexpr auto kBackoff = std::chrono::microseconds(50);
            if (caller != nullptr && caller != this && coop::CanYield())
            {
                Context* callerCtx = caller->Scheduled();
                if (!callerCtx->IsKilled())
                {
                    (void)time::Sleep(callerCtx, kBackoff);
                }
                else if (caller->VirtualTime())
                {
                    callerCtx->Yield(true);
                }
                else
                {
                    Coordinator timerCoord;
                    io::Handle timerHandle(callerCtx, caller->GetUring(), &timerCoord);
                    if (io::Timeout(timerHandle, kBackoff))
                    {
                        (void)timerHandle.Wait();
                    }
                    else
                    {
                        callerCtx->Yield(true);
                    }
                }
            }
            else
            {
                std::this_thread::sleep_for(kBackoff);
            }
        }
    }
}

namespace rcu
{

void Retire(RetireEntry* entry) noexcept
{
    if (entry == nullptr)
    {
        return;
    }
    assert(entry->m_reclaim != nullptr && "rcu::Retire requires a non-null m_reclaim callback");
    Cooperator* co = Cooperator::thread_cooperator;
    assert(co != nullptr && "rcu::Retire requires an active Cooperator thread");

    entry->m_graceEpoch = AdvanceGlobalEpoch();
    entry->m_next = nullptr;

    if (co->m_rcuRetireTail != nullptr)
    {
        co->m_rcuRetireTail->m_next = entry;
    }
    else
    {
        co->m_rcuRetireHead = entry;
    }
    co->m_rcuRetireTail = entry;
    ++co->m_rcuRetireCount;
}

void RetireBatch(RetireEntry* head, RetireEntry* tail, size_t count) noexcept
{
    if (head == nullptr || count == 0)
    {
        return;
    }
    assert(tail != nullptr);
    Cooperator* co = Cooperator::thread_cooperator;
    assert(co != nullptr && "rcu::RetireBatch requires an active Cooperator thread");

    uint64_t const target = AdvanceGlobalEpoch();
    for (RetireEntry* cur = head; cur != nullptr; cur = cur->m_next)
    {
        assert(cur->m_reclaim != nullptr);
        cur->m_graceEpoch = target;
        if (cur == tail)
        {
            break;
        }
    }
    tail->m_next = nullptr;

    if (co->m_rcuRetireTail != nullptr)
    {
        co->m_rcuRetireTail->m_next = head;
    }
    else
    {
        co->m_rcuRetireHead = head;
    }
    co->m_rcuRetireTail = tail;
    co->m_rcuRetireCount += count;
}

size_t PollReclaim() noexcept
{
    Cooperator* co = Cooperator::thread_cooperator;
    assert(co != nullptr && "rcu::PollReclaim requires an active Cooperator thread");
    coop::detail::AssertYieldAllowed(co, "rcu::PollReclaim");

    co->RcuQuiesce();
    if (co->m_rcuRetireHead == nullptr)
    {
        return 0;
    }

    uint64_t const completed = ComputeCompletedGraceEpoch();
    return ReclaimEligibleEntries(
        co->m_rcuRetireHead, co->m_rcuRetireTail, co->m_rcuRetireCount, completed);
}

size_t ReclaimCompleted() noexcept
{
    Cooperator* co = Cooperator::thread_cooperator;
    if (co == nullptr || co->m_rcuRetireHead == nullptr)
    {
        return 0;
    }

    uint64_t const completed = ComputeCompletedGraceEpoch();
    if (co->m_rcuRetireHead->m_graceEpoch > completed)
    {
        return 0;
    }
    return ReclaimEligibleEntries(
        co->m_rcuRetireHead, co->m_rcuRetireTail, co->m_rcuRetireCount, completed);
}

size_t PendingCount() noexcept
{
    Cooperator const* co = Cooperator::thread_cooperator;
    assert(co != nullptr && "rcu::PendingCount requires an active Cooperator thread");
    return co->RcuPendingCount();
}

void Synchronize(Context* ctx) noexcept
{
    assert(ctx != nullptr && "rcu::Synchronize requires a non-null Context");
    Cooperator* co = ctx->GetCooperator();
    assert(co != nullptr && co == Cooperator::thread_cooperator &&
           "rcu::Synchronize must run on ctx's owning Cooperator thread");
    coop::detail::AssertYieldAllowed(co, "rcu::Synchronize");

    uint64_t const target = AdvanceGlobalEpoch();
    co->RcuQuiesce();
    if (ComputeCompletedGraceEpoch() >= target)
    {
        return;
    }

    for (int spin = 0; spin < 4; ++spin)
    {
        ctx->Yield(true);
        co->RcuQuiesce();
        if (ComputeCompletedGraceEpoch() >= target)
        {
            return;
        }
    }

    constexpr auto kBackoff = std::chrono::microseconds(50);
    while (ComputeCompletedGraceEpoch() < target)
    {
        if (!ctx->IsKilled())
        {
            (void)time::Sleep(ctx, kBackoff);
        }
        else if (co->VirtualTime())
        {
            ctx->Yield(true);
        }
        else
        {
            // Preserve unconditional cooperative sleep semantics even on killed contexts during
            // destructor / teardown reclamation paths.
            //
            Coordinator timerCoord;
            io::Handle timerHandle(ctx, co->GetUring(), &timerCoord);
            if (io::Timeout(timerHandle, kBackoff))
            {
                (void)timerHandle.Wait();
            }
            else
            {
                ctx->Yield(true);
            }
        }
        co->RcuQuiesce();
    }
}

uint64_t CurrentEpoch() noexcept
{
    return detail::g_rcuGlobalEpoch.load(std::memory_order_acquire);
}

uint64_t CompletedEpoch() noexcept
{
    return ComputeCompletedGraceEpoch();
}

} // end namespace rcu
} // end namespace coop
