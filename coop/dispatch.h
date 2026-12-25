#pragma once

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <semaphore>
#include <span>
#include <type_traits>
#include <utility>

#include "coop/context.h"
#include "coop/cooperator.h"
#include "coop/coordinate_with.h"
#include "coop/countdown_latch.h"
#include "coop/detail/bump.h"
#include "coop/detail/submission_entry.h"
#include "coop/self.h"
#include "coop/thunk.h"

namespace coop
{

// Targeted stackless execution across cooperators.
//
// work::Grid::Shed executes stackless Ergs on whichever participant steals them; Cooperate and
// Submit target a specific Cooperator* but allocate a stack and spawn a full Context. Partitioned
// and thread-per-core services often need the intersection of both properties: run a short,
// non-yielding noexcept action on one designated Cooperator* (or fan an indexed probe across a
// span of partition cooperators) with zero heap allocation and zero target context switch.
//
// Dispatch hosts its submission node and completion barrier directly on the caller's stack frame
// (or bump heap for wide fan-out) and executes on the target's submission drain under
// detail::ThunkScope. When target == Cooperator::thread_cooperator, the thunk runs inline with
// zero queueing overhead. External non-cooperator OS threads may also call Dispatch(target, fn)
// and DispatchAll(targets, fn) with zero heap allocation.
//

enum class DispatchStatus : uint8_t
{
    // The thunk ran to completion on the target cooperator.
    //
    Completed,

    // Caller kill or deadline cancelled the operation before the target claimed it; the thunk was
    // never invoked.
    //
    Cancelled,

    // The target cooperator refused admission or entered shutdown before running the thunk; the
    // thunk was never invoked.
    //
    Refused,
};

// Move-only flyweight result for value-returning Dispatch calls. Engages inline storage only when
// the target actually executed the thunk, so R does not need to be default-constructible.
//
template<typename R>
struct DispatchResult
{
    static_assert(!std::is_void_v<R>, "void Dispatch returns bool directly");
    static_assert(!std::is_reference_v<R>, "Dispatch thunks must return by value or pointer");

    DispatchResult() noexcept = default;

    ~DispatchResult()
    {
        if (m_engaged)
        {
            Ptr()->~R();
        }
    }

    DispatchResult(DispatchResult&& other) noexcept(std::is_nothrow_move_constructible_v<R>)
    {
        if (other.m_engaged)
        {
            ::new (&m_storage) R(std::move(*other.Ptr()));
            m_engaged = true;
        }
    }

    DispatchResult& operator=(DispatchResult&&) = delete;
    DispatchResult(DispatchResult const&) = delete;
    DispatchResult& operator=(DispatchResult const&) = delete;

    template<typename... Args>
    void Emplace(Args&&... args) noexcept(std::is_nothrow_constructible_v<R, Args...>)
    {
        assert(!m_engaged);
        ::new (&m_storage) R(std::forward<Args>(args)...);
        m_engaged = true;
    }

    explicit operator bool() const noexcept { return m_engaged; }
    bool Ok() const noexcept { return m_engaged; }

    R& Value() & noexcept
    {
        assert(m_engaged);
        return *Ptr();
    }

    R const& Value() const& noexcept
    {
        assert(m_engaged);
        return *Ptr();
    }

    R&& Value() && noexcept
    {
        assert(m_engaged);
        return std::move(*Ptr());
    }

    R& operator*() & noexcept { return Value(); }
    R const& operator*() const& noexcept { return Value(); }
    R&& operator*() && noexcept { return std::move(*this).Value(); }

    R* operator->() noexcept
    {
        assert(m_engaged);
        return Ptr();
    }

    R const* operator->() const noexcept
    {
        assert(m_engaged);
        return Ptr();
    }

  private:
    R* Ptr() noexcept { return std::launder(reinterpret_cast<R*>(&m_storage)); }
    R const* Ptr() const noexcept { return std::launder(reinterpret_cast<R const*>(&m_storage)); }

    bool m_engaged{false};
    alignas(R) unsigned char m_storage[sizeof(R)];
};

// Move-only result for value-returning DispatchKill calls, pairing DispatchStatus with inline
// result storage when Status() == DispatchStatus::Completed.
//
template<typename R>
struct DispatchKillResult
{
    static_assert(!std::is_void_v<R>, "void DispatchKill returns DispatchStatus directly");
    static_assert(!std::is_reference_v<R>, "DispatchKill thunks must return by value or pointer");

