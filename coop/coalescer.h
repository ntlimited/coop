#pragma once

#include <cassert>
#include <cerrno>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>

#include "coop/context.h"
#include "coop/coordinate_with.h"
#include "coop/coordinator.h"
#include "coop/detail/embedded_list.h"
#include "coop/self.h"

namespace coop
{

// Outcome of a Coalescer::Execute or Coalescer::ExecuteKill call.
//
// Distinguishes pre-adoption cancellation from post-adoption completion and carries the per-slot
// integer status stamped by the batch leader. Truthy when the slot was executed in a batch and
// finished with a non-negative status code.
//
struct CoalesceResult
{
    int  m_status{0};
    bool m_executed{false};
    bool m_led{false};

    explicit operator bool() const noexcept
    {
        return m_executed && m_status >= 0;
    }

    // Per-slot status stamped by the batch leader (defaults to 0), or -ECANCELED when ExecuteKill
    // unlinked the slot before any leader adopted it.
    //
    int Status() const noexcept { return m_status; }

    // True when a batch leader adopted and processed this slot. A follower killed after adoption
    // must drain completion before unwinding its stack frame, so its operation still commits as
    // part of the in-flight batch and returns Executed() == true (while ctx->IsKilled() remains
    // set on the calling context).
    //
    bool Executed() const noexcept { return m_executed; }

    // True when ExecuteKill aborted the wait before any leader adopted the slot. When true, the
    // caller's payload was never visited and its stack frame was unlinked in O(1).
    //
    bool Killed() const noexcept { return !m_executed; }

    // True when this caller executed the leader callback for its cohort.
    //
    bool Led() const noexcept { return m_led; }
};

namespace detail
{

template<typename Payload>
struct CoalescerSlotStorage
{
    template<typename... Args>
        requires std::constructible_from<Payload, Args...>
    explicit CoalescerSlotStorage(Args&&... args)
    : m_payload(std::forward<Args>(args)...)
    {
    }

    Payload& Data() noexcept { return m_payload; }
    Payload const& Data() const noexcept { return m_payload; }

  protected:
    Payload m_payload;
};

template<>
struct CoalescerSlotStorage<void>
{
    CoalescerSlotStorage() = default;
};

} // end namespace detail

// Coalescer<Payload>: zero-allocation, single-cooperator group-commit and flat-combining primitive.
//
// When M contexts on a cooperator contend on a batchable operation (for example scatter-gather log
// appends followed by Fsync, shared buffer flushes, or batched state transitions), serializing
// through a plain Coordinator wakes contexts one at a time and issues M serial operations. A
// Coalescer instead elects the first arrival as active batch leader while concurrent arrivals park
// stack-resident Slot nodes on an intrusive FIFO pending list. When the active batch finishes, the
// leader bulk-releases all adopted followers with schedule=false and hands the leadership baton to
// the head of the newly accumulated pending list, which detaches the entire waiting cohort in O(1)
// and services all entries in a single batch. Handing leadership to the next cohort head lets each
// caller return as soon as its own cohort completes rather than looping indefinitely under load.
//
// Kill safety and stack-frame lifetime:
//   Each caller owns its Slot on its own stack frame. Two distinct regimes govern cancellation in
//   ExecuteKill:
//     1. Killed while Pending (not yet adopted into an active leader's cohort): the waiter unlinks
//        its Slot from the pending FIFO in O(1) and returns Killed() immediately; if it had just
//        received the leadership baton while runnable, it passes the baton to the next pending
//        waiter (or clears m_busy) before returning. Its stack frame is never touched again.
//     2. Killed after Adopted (an active leader already detached the Slot into its in-flight batch
//        and may be reading Data() or writing SetStatus() across an IO suspension point): just like
//        io::Handle's teardown Flash, ExecuteKill drains m_done.Acquire(ctx) unconditionally before
//        returning so the leader never references an unwound follower stack frame.
//
template<typename Payload = void>
struct Coalescer
{
    enum class SlotState : uint8_t
    {
        Pending,
        Leading,
        Adopted,
        Completed,
    };

