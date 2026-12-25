#pragma once

#include <atomic>
#include <cassert>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>

#include "coop/burst.h"
#include "coop/context.h"
#include "coop/cooperator.h"
#include "coop/coordinate_with.h"
#include "coop/coordinator.h"
#include "coop/countdown_latch.h"
#include "coop/detail/embedded_list.h"
#include "coop/detail/submission_entry.h"
#include "coop/rcu.h"
#include "coop/self.h"
#include "coop/time/interval.h"

namespace coop
{
namespace chan
{

template<typename T>
struct Watch;

template<typename T>
struct WatchSubscriber;

namespace detail
{

inline bool IsRcuOnlineCooperator(Cooperator const* co) noexcept
{
    return co != nullptr && co->RcuSlotIndex() >= 0;
}

// Grace-period barrier for external non-cooperator OS threads calling Watch::Publish or ~Watch.
// Advances g_rcuGlobalEpoch and waits until all currently online cooperators have passed at least
// one quiescent state (parked cooperators publish 0 in their RCU slot and never delay progress).
//
inline void SynchronizeExternalRcu() noexcept
{
    std::atomic_thread_fence(std::memory_order_seq_cst);
    uint64_t const target =
        coop::rcu::detail::g_rcuGlobalEpoch.fetch_add(2, std::memory_order_acq_rel) + 2;
    std::atomic_thread_fence(std::memory_order_seq_cst);

    if (coop::rcu::CompletedEpoch() >= target)
    {
        return;
    }

    for (int spin = 0; spin < 8; ++spin)
    {
        std::this_thread::yield();
        if (coop::rcu::CompletedEpoch() >= target)
        {
            return;
        }
    }

    while (coop::rcu::CompletedEpoch() < target)
    {
        std::this_thread::sleep_for(std::chrono::microseconds(25));
    }
}

} // end namespace detail

// Watch<T>: cross-cooperator latest-value broadcast channel backed by zero-instruction read-side
// RCU (coop::rcu::Guard) and zero-allocation stackless subscriber notifications.
//
// Readers on any cooperator execute Read() with zero atomic RMWs, zero hardware memory fences on
// x86-64, zero locks, and zero reference-count cache-line bounces across cores. Writers publish
// immutable versioned snapshots via Publish() / Emplace(), retiring displaced snapshots through
// coop::rcu::Retire (or a grace-period barrier when called from a plain external OS thread) and
// waking parked WatchSubscriber<T> instances stacklessly via Cooperator::PostNotification.
//
template<typename T>
struct Watch
{
    static_assert(!std::is_reference_v<T>, "Watch<T> requires a value type");

    Watch()
        requires std::default_initializable<T>
    : Watch(std::in_place)
    {
    }

    explicit Watch(T initial)
        requires std::move_constructible<T>
    : Watch(std::in_place, std::move(initial))
    {
    }

    template<typename... Args>
        requires std::constructible_from<T, Args...>
    explicit Watch(std::in_place_t, Args&&... args)
    {
        auto* initialNode = new Node(1, std::forward<Args>(args)...);
        m_current.store(initialNode, std::memory_order_release);
        m_version.store(1, std::memory_order_release);
    }

    Watch(Watch const&) = delete;
    Watch& operator=(Watch const&) = delete;
    Watch(Watch&&) = delete;
    Watch& operator=(Watch&&) = delete;

    ~Watch()
    {
        Node* finalNode = nullptr;
        {
            std::lock_guard<std::mutex> lock(m_lock);
            assert(m_subscribers.IsEmpty() &&
                   "Watch destroyed while WatchSubscriber instances are still attached");
            finalNode = m_current.exchange(nullptr, std::memory_order_acq_rel);
        }

        if (finalNode == nullptr)
        {
            return;
        }

        Cooperator* co = Cooperator::thread_cooperator;
        if (detail::IsRcuOnlineCooperator(co))
        {
            // Never call RcuQuiesce() or Synchronize() here: in NDEBUG release builds NoYieldScope
            // is zero-cost (InNoYieldScope() == false), so ~Watch() could be nested inside a
            // caller's outer rcu::Guard. Node is heap-allocated and independent of Watch, so
            // retiring it onto co's RCU retire list safely defers deletion until a real scheduler
            // quiescent boundary.
            //
            coop::rcu::Retire(finalNode);
            (void)coop::rcu::ReclaimCompleted();
            return;
        }

        detail::SynchronizeExternalRcu();
        finalNode->m_reclaim(finalNode);
    }