    explicit DispatchKillResult(DispatchStatus status = DispatchStatus::Refused) noexcept
    : m_status(status)
    {
        assert(status != DispatchStatus::Completed);
    }

    DispatchKillResult(DispatchKillResult&& other) noexcept(std::is_nothrow_move_constructible_v<R>)
    : m_status(other.m_status)
    , m_value(std::move(other.m_value))
    {
    }

    DispatchKillResult& operator=(DispatchKillResult&&) = delete;
    DispatchKillResult(DispatchKillResult const&) = delete;
    DispatchKillResult& operator=(DispatchKillResult const&) = delete;

    template<typename... Args>
    void EmplaceCompleted(Args&&... args) noexcept(std::is_nothrow_constructible_v<R, Args...>)
    {
        m_value.Emplace(std::forward<Args>(args)...);
        m_status = DispatchStatus::Completed;
    }

    void SetStatus(DispatchStatus status) noexcept
    {
        assert(status != DispatchStatus::Completed);
        m_status = status;
    }

    DispatchStatus Status() const noexcept { return m_status; }
    explicit operator bool() const noexcept { return m_status == DispatchStatus::Completed; }
    bool Ok() const noexcept { return m_status == DispatchStatus::Completed; }

    R& Value() & noexcept { return m_value.Value(); }
    R const& Value() const& noexcept { return m_value.Value(); }
    R&& Value() && noexcept { return std::move(m_value).Value(); }

    R& operator*() & noexcept { return m_value.Value(); }
    R const& operator*() const& noexcept { return m_value.Value(); }
    R&& operator*() && noexcept { return std::move(m_value).Value(); }

    R* operator->() noexcept { return m_value.operator->(); }
    R const* operator->() const noexcept { return m_value.operator->(); }

  private:
    DispatchStatus m_status{DispatchStatus::Refused};
    DispatchResult<R> m_value;
};

namespace detail
{

template<typename Fn>
using DispatchReturn = std::invoke_result_t<Fn&>;

template<typename Fn>
using DispatchOutcome = std::conditional_t<
    std::is_void_v<DispatchReturn<Fn>>,
    bool,
    DispatchResult<DispatchReturn<Fn>>>;

template<typename Fn>
using DispatchKillOutcome = std::conditional_t<
    std::is_void_v<DispatchReturn<Fn>>,
    DispatchStatus,
    DispatchKillResult<DispatchReturn<Fn>>>;

template<typename Fn>
constexpr void ValidateDispatchCallable()
{
    static_assert(std::is_invocable_v<Fn&>,
        "Dispatch callable must be invocable with no arguments");
    static_assert(std::is_nothrow_invocable_v<Fn&>,
        "Dispatch callable must be noexcept");
    using R = DispatchReturn<Fn>;
    static_assert(!std::is_reference_v<R>,
        "Dispatch callable must return void, value, or pointer");
    if constexpr (!std::is_void_v<R>)
    {
        static_assert(std::is_nothrow_move_constructible_v<R>,
            "Dispatch return type must be nothrow move-constructible");
    }
}

template<typename IndexedFn>
constexpr void ValidateDispatchAllCallable()
{
    constexpr bool kIndexOnly = std::is_invocable_v<IndexedFn&, size_t>;
    constexpr bool kIndexAndTarget =
        !kIndexOnly && std::is_invocable_v<IndexedFn&, size_t, Cooperator*>;
    static_assert(kIndexOnly || kIndexAndTarget,
        "DispatchAll callable must accept (size_t) or (size_t, Cooperator*)");
    if constexpr (kIndexOnly)
    {
        static_assert(std::is_nothrow_invocable_v<IndexedFn&, size_t>,
            "DispatchAll callable must be noexcept");
    }
    else if constexpr (kIndexAndTarget)
    {
        static_assert(std::is_nothrow_invocable_v<IndexedFn&, size_t, Cooperator*>,
            "DispatchAll callable must be noexcept");
    }
}

template<typename IndexedFn>
inline void InvokeIndexedDispatch(IndexedFn& fn, size_t index, Cooperator* target) noexcept
{
    if constexpr (std::is_invocable_v<IndexedFn&, size_t>)
    {
        fn(index);
    }
    else
    {
        fn(index, target);
    }
}

template<typename Fn>
struct CoopDispatchSlot : SubmissionEntry
{
    using Callable = std::remove_reference_t<Fn>;
    using R = DispatchReturn<Fn>;