    struct Slot
    : EmbeddedListHookups<Slot>
    , detail::CoalescerSlotStorage<Payload>
    {
        using Storage = detail::CoalescerSlotStorage<Payload>;

        template<typename... Args>
            requires (std::is_void_v<Payload> ? (sizeof...(Args) == 0)
                                              : std::constructible_from<Payload, Args...>)
        explicit Slot(Args&&... args)
        : Storage(std::forward<Args>(args)...)
        {
        }

        Slot(Slot const&) = delete;
        Slot& operator=(Slot const&) = delete;
        Slot(Slot&&) = delete;
        Slot& operator=(Slot&&) = delete;

        ~Slot()
        {
            assert(!m_done.IsHeld() && "Coalescer::Slot destroyed while still owned by an active batch");
        }

        int Status() const noexcept { return m_status; }
        void SetStatus(int status) noexcept { m_status = status; }
        SlotState State() const noexcept { return m_state; }

      private:
        friend struct Coalescer;

        Coordinator m_done;
        int         m_status{0};
        SlotState   m_state{SlotState::Pending};
    };

    // Non-owning iterable view over the adopted Slots of the active batch in FIFO arrival order
    // (the leader's own Slot first, followed by all followers detached at batch formation).
    // Remains valid for the dynamic extent of the leader callback, including across cooperative
    // IO suspensions.
    //
    struct BatchView
    {
        using Iterator = typename EmbeddedList<Slot>::Iterator;

        BatchView(EmbeddedList<Slot>* cohort, size_t size) noexcept
        : m_cohort(cohort)
        , m_size(size)
        {
        }

        size_t Size() const noexcept { return m_size; }
        bool Empty() const noexcept { return m_size == 0; }
        Slot* Front() noexcept { return m_cohort->Peek(); }

        Iterator begin() noexcept { return m_cohort->begin(); }
        Iterator end() noexcept { return m_cohort->end(); }

        void SetStatus(int status) noexcept
        {
            for (Slot* slot : *m_cohort)
            {
                slot->SetStatus(status);
            }
        }

      private:
        EmbeddedList<Slot>* m_cohort;
        size_t              m_size;
    };

    Coalescer() = default;
    Coalescer(Coalescer const&) = delete;
    Coalescer& operator=(Coalescer const&) = delete;

    ~Coalescer()
    {
        assert(!m_busy && m_pending.IsEmpty() &&
               "Coalescer destroyed while a batch or pending cohort is still active");
    }

    bool IsBusy() const noexcept { return m_busy; }
    size_t Pending() const noexcept { return m_pendingCount; }

    // Unconditional execution using a caller-owned stack Slot. Never observes kill signals, so it
    // is safe on teardown and cleanup flush paths.
    //
    template<typename LeaderFn>
    CoalesceResult Execute(Context* ctx, Slot& slot, LeaderFn&& leaderFn)
    {
        assert(!slot.m_done.IsHeld());
        slot.m_status = 0;

        if (!m_busy)
        {
            assert(m_pending.IsEmpty() && m_pendingCount == 0);
            m_busy = true;
            slot.m_state = SlotState::Leading;
            RunLeader(ctx, slot, std::forward<LeaderFn>(leaderFn));
            return CoalesceResult{slot.Status(), /*m_executed=*/true, /*m_led=*/true};
        }

        slot.m_state = SlotState::Pending;
        bool const held = slot.m_done.TryAcquire(ctx);
        assert(held);
        (void)held;

        m_pending.Push(&slot);
        ++m_pendingCount;

        slot.m_done.Acquire(ctx);
        if (slot.m_done.IsHeld())
        {
            slot.m_done.Release(ctx, false);
        }

        if (slot.m_state == SlotState::Leading)
        {
            RunLeader(ctx, slot, std::forward<LeaderFn>(leaderFn));
            return CoalesceResult{slot.Status(), /*m_executed=*/true, /*m_led=*/true};
        }

        assert(slot.m_state == SlotState::Completed);
        return CoalesceResult{slot.Status(), /*m_executed=*/true, /*m_led=*/false};
    }