    // Zero-instruction RCU read critical section. Must run on an active Cooperator thread, and
    // `fn` must not yield or suspend (enforced in debug/burst-checked builds by rcu::Guard).
    // Invokes `fn(T const&, uint64_t version)` or `fn(T const&)`.
    //
    template<typename Fn>
    decltype(auto) Read(Fn&& fn) const
    {
        assert(detail::IsRcuOnlineCooperator(Cooperator::thread_cooperator) &&
               "Watch::Read requires an active RCU-online Cooperator thread (use GetCopy() off-cooperator)");
        coop::rcu::Guard guard;
        Node const* n = coop::rcu::Load(m_current, guard);
        assert(n != nullptr);
        if constexpr (std::is_invocable_v<Fn, T const&, uint64_t>)
        {
            return std::forward<Fn>(fn)(n->m_value, n->m_version);
        }
        else
        {
            static_assert(std::is_invocable_v<Fn, T const&>,
                "Watch::Read callback must accept (T const&, uint64_t) or (T const&)");
            return std::forward<Fn>(fn)(n->m_value);
        }
    }

    T GetCopy() const
        requires std::is_copy_constructible_v<T>
    {
        Cooperator const* co = Cooperator::thread_cooperator;
        if (detail::IsRcuOnlineCooperator(co)) [[likely]]
        {
            return Read([](T const& val) -> T { return val; });
        }
        std::lock_guard<std::mutex> lock(m_lock);
        Node const* n = m_current.load(std::memory_order_relaxed);
        assert(n != nullptr);
        return n->m_value;
    }

    uint64_t Version() const noexcept
    {
        Cooperator const* co = Cooperator::thread_cooperator;
        if (detail::IsRcuOnlineCooperator(co)) [[likely]]
        {
            coop::rcu::Guard guard;
            Node const* n = coop::rcu::Load(m_current, guard);
            assert(n != nullptr);
            return n->m_version;
        }
        return m_version.load(std::memory_order_acquire);
    }

    // Publish a new value, advancing the monotonic version by 1, retiring the previous snapshot,
    // and waking all waiting subscribers. Safe from any cooperator or external OS thread; must
    // not be called from inside an active rcu::Guard / Watch::Read callback.
    //
    uint64_t Publish(T next)
        requires std::move_constructible<T>
    {
        return Emplace(std::move(next));
    }

    template<typename... Args>
        requires std::constructible_from<T, Args...>
    uint64_t Emplace(Args&&... args)
    {
        Cooperator* const co = Cooperator::thread_cooperator;
        bool const rcuOnline = detail::IsRcuOnlineCooperator(co);

        auto nextOwner = std::make_unique<Node>(0, std::forward<Args>(args)...);
        Node* nextNode = nullptr;
        Node* oldNode = nullptr;
        uint64_t nextVer = 0;

        {
            std::lock_guard<std::mutex> lock(m_lock);
            oldNode = m_current.load(std::memory_order_relaxed);
            assert(oldNode != nullptr);
            nextVer = oldNode->m_version + 1;

            nextNode = nextOwner.release();
            nextNode->m_version = nextVer;

            m_current.store(nextNode, std::memory_order_release);
            m_version.store(nextVer, std::memory_order_release);

            // Dekker store-load barrier against WatchSubscriber's m_waiting publication.
            //
            std::atomic_thread_fence(std::memory_order_seq_cst);
            NotifySubscribersLocked();
        }

        if (rcuOnline)
        {
            // Never call PollReclaim() (which calls RcuQuiesce()) here: Publish/Emplace may run
            // inside an outer rcu::Guard in NDEBUG release builds. ReclaimCompleted() passively
            // frees only snapshots whose grace period has already completed without advancing the
            // calling cooperator's own RCU slot.
            //
            coop::rcu::Retire(oldNode);
            (void)coop::rcu::ReclaimCompleted();
        }
        else
        {
            detail::SynchronizeExternalRcu();
            oldNode->m_reclaim(oldNode);
        }

        return nextVer;
    }