    Cooperator* m_target;
    Callable* m_fn;
    CountdownLatch* m_latch;
    DispatchOutcome<Fn> m_outcome{};

    CoopDispatchSlot(Cooperator* target, Callable& fn, CountdownLatch* latch) noexcept
    : m_target(target)
    , m_fn(&fn)
    , m_latch(latch)
    {
        m_inline = true;
        m_invoke = &CoopDispatchSlot::Invoke;
        m_destroy = [](SubmissionEntry*) {};
    }

    static void Invoke(SubmissionEntry* entry, Context*) noexcept
    {
        auto* slot = static_cast<CoopDispatchSlot*>(entry);
        CountdownLatch* latch = slot->m_latch;

        if (Cooperator::thread_cooperator == slot->m_target && !slot->m_target->IsShuttingDown())
        {
            ThunkScope thunk;
            if constexpr (std::is_void_v<R>)
            {
                (*slot->m_fn)();
                slot->m_outcome = true;
            }
            else
            {
                slot->m_outcome.Emplace((*slot->m_fn)());
            }
        }

        // Last slot access: the waiting context may unwind its frame as soon as Arrive publishes.
        //
        latch->Arrive();
    }
};

template<typename Fn>
struct CoopDispatchKillSlot : SubmissionEntry
{
    using Callable = std::remove_reference_t<Fn>;
    using R = DispatchReturn<Fn>;

    Cooperator* m_target;
    Callable* m_fn;
    CountdownLatch* m_latch;
    std::atomic<bool> m_cancelled{false};
    DispatchKillOutcome<Fn> m_outcome{DispatchStatus::Refused};

    CoopDispatchKillSlot(Cooperator* target, Callable& fn, CountdownLatch* latch) noexcept
    : m_target(target)
    , m_fn(&fn)
    , m_latch(latch)
    {
        m_inline = true;
        m_invoke = &CoopDispatchKillSlot::Invoke;
        m_destroy = [](SubmissionEntry*) {};
    }

    static void OnCancel(void* state, CountdownLatch::WaitStatus) noexcept
    {
        static_cast<CoopDispatchKillSlot*>(state)->m_cancelled.store(
            true, std::memory_order_release);
    }

    static void Invoke(SubmissionEntry* entry, Context*) noexcept
    {
        auto* slot = static_cast<CoopDispatchKillSlot*>(entry);
        CountdownLatch* latch = slot->m_latch;

        if (slot->m_cancelled.load(std::memory_order_acquire))
        {
            if constexpr (std::is_void_v<R>)
            {
                slot->m_outcome = DispatchStatus::Cancelled;
            }
            else
            {
                slot->m_outcome.SetStatus(DispatchStatus::Cancelled);
            }
        }
        else if (Cooperator::thread_cooperator != slot->m_target ||
                 slot->m_target->IsShuttingDown())
        {
            if constexpr (std::is_void_v<R>)
            {
                slot->m_outcome = DispatchStatus::Refused;
            }
            else
            {
                slot->m_outcome.SetStatus(DispatchStatus::Refused);
            }
        }
        else
        {
            ThunkScope thunk;
            if constexpr (std::is_void_v<R>)
            {
                (*slot->m_fn)();
                slot->m_outcome = DispatchStatus::Completed;
            }
            else
            {
                slot->m_outcome.EmplaceCompleted((*slot->m_fn)());
            }
        }

        // Last slot access: WaitKill drains this arrival before returning and unwinding the stack.
        //
        latch->Arrive();
    }
};

template<typename Fn>
struct ThreadDispatchSlot : SubmissionEntry
{
    using Callable = std::remove_reference_t<Fn>;
    using R = DispatchReturn<Fn>;

    Cooperator* m_target;
    Callable* m_fn;
    std::binary_semaphore* m_done;
    DispatchOutcome<Fn> m_outcome{};