    // Kill- and deadline-aware execution using a caller-owned stack Slot.
    //
    template<typename LeaderFn>
    CoalesceResult ExecuteKill(Context* ctx, Slot& slot, LeaderFn&& leaderFn)
    {
        assert(!slot.m_done.IsHeld());
        slot.m_status = 0;

        if (detail::KillAwareWaitCancelled(ctx))
        {
            slot.m_status = -ECANCELED;
            return CoalesceResult{-ECANCELED, /*m_executed=*/false, /*m_led=*/false};
        }

        if (!m_busy)
        {
            assert(m_pending.IsEmpty() && m_pendingCount == 0);
            m_busy = true;
            slot.m_state = SlotState::Leading;
            RunLeader(ctx, slot, std::forward<LeaderFn>(leaderFn));
            return CoalesceResult{slot.Status(), /*m_executed=*/true, /*m_led=*/true};
        }

        slot.m_state = SlotState::Pending;
        bool const held = slot.m_done.TryAcquire(ctx);
        assert(held);
        (void)held;

        m_pending.Push(&slot);
        ++m_pendingCount;

        auto const waitRes = CoordinateWithKill(ctx, &slot.m_done);

        switch (slot.m_state)
        {
            case SlotState::Pending:
                assert(waitRes.Killed());
                m_pending.Remove(&slot);
                assert(m_pendingCount > 0);
                --m_pendingCount;
                if (slot.m_done.IsHeld())
                {
                    slot.m_done.Release(ctx, false);
                }
                slot.m_status = -ECANCELED;
                return CoalesceResult{-ECANCELED, /*m_executed=*/false, /*m_led=*/false};

            case SlotState::Leading:
                if (slot.m_done.IsHeld())
                {
                    slot.m_done.Release(ctx, false);
                }
                if (waitRes.Killed() || detail::KillAwareWaitCancelled(ctx))
                {
                    PassBaton(ctx);
                    slot.m_status = -ECANCELED;
                    return CoalesceResult{-ECANCELED, /*m_executed=*/false, /*m_led=*/false};
                }
                RunLeader(ctx, slot, std::forward<LeaderFn>(leaderFn));
                return CoalesceResult{slot.Status(), /*m_executed=*/true, /*m_led=*/true};

            case SlotState::Adopted:
                // An active leader owns a pointer into `slot` across an in-flight batch. Drain
                // m_done unconditionally before unwinding this stack frame.
                //
                slot.m_done.Acquire(ctx);
                assert(slot.m_state == SlotState::Completed);
                if (slot.m_done.IsHeld())
                {
                    slot.m_done.Release(ctx, false);
                }
                return CoalesceResult{slot.Status(), /*m_executed=*/true, /*m_led=*/false};

            case SlotState::Completed:
                if (slot.m_done.IsHeld())
                {
                    slot.m_done.Release(ctx, false);
                }
                return CoalesceResult{slot.Status(), /*m_executed=*/true, /*m_led=*/false};
        }

        assert(false);
        return CoalesceResult{-ECANCELED, /*m_executed=*/false, /*m_led=*/false};
    }

    // Payload-constructing overloads for non-void Payload.
    //
    template<typename U, typename LeaderFn>
        requires (!std::is_void_v<Payload> &&
                  !std::same_as<std::remove_cvref_t<U>, Slot> &&
                  std::constructible_from<Payload, U&&>)
    CoalesceResult Execute(Context* ctx, U&& payload, LeaderFn&& leaderFn)
    {
        Slot slot(std::forward<U>(payload));
        return Execute(ctx, slot, std::forward<LeaderFn>(leaderFn));
    }

    template<typename U, typename LeaderFn>
        requires (!std::is_void_v<Payload> &&
                  !std::same_as<std::remove_cvref_t<U>, Slot> &&
                  std::constructible_from<Payload, U&&>)
    CoalesceResult ExecuteKill(Context* ctx, U&& payload, LeaderFn&& leaderFn)
    {
        Slot slot(std::forward<U>(payload));
        return ExecuteKill(ctx, slot, std::forward<LeaderFn>(leaderFn));
    }

    template<typename U, typename LeaderFn>
        requires (!std::is_void_v<Payload> &&
                  !std::same_as<std::remove_cvref_t<U>, Slot> &&
                  std::constructible_from<Payload, U&&>)
    CoalesceResult Execute(U&& payload, LeaderFn&& leaderFn)
    {
        return Execute(Self(), std::forward<U>(payload), std::forward<LeaderFn>(leaderFn));
    }