    // Mark the watch closed and wake all parked subscribers so WaitChanged returns false once the
    // final published version has been observed. Thread-safe and idempotent.
    //
    void Close() noexcept
    {
        std::lock_guard<std::mutex> lock(m_lock);
        if (m_closed.exchange(true, std::memory_order_acq_rel))
        {
            return;
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        NotifySubscribersLocked();
    }

    bool IsClosed() const noexcept
    {
        return m_closed.load(std::memory_order_acquire);
    }

  private:
    friend struct WatchSubscriber<T>;

    struct Node final : coop::rcu::RetireEntry
    {
        uint64_t m_version;
        T        m_value;

        template<typename... Args>
        explicit Node(uint64_t version, Args&&... args)
        : m_version(version)
        , m_value(std::forward<Args>(args)...)
        {
            m_reclaim = &Node::Reclaim;
        }

        static void Reclaim(coop::rcu::RetireEntry* base) noexcept
        {
            delete static_cast<Node*>(base);
        }
    };

    void AttachSubscriber(WatchSubscriber<T>* sub) noexcept;
    void DetachSubscriber(WatchSubscriber<T>* sub) noexcept;
    void NotifySubscribersLocked() noexcept;

    // Read-mostly cache line: dirtied only when Publish/Emplace swaps m_current.
    //
    alignas(64) std::atomic<Node*>    m_current{nullptr};
    std::atomic<uint64_t>             m_version{1};

    // Writer and subscriber-registration cache line: isolated from RCU readers.
    //
    alignas(64) std::atomic<bool>     m_closed{false};
    mutable std::mutex                m_lock;
    EmbeddedList<WatchSubscriber<T>>  m_subscribers;
};

// WatchSubscriber<T>: cooperator-owned, zero-allocation subscription cursor on a Watch<T>.
//
// Embeds its own Coordinator doorbell, inline SubmissionEntry notification node, and 3-state
// wake coalescer (Idle / Queued / Dirty) with an in-flight teardown drain so cross-cooperator
// Publish() and Close() wake parked waiters stacklessly with zero heap allocation per wakeup.
//
template<typename T>
struct WatchSubscriber : EmbeddedListHookups<WatchSubscriber<T>>
{
    explicit WatchSubscriber(Watch<T>& watch, Context* ctx = Self())
    : m_watch(&watch)
    , m_owner(ctx != nullptr ? ctx->GetCooperator() : Cooperator::thread_cooperator)
    , m_seenVersion(watch.Version())
    , m_doorbell(ctx)
    {
        assert(ctx != nullptr && "WatchSubscriber requires an active Context");
        assert(m_owner != nullptr && Cooperator::thread_cooperator == m_owner &&
               "WatchSubscriber must be constructed on its owning Cooperator thread");

        m_wakeEntry.m_sub = this;
        m_wakeEntry.m_inline = true;
        m_wakeEntry.m_invoke = &WatchSubscriber::InvokeWake;
        m_wakeEntry.m_destroy = [](SubmissionEntry*) {};

        m_watch->AttachSubscriber(this);
    }

    WatchSubscriber(WatchSubscriber const&) = delete;
    WatchSubscriber& operator=(WatchSubscriber const&) = delete;
    WatchSubscriber(WatchSubscriber&&) = delete;
    WatchSubscriber& operator=(WatchSubscriber&&) = delete;

    ~WatchSubscriber()
    {
        m_waiting.store(false, std::memory_order_release);
        m_detaching.store(true, std::memory_order_release);
        m_watch->DetachSubscriber(this);

        // Drain any already-posted cross-cooperator wake notification before unwinding storage.
        // Because DetachSubscriber ran under m_watch->m_lock, no new NotifyLocked() call can observe
        // this subscriber or increment m_wakesInFlight after this point.
        //
        if (m_wakesInFlight.load(std::memory_order_acquire) != 0)
        {
            Cooperator* const local = Cooperator::thread_cooperator;
            Context* const ctx = (local == m_owner) ? Self() : nullptr;
            if (ctx != nullptr && coop::CanYield())
            {
                CountdownLatch latch(1);
                m_teardownLatch.store(&latch, std::memory_order_release);
                uint32_t const prev =
                    m_wakesInFlight.fetch_or(kTeardownWaitBit, std::memory_order_acq_rel);
                if ((prev & ~kTeardownWaitBit) != 0)
                {
                    latch.Wait(ctx);
                }
            }
            else
            {
                while ((m_wakesInFlight.load(std::memory_order_acquire) & ~kTeardownWaitBit) != 0)
                {
                    if (local == m_owner && local->CanPumpSubmissionsInline())
                    {
                        local->DrainSubmissions();
                        if ((m_wakesInFlight.load(std::memory_order_acquire) &
                             ~kTeardownWaitBit) == 0)
                        {
                            break;
                        }
                    }
                    std::this_thread::sleep_for(std::chrono::microseconds(25));
                }
            }
        }
    }