    ThreadDispatchSlot(Cooperator* target, Callable& fn, std::binary_semaphore* done) noexcept
    : m_target(target)
    , m_fn(&fn)
    , m_done(done)
    {
        m_inline = true;
        m_invoke = &ThreadDispatchSlot::Invoke;
        m_destroy = [](SubmissionEntry*) {};
    }

    static void Invoke(SubmissionEntry* entry, Context*) noexcept
    {
        auto* slot = static_cast<ThreadDispatchSlot*>(entry);
        std::binary_semaphore* done = slot->m_done;

        if (Cooperator::thread_cooperator == slot->m_target && !slot->m_target->IsShuttingDown())
        {
            ThunkScope thunk;
            if constexpr (std::is_void_v<R>)
            {
                (*slot->m_fn)();
                slot->m_outcome = true;
            }
            else
            {
                slot->m_outcome.Emplace((*slot->m_fn)());
            }
        }

        // Last slot access: the caller OS thread wakes and destroys its stack frame on release.
        //
        done->release();
    }
};

template<typename IndexedFn>
struct CoopFanoutSlot : SubmissionEntry
{
    using Callable = std::remove_reference_t<IndexedFn>;

    Cooperator* m_target{nullptr};
    Callable* m_fn{nullptr};
    size_t m_index{0};
    CountdownLatch* m_latch{nullptr};
    std::atomic<bool>* m_cancelled{nullptr};
    std::atomic<uint32_t>* m_cancelledCount{nullptr};
    std::atomic<uint32_t>* m_refusedCount{nullptr};

    void Init(Cooperator* target,
              Callable& fn,
              size_t index,
              CountdownLatch* latch,
              std::atomic<bool>* cancelled,
              std::atomic<uint32_t>* cancelledCount,
              std::atomic<uint32_t>* refusedCount) noexcept
    {
        m_next = nullptr;
        m_inline = true;
        m_invoke = &CoopFanoutSlot::Invoke;
        m_destroy = [](SubmissionEntry*) {};
        m_target = target;
        m_fn = &fn;
        m_index = index;
        m_latch = latch;
        m_cancelled = cancelled;
        m_cancelledCount = cancelledCount;
        m_refusedCount = refusedCount;
    }

    static void Invoke(SubmissionEntry* entry, Context*) noexcept
    {
        auto* slot = static_cast<CoopFanoutSlot*>(entry);
        CountdownLatch* latch = slot->m_latch;

        if (slot->m_cancelled && slot->m_cancelled->load(std::memory_order_acquire))
        {
            slot->m_cancelledCount->fetch_add(1, std::memory_order_relaxed);
        }
        else if (Cooperator::thread_cooperator != slot->m_target ||
                 slot->m_target->IsShuttingDown())
        {
            slot->m_refusedCount->fetch_add(1, std::memory_order_relaxed);
        }
        else
        {
            ThunkScope thunk;
            InvokeIndexedDispatch(*slot->m_fn, slot->m_index, slot->m_target);
        }

        // Last slot access: the final arrival unblocks the caller to reclaim the slot array.
        //
        latch->Arrive();
    }
};

template<typename IndexedFn>
struct ThreadFanoutSlot : SubmissionEntry
{
    using Callable = std::remove_reference_t<IndexedFn>;

    Cooperator* m_target{nullptr};
    Callable* m_fn{nullptr};
    size_t m_index{0};
    std::atomic<uint32_t>* m_remaining{nullptr};
    std::binary_semaphore* m_done{nullptr};
    std::atomic<uint32_t>* m_refusedCount{nullptr};

    void Init(Cooperator* target,
              Callable& fn,
              size_t index,
              std::atomic<uint32_t>* remaining,
              std::binary_semaphore* done,
              std::atomic<uint32_t>* refusedCount) noexcept
    {
        m_next = nullptr;
        m_inline = true;
        m_invoke = &ThreadFanoutSlot::Invoke;
        m_destroy = [](SubmissionEntry*) {};
        m_target = target;
        m_fn = &fn;
        m_index = index;
        m_remaining = remaining;
        m_done = done;
        m_refusedCount = refusedCount;
    }