    template<typename U, typename LeaderFn>
        requires (!std::is_void_v<Payload> &&
                  !std::same_as<std::remove_cvref_t<U>, Slot> &&
                  std::constructible_from<Payload, U&&>)
    CoalesceResult ExecuteKill(U&& payload, LeaderFn&& leaderFn)
    {
        return ExecuteKill(Self(), std::forward<U>(payload), std::forward<LeaderFn>(leaderFn));
    }

    // Payload-less overloads for Coalescer<void>.
    //
    template<typename LeaderFn>
        requires std::is_void_v<Payload>
    CoalesceResult Execute(Context* ctx, LeaderFn&& leaderFn)
    {
        Slot slot;
        return Execute(ctx, slot, std::forward<LeaderFn>(leaderFn));
    }

    template<typename LeaderFn>
        requires std::is_void_v<Payload>
    CoalesceResult ExecuteKill(Context* ctx, LeaderFn&& leaderFn)
    {
        Slot slot;
        return ExecuteKill(ctx, slot, std::forward<LeaderFn>(leaderFn));
    }

    template<typename LeaderFn>
        requires std::is_void_v<Payload>
    CoalesceResult Execute(LeaderFn&& leaderFn)
    {
        return Execute(Self(), std::forward<LeaderFn>(leaderFn));
    }

    template<typename LeaderFn>
        requires std::is_void_v<Payload>
    CoalesceResult ExecuteKill(LeaderFn&& leaderFn)
    {
        return ExecuteKill(Self(), std::forward<LeaderFn>(leaderFn));
    }

  private:
    void PassBaton(Context* ctx) noexcept
    {
        if (Slot* nextLeader = m_pending.Pop())
        {
            assert(m_pendingCount > 0);
            --m_pendingCount;
            assert(nextLeader->m_state == SlotState::Pending);
            nextLeader->m_state = SlotState::Leading;
            nextLeader->m_done.Release(ctx, false);
        }
        else
        {
            assert(m_pendingCount == 0);
            m_busy = false;
        }
    }

    template<typename LeaderFn>
    void RunLeader(Context* ctx, Slot& leaderSlot, LeaderFn&& leaderFn)
    {
        assert(m_busy);
        assert(leaderSlot.m_state == SlotState::Leading);

        EmbeddedList<Slot> cohort;
        size_t const adoptedFollowers = m_pendingCount;
        if (adoptedFollowers > 0)
        {
            cohort.Steal(m_pending);
            m_pendingCount = 0;
            for (Slot* follower : cohort)
            {
                assert(follower->m_state == SlotState::Pending);
                follower->m_state = SlotState::Adopted;
            }
        }

        leaderSlot.m_state = SlotState::Adopted;
        leaderSlot.InsertBefore(cohort.begin().hookups);

        struct CohortGuard
        {
            Coalescer*          m_self;
            Context*            m_ctx;
            Slot*               m_leaderSlot;
            EmbeddedList<Slot>* m_cohort;
            bool                m_committed{false};

            ~CohortGuard()
            {
                if (m_committed)
                {
                    return;
                }
                while (Slot* slot = m_cohort->Pop())
                {
                    slot->SetStatus(-ECANCELED);
                    slot->m_state = SlotState::Completed;
                    if (slot != m_leaderSlot)
                    {
                        slot->m_done.Release(m_ctx, false);
                    }
                }
                m_self->PassBaton(m_ctx);
            }
        } guard{this, ctx, &leaderSlot, &cohort};

        BatchView batch(&cohort, 1 + adoptedFollowers);
        using InvokeResult = std::invoke_result_t<LeaderFn, Context*, BatchView&>;
        if constexpr (std::is_void_v<InvokeResult>)
        {
            std::forward<LeaderFn>(leaderFn)(ctx, batch);
        }
        else
        {
            int const batchStatus = static_cast<int>(std::forward<LeaderFn>(leaderFn)(ctx, batch));
            batch.SetStatus(batchStatus);
        }

        guard.m_committed = true;
        while (Slot* slot = cohort.Pop())
        {
            slot->m_state = SlotState::Completed;
            if (slot != &leaderSlot)
            {
                slot->m_done.Release(ctx, false);
            }
        }

        PassBaton(ctx);
    }

    EmbeddedList<Slot> m_pending;
    size_t             m_pendingCount{0};
    bool               m_busy{false};
};

} // end namespace coop