    Watch<T>& GetWatch() noexcept { return *m_watch; }
    Watch<T> const& GetWatch() const noexcept { return *m_watch; }
    Cooperator* GetCooperator() const noexcept { return m_owner; }

    uint64_t SeenVersion() const noexcept
    {
        assert(Cooperator::thread_cooperator == m_owner);
        return m_seenVersion;
    }

    bool HasChanged() const noexcept
    {
        assert(Cooperator::thread_cooperator == m_owner);
        return m_watch->Version() != m_seenVersion;
    }

    bool IsClosed() const noexcept
    {
        return m_watch->IsClosed();
    }

    // Advance m_seenVersion to the watch's current version. Returns true iff the version advanced.
    //
    bool MarkSeen() noexcept
    {
        assert(Cooperator::thread_cooperator == m_owner);
        uint64_t const cur = m_watch->Version();
        bool const changed = (cur != m_seenVersion);
        m_seenVersion = cur;
        return changed;
    }

    template<typename Fn>
    decltype(auto) Read(Fn&& fn) const
    {
        assert(Cooperator::thread_cooperator == m_owner);
        return m_watch->Read(std::forward<Fn>(fn));
    }

    // Atomically read the current snapshot under a single zero-instruction rcu::Guard and stamp
    // m_seenVersion with the exact version observed.
    //
    template<typename Fn>
    decltype(auto) ReadAndMarkSeen(Fn&& fn)
    {
        assert(Cooperator::thread_cooperator == m_owner);
        return m_watch->Read([&](T const& value, uint64_t version) -> decltype(auto)
        {
            m_seenVersion = version;
            if constexpr (std::is_invocable_v<Fn, T const&, uint64_t>)
            {
                return std::forward<Fn>(fn)(value, version);
            }
            else
            {
                static_assert(std::is_invocable_v<Fn, T const&>,
                    "WatchSubscriber::ReadAndMarkSeen callback must accept "
                    "(T const&, uint64_t) or (T const&)");
                return std::forward<Fn>(fn)(value);
            }
        });
    }

    // Unconditional wait: returns true (and updates m_seenVersion) when watch.Version() differs
    // from m_seenVersion; returns false once watch.IsClosed() and no unseen version remains.
    //
    bool WaitChanged(Context* ctx = Self())
    {
        assert(ctx != nullptr && ctx->GetCooperator() == m_owner);
        assert(Cooperator::thread_cooperator == m_owner);

        bool const initialClosed = m_watch->IsClosed();
        uint64_t const initialCur = m_watch->Version();
        if (initialCur != m_seenVersion)
        {
            m_waiting.store(false, std::memory_order_relaxed);
            m_seenVersion = initialCur;
            return true;
        }
        if (initialClosed)
        {
            m_waiting.store(false, std::memory_order_relaxed);
            return false;
        }

        coop::detail::CompletionWaitGuard completionWait(m_owner);
        while (true)
        {
            bool const closed = m_watch->IsClosed();
            uint64_t const cur = m_watch->Version();
            if (cur != m_seenVersion)
            {
                m_waiting.store(false, std::memory_order_relaxed);
                m_seenVersion = cur;
                return true;
            }
            if (closed)
            {
                m_waiting.store(false, std::memory_order_relaxed);
                return false;
            }

            ArmWaiter(ctx);

            bool const closedAfterArm = m_watch->IsClosed();
            uint64_t const recheck = m_watch->Version();
            if (recheck != m_seenVersion)
            {
                m_waiting.store(false, std::memory_order_relaxed);
                m_seenVersion = recheck;
                return true;
            }
            if (closedAfterArm)
            {
                m_waiting.store(false, std::memory_order_relaxed);
                return false;
            }

            m_doorbell.Acquire(ctx);
        }
    }