    static void Invoke(SubmissionEntry* entry, Context*) noexcept
    {
        auto* slot = static_cast<ThreadFanoutSlot*>(entry);
        std::atomic<uint32_t>* remaining = slot->m_remaining;
        std::binary_semaphore* done = slot->m_done;

        if (Cooperator::thread_cooperator != slot->m_target || slot->m_target->IsShuttingDown())
        {
            slot->m_refusedCount->fetch_add(1, std::memory_order_relaxed);
        }
        else
        {
            ThunkScope thunk;
            InvokeIndexedDispatch(*slot->m_fn, slot->m_index, slot->m_target);
        }

        if (remaining->fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            done->release();
        }
    }
};

// Scratch slot array for DispatchAll: inline stack storage up to kInlineCount, context bump-heap
// storage for larger partition counts when bump headroom permits, and heap fallback only when a
// massive target list would otherwise crowd a small fiber stack.
//
template<typename Slot, size_t kInlineCount = 8>
struct FanoutSlotBuffer
{
    static_assert(std::is_trivially_destructible_v<Slot>);

    FanoutSlotBuffer(Context* ctx, size_t count)
    {
        if (count <= kInlineCount)
        {
            m_slots = reinterpret_cast<Slot*>(&m_inline);
            for (size_t i = 0; i < count; ++i)
            {
                ::new (&m_slots[i]) Slot();
            }
            return;
        }

        size_t const bytes = count * sizeof(Slot);
        if (ctx != nullptr)
        {
            uintptr_t const heapTop =
                (reinterpret_cast<uintptr_t>(ctx->m_heapTop) + alignof(Slot) - 1) &
                ~(uintptr_t(alignof(Slot)) - 1);
            uintptr_t const frameAddr = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
            constexpr size_t kStackGuardHeadroom = 2048;
            if (frameAddr > heapTop && (frameAddr - heapTop) > bytes + kStackGuardHeadroom)
            {
                m_bumpCtx = ctx;
                m_bumpRaw = BumpAlloc(ctx, bytes, alignof(Slot));
                m_slots = static_cast<Slot*>(m_bumpRaw);
                for (size_t i = 0; i < count; ++i)
                {
                    ::new (&m_slots[i]) Slot();
                }
                return;
            }
        }

        m_heap = std::make_unique<Slot[]>(count);
        m_slots = m_heap.get();
    }

    ~FanoutSlotBuffer()
    {
        if (m_bumpRaw != nullptr)
        {
            BumpFree(m_bumpCtx, m_bumpRaw);
        }
    }

    FanoutSlotBuffer(FanoutSlotBuffer const&) = delete;
    FanoutSlotBuffer& operator=(FanoutSlotBuffer const&) = delete;

    Slot& operator[](size_t i) noexcept { return m_slots[i]; }