    // Kill- and deadline-aware wait: returns false if watch closes or ctx is killed/expired before
    // a new version arrives.
    //
    bool WaitChangedKill(Context* ctx = Self())
    {
        assert(ctx != nullptr && ctx->GetCooperator() == m_owner);
        assert(Cooperator::thread_cooperator == m_owner);

        while (true)
        {
            if (coop::detail::KillAwareWaitCancelled(ctx))
            {
                m_waiting.store(false, std::memory_order_relaxed);
                return false;
            }

            bool const closed = m_watch->IsClosed();
            uint64_t const cur = m_watch->Version();
            if (cur != m_seenVersion)
            {
                m_waiting.store(false, std::memory_order_relaxed);
                m_seenVersion = cur;
                return true;
            }
            if (closed)
            {
                m_waiting.store(false, std::memory_order_relaxed);
                return false;
            }

            ArmWaiter(ctx);

            bool const closedAfterArm = m_watch->IsClosed();
            uint64_t const recheck = m_watch->Version();
            if (recheck != m_seenVersion)
            {
                m_waiting.store(false, std::memory_order_relaxed);
                m_seenVersion = recheck;
                return true;
            }
            if (closedAfterArm)
            {
                m_waiting.store(false, std::memory_order_relaxed);
                return false;
            }

            auto const r = CoordinateWithKill(ctx, &m_doorbell);
            if (r.Killed() || r.Error())
            {
                m_waiting.store(false, std::memory_order_relaxed);
                return false;
            }
        }
    }

    // Kill-, deadline-, and timeout-aware wait: returns false on close, kill/deadline, or timeout.
    //
    bool WaitChangedKill(Context* ctx, time::Interval timeout)
    {
        assert(ctx != nullptr && ctx->GetCooperator() == m_owner);
        assert(Cooperator::thread_cooperator == m_owner);

        int64_t const deadlineUs =
            m_owner->NowUs() + std::max<int64_t>(0, timeout.count());

        while (true)
        {
            if (coop::detail::KillAwareWaitCancelled(ctx))
            {
                m_waiting.store(false, std::memory_order_relaxed);
                return false;
            }

            bool const closed = m_watch->IsClosed();
            uint64_t const cur = m_watch->Version();
            if (cur != m_seenVersion)
            {
                m_waiting.store(false, std::memory_order_relaxed);
                m_seenVersion = cur;
                return true;
            }
            if (closed)
            {
                m_waiting.store(false, std::memory_order_relaxed);
                return false;
            }

            int64_t const nowUs = m_owner->NowUs();
            if (nowUs >= deadlineUs)
            {
                m_waiting.store(false, std::memory_order_relaxed);
                return false;
            }

            ArmWaiter(ctx);

            bool const closedAfterArm = m_watch->IsClosed();
            uint64_t const recheck = m_watch->Version();
            if (recheck != m_seenVersion)
            {
                m_waiting.store(false, std::memory_order_relaxed);
                m_seenVersion = recheck;
                return true;
            }
            if (closedAfterArm)
            {
                m_waiting.store(false, std::memory_order_relaxed);
                return false;
            }

            int64_t const remUs = deadlineUs - m_owner->NowUs();
            if (remUs <= 0)
            {
                m_waiting.store(false, std::memory_order_relaxed);
                return false;
            }

            auto const r = CoordinateWithKill(ctx, &m_doorbell, time::Interval(remUs));
            if (r.Killed() || r.TimedOut() || r.Error())
            {
                m_waiting.store(false, std::memory_order_relaxed);
                return false;
            }
        }
    }

    bool WaitChangedKill(time::Interval timeout)
    {
        return WaitChangedKill(Self(), timeout);
    }

  private:
    friend struct Watch<T>;

    static constexpr uint8_t  kWakeIdle        = 0;
    static constexpr uint8_t  kWakeQueued      = 1;
    static constexpr uint8_t  kWakeDirty       = 2;
    static constexpr uint32_t kTeardownWaitBit = uint32_t{1} << 31;

    struct WakeEntry : SubmissionEntry
    {
        WatchSubscriber* m_sub{nullptr};
    };

    void ArmWaiter(Context* ctx) noexcept
    {
        if (!m_doorbell.IsHeld())
        {
            bool const held = m_doorbell.TryAcquire(ctx);
            assert(held);
            (void)held;
        }
        m_waiting.store(true, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    // Invoked under Watch<T>::m_lock from Publish(), Emplace(), or Close().
    //
    void NotifyLocked() noexcept
    {
        if (!m_waiting.load(std::memory_order_relaxed) ||
            m_detaching.load(std::memory_order_acquire))
        {
            return;
        }

        if (Cooperator::thread_cooperator == m_owner)
        {
            if (m_doorbell.IsHeld())
            {
                m_doorbell.Release(nullptr, /*schedule=*/false);
            }
            return;
        }

        uint8_t state = m_wakeState.load(std::memory_order_acquire);
        while (true)
        {
            if (state == kWakeIdle)
            {
                if (m_wakeState.compare_exchange_weak(
                        state, kWakeQueued,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire))
                {
                    m_wakesInFlight.fetch_add(1, std::memory_order_acq_rel);
                    if (!m_owner->PostCompletionNotification(&m_wakeEntry))
                    {
                        m_wakeState.store(kWakeIdle, std::memory_order_release);
                        m_wakesInFlight.fetch_sub(1, std::memory_order_acq_rel);
                    }
                    return;
                }
            }
            else if (state == kWakeQueued)
            {
                if (m_wakeState.compare_exchange_weak(
                        state, kWakeDirty,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire))
                {
                    return;
                }
            }
            else
            {
                // Already kWakeDirty; in-flight InvokeWake will loop and re-release.
                //
                return;
            }
        }
    }

    static void InvokeWake(SubmissionEntry* entry, Context*) noexcept
    {
        auto* self = static_cast<WakeEntry*>(entry)->m_sub;

        while (true)
        {
            uint8_t expectedDirty = kWakeDirty;
            (void)self->m_wakeState.compare_exchange_strong(
                expectedDirty, kWakeQueued,
                std::memory_order_acq_rel,
                std::memory_order_acquire);

            if (Cooperator::thread_cooperator == self->m_owner &&
                !self->m_detaching.load(std::memory_order_acquire))
            {
                if (self->m_doorbell.IsHeld())
                {
                    self->m_doorbell.Release(nullptr, /*schedule=*/false);
                }
            }

            uint8_t expectedQueued = kWakeQueued;
            if (self->m_wakeState.compare_exchange_strong(
                    expectedQueued, kWakeIdle,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire))
            {
                // Final access to *self unless ~WatchSubscriber registered kTeardownWaitBit.
                //
                uint32_t const prev =
                    self->m_wakesInFlight.fetch_sub(1, std::memory_order_acq_rel);
                if (prev == (kTeardownWaitBit | 1u))
                {
                    CountdownLatch* latch =
                        self->m_teardownLatch.load(std::memory_order_acquire);
                    assert(latch != nullptr);
                    latch->Arrive();
                }
                return;
            }

            assert(expectedQueued == kWakeDirty);
        }
    }

    Watch<T>*                    m_watch;
    Cooperator*                  m_owner;
    uint64_t                     m_seenVersion{1};
    Coordinator                  m_doorbell;
    WakeEntry                    m_wakeEntry;
    std::atomic<bool>            m_waiting{false};
    std::atomic<bool>            m_detaching{false};
    std::atomic<uint8_t>         m_wakeState{kWakeIdle};
    std::atomic<uint32_t>        m_wakesInFlight{0};
    std::atomic<CountdownLatch*> m_teardownLatch{nullptr};
};

template<typename T>
inline void Watch<T>::AttachSubscriber(WatchSubscriber<T>* sub) noexcept
{
    std::lock_guard<std::mutex> lock(m_lock);
    m_subscribers.Push(sub);
}

template<typename T>
inline void Watch<T>::DetachSubscriber(WatchSubscriber<T>* sub) noexcept
{
    std::lock_guard<std::mutex> lock(m_lock);
    m_subscribers.Remove(sub);
}

template<typename T>
inline void Watch<T>::NotifySubscribersLocked() noexcept
{
    for (WatchSubscriber<T>* sub : m_subscribers)
    {
        sub->NotifyLocked();
    }
}

} // end namespace chan
} // end namespace coop