  private:
    Slot* m_slots{nullptr};
    Context* m_bumpCtx{nullptr};
    void* m_bumpRaw{nullptr};
    std::unique_ptr<Slot[]> m_heap;
    alignas(Slot) unsigned char m_inline[kInlineCount * sizeof(Slot)];
};

} // end namespace detail

// Execute a stackless noexcept thunk on `target` and await completion from cooperative context
// `ctx`. Runs inline with zero queueing cost when `target` is the caller's own cooperator.
// Returns `bool` for void callables (false if `target` is shutting down) and `DispatchResult<R>`
// for value-returning callables.
//
template<typename Fn>
detail::DispatchOutcome<Fn> Dispatch(Context* ctx, Cooperator* target, Fn&& fn)
{
    detail::ValidateDispatchCallable<Fn>();
    using R = detail::DispatchReturn<Fn>;

    assert(ctx != nullptr && ctx->GetCooperator() == Cooperator::thread_cooperator);
    assert(target != nullptr);

    if (target == Cooperator::thread_cooperator)
    {
        if (target->IsShuttingDown()) [[unlikely]]
        {
            return detail::DispatchOutcome<Fn>{};
        }
        detail::ThunkScope thunk;
        if constexpr (std::is_void_v<R>)
        {
            fn();
            return true;
        }
        else
        {
            DispatchResult<R> result;
            result.Emplace(fn());
            return result;
        }
    }

    detail::AssertNotInThunk();
    if (target->IsShuttingDown()) [[unlikely]]
    {
        return detail::DispatchOutcome<Fn>{};
    }

    CountdownLatch latch(1);
    detail::CoopDispatchSlot<Fn> slot(target, fn, &latch);
    if (!target->PostNotification(&slot))
    {
        return detail::DispatchOutcome<Fn>{};
    }
    latch.Wait(ctx);
    return std::move(slot.m_outcome);
}

// Context-free convenience overload. Runs inline when `target == Cooperator::thread_cooperator`,
// suspends `Self()` when called from a different cooperator, and blocks on a stack-resident
// semaphore when called from an external plain OS thread (`Cooperator::thread_cooperator == null`).
//
template<typename Fn>
detail::DispatchOutcome<Fn> Dispatch(Cooperator* target, Fn&& fn)
{
    detail::ValidateDispatchCallable<Fn>();
    using R = detail::DispatchReturn<Fn>;

    assert(target != nullptr);

    Cooperator* const local = Cooperator::thread_cooperator;
    if (target == local)
    {
        if (target->IsShuttingDown()) [[unlikely]]
        {
            return detail::DispatchOutcome<Fn>{};
        }
        detail::ThunkScope thunk;
        if constexpr (std::is_void_v<R>)
        {
            fn();
            return true;
        }
        else
        {
            DispatchResult<R> result;
            result.Emplace(fn());
            return result;
        }
    }

    if (local != nullptr)
    {
        detail::AssertNotInThunk();
        Context* ctx = Self();
        assert(ctx != nullptr);
        return Dispatch(ctx, target, std::forward<Fn>(fn));
    }

    if (target->IsShuttingDown()) [[unlikely]]
    {
        return detail::DispatchOutcome<Fn>{};
    }

    std::binary_semaphore done(0);
    detail::ThreadDispatchSlot<Fn> slot(target, fn, &done);
    if (!target->PostNotification(&slot))
    {
        return detail::DispatchOutcome<Fn>{};
    }
    done.acquire();
    return std::move(slot.m_outcome);
}

// Kill- and deadline-aware sibling of Dispatch. If `ctx` is cancelled before `target` claims the
// notification, prevents thunk invocation and still joins the queued notification before unwinding
// stack storage. Returns `DispatchStatus` for void callables and `DispatchKillResult<R>` for
// value-returning callables.
//
template<typename Fn>
detail::DispatchKillOutcome<Fn> DispatchKill(Context* ctx, Cooperator* target, Fn&& fn)
{
    detail::ValidateDispatchCallable<Fn>();
    using R = detail::DispatchReturn<Fn>;

    assert(ctx != nullptr && ctx->GetCooperator() == Cooperator::thread_cooperator);
    assert(target != nullptr);

    if (detail::KillAwareWaitCancelled(ctx))
    {
        return detail::DispatchKillOutcome<Fn>{DispatchStatus::Cancelled};
    }

    if (target == Cooperator::thread_cooperator)
    {
        if (target->IsShuttingDown()) [[unlikely]]
        {
            return detail::DispatchKillOutcome<Fn>{DispatchStatus::Refused};
        }
        detail::ThunkScope thunk;
        if constexpr (std::is_void_v<R>)
        {
            fn();
            return DispatchStatus::Completed;
        }
        else
        {
            DispatchKillResult<R> result;
            result.EmplaceCompleted(fn());
            return result;
        }
    }

    detail::AssertNotInThunk();
    if (target->IsShuttingDown()) [[unlikely]]
    {
        return detail::DispatchKillOutcome<Fn>{DispatchStatus::Refused};
    }

    CountdownLatch latch(1);
    detail::CoopDispatchKillSlot<Fn> slot(target, fn, &latch);
    if (!target->PostNotification(&slot))
    {
        return detail::DispatchKillOutcome<Fn>{DispatchStatus::Refused};
    }
    (void)latch.WaitKill(ctx, &detail::CoopDispatchKillSlot<Fn>::OnCancel, &slot);
    return std::move(slot.m_outcome);
}

template<typename Fn>
detail::DispatchKillOutcome<Fn> DispatchKill(Cooperator* target, Fn&& fn)
{
    Context* ctx = Self();
    assert(ctx != nullptr);
    return DispatchKill(ctx, target, std::forward<Fn>(fn));
}

// Fan an indexed stackless noexcept thunk across `targets`, posting remote notifications first,
// overlapping any local-cooperator entries inline, and joining all targets on a single shared
// CountdownLatch so `ctx` suspends at most once. Returns true iff every target executed `fn`.
//
template<typename IndexedFn>
bool DispatchAll(Context* ctx, std::span<Cooperator* const> targets, IndexedFn&& fn)
{
    detail::ValidateDispatchAllCallable<IndexedFn>();

    assert(ctx != nullptr && ctx->GetCooperator() == Cooperator::thread_cooperator);
    if (targets.empty())
    {
        return true;
    }

    Cooperator* const local = Cooperator::thread_cooperator;
    bool hasRemote = false;
    for (Cooperator* target : targets)
    {
        assert(target != nullptr);
        if (target != local)
        {
            hasRemote = true;
        }
    }

    if (!hasRemote)
    {
        if (local->IsShuttingDown()) [[unlikely]]
        {
            return false;
        }
        detail::ThunkScope thunk;
        for (size_t i = 0; i < targets.size(); ++i)
        {
            detail::InvokeIndexedDispatch(fn, i, local);
        }
        return true;
    }

    detail::AssertNotInThunk();
    size_t const count = targets.size();
    assert(count < (uint32_t{1} << 31));

    using Slot = detail::CoopFanoutSlot<IndexedFn>;
    detail::FanoutSlotBuffer<Slot> slots(ctx, count);
    CountdownLatch latch(static_cast<uint32_t>(count));
    std::atomic<uint32_t> refusedCount{0};

    // Post remote partitions first so peer cores start draining in parallel with local work.
    //
    for (size_t i = 0; i < count; ++i)
    {
        Cooperator* target = targets[i];
        if (target == local)
        {
            continue;
        }
        slots[i].Init(target, fn, i, &latch, nullptr, nullptr, &refusedCount);
        if (!target->PostNotification(&slots[i]))
        {
            refusedCount.fetch_add(1, std::memory_order_relaxed);
            latch.Arrive();
        }
    }

    for (size_t i = 0; i < count; ++i)
    {
        if (targets[i] != local)
        {
            continue;
        }
        if (local->IsShuttingDown()) [[unlikely]]
        {
            refusedCount.fetch_add(1, std::memory_order_relaxed);
        }
        else
        {
            detail::ThunkScope thunk;
            detail::InvokeIndexedDispatch(fn, i, local);
        }
        latch.Arrive();
    }

    latch.Wait(ctx);
    return refusedCount.load(std::memory_order_relaxed) == 0;
}

template<typename IndexedFn>
bool DispatchAll(std::span<Cooperator* const> targets, IndexedFn&& fn)
{
    detail::ValidateDispatchAllCallable<IndexedFn>();

    if (targets.empty())
    {
        return true;
    }

    Cooperator* const local = Cooperator::thread_cooperator;
    if (local != nullptr)
    {
        bool hasRemote = false;
        for (Cooperator* target : targets)
        {
            assert(target != nullptr);
            if (target != local)
            {
                hasRemote = true;
            }
        }
        if (!hasRemote)
        {
            if (local->IsShuttingDown()) [[unlikely]]
            {
                return false;
            }
            detail::ThunkScope thunk;
            for (size_t i = 0; i < targets.size(); ++i)
            {
                detail::InvokeIndexedDispatch(fn, i, local);
            }
            return true;
        }

        detail::AssertNotInThunk();
        Context* ctx = Self();
        assert(ctx != nullptr);
        return DispatchAll(ctx, targets, std::forward<IndexedFn>(fn));
    }

    // External plain OS thread fan-out using a shared atomic countdown and one stack semaphore.
    //
    size_t const count = targets.size();
    assert(count <= UINT32_MAX);
    for (Cooperator* target : targets)
    {
        assert(target != nullptr);
    }

    using Slot = detail::ThreadFanoutSlot<IndexedFn>;
    detail::FanoutSlotBuffer<Slot, 16> slots(nullptr, count);
    std::atomic<uint32_t> remaining{static_cast<uint32_t>(count)};
    std::atomic<uint32_t> refusedCount{0};
    std::binary_semaphore done(0);

    for (size_t i = 0; i < count; ++i)
    {
        Cooperator* target = targets[i];
        slots[i].Init(target, fn, i, &remaining, &done, &refusedCount);
        if (!target->PostNotification(&slots[i]))
        {
            refusedCount.fetch_add(1, std::memory_order_relaxed);
            if (remaining.fetch_sub(1, std::memory_order_acq_rel) == 1)
            {
                done.release();
            }
        }
    }

    done.acquire();
    return refusedCount.load(std::memory_order_relaxed) == 0;
}

// Kill- and deadline-aware multi-target fan-out. Cancels unclaimed slots on caller cancellation
// and drains all in-flight arrivals before returning.
//
template<typename IndexedFn>
DispatchStatus DispatchAllKill(
    Context* ctx,
    std::span<Cooperator* const> targets,
    IndexedFn&& fn)
{
    detail::ValidateDispatchAllCallable<IndexedFn>();

    assert(ctx != nullptr && ctx->GetCooperator() == Cooperator::thread_cooperator);
    if (detail::KillAwareWaitCancelled(ctx))
    {
        return DispatchStatus::Cancelled;
    }
    if (targets.empty())
    {
        return DispatchStatus::Completed;
    }

    Cooperator* const local = Cooperator::thread_cooperator;
    bool hasRemote = false;
    for (Cooperator* target : targets)
    {
        assert(target != nullptr);
        if (target != local)
        {
            hasRemote = true;
        }
    }

    if (!hasRemote)
    {
        if (local->IsShuttingDown()) [[unlikely]]
        {
            return DispatchStatus::Refused;
        }
        detail::ThunkScope thunk;
        for (size_t i = 0; i < targets.size(); ++i)
        {
            detail::InvokeIndexedDispatch(fn, i, local);
        }
        return DispatchStatus::Completed;
    }

    detail::AssertNotInThunk();
    size_t const count = targets.size();
    assert(count < (uint32_t{1} << 31));

    using Slot = detail::CoopFanoutSlot<IndexedFn>;
    detail::FanoutSlotBuffer<Slot> slots(ctx, count);
    CountdownLatch latch(static_cast<uint32_t>(count));
    std::atomic<bool> cancelled{false};
    std::atomic<uint32_t> cancelledCount{0};
    std::atomic<uint32_t> refusedCount{0};

    for (size_t i = 0; i < count; ++i)
    {
        Cooperator* target = targets[i];
        if (target == local)
        {
            continue;
        }
        slots[i].Init(target, fn, i, &latch, &cancelled, &cancelledCount, &refusedCount);
        if (!target->PostNotification(&slots[i]))
        {
            refusedCount.fetch_add(1, std::memory_order_relaxed);
            latch.Arrive();
        }
    }

    for (size_t i = 0; i < count; ++i)
    {
        if (targets[i] != local)
        {
            continue;
        }
        if (cancelled.load(std::memory_order_acquire) || detail::KillAwareWaitCancelled(ctx))
        {
            cancelled.store(true, std::memory_order_release);
            cancelledCount.fetch_add(1, std::memory_order_relaxed);
        }
        else if (local->IsShuttingDown()) [[unlikely]]
        {
            refusedCount.fetch_add(1, std::memory_order_relaxed);
        }
        else
        {
            detail::ThunkScope thunk;
            detail::InvokeIndexedDispatch(fn, i, local);
        }
        latch.Arrive();
    }

    (void)latch.WaitKill(
        ctx,
        [](void* state, CountdownLatch::WaitStatus)
        {
            static_cast<std::atomic<bool>*>(state)->store(true, std::memory_order_release);
        },
        &cancelled);

    if (cancelledCount.load(std::memory_order_relaxed) != 0)
    {
        return DispatchStatus::Cancelled;
    }
    if (refusedCount.load(std::memory_order_relaxed) != 0)
    {
        return DispatchStatus::Refused;
    }
    return DispatchStatus::Completed;
}

template<typename IndexedFn>
DispatchStatus DispatchAllKill(std::span<Cooperator* const> targets, IndexedFn&& fn)
{
    Context* ctx = Self();
    assert(ctx != nullptr);
    return DispatchAllKill(ctx, targets, std::forward<IndexedFn>(fn));
}

} // end namespace coop
