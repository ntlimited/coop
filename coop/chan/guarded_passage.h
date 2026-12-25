#pragma once

// GuardedPassage: RAII-guarded SPSC channel with safe destruction.
//
// Flexible-array layout: the base struct ends with T m_ring[0], and the
// fixed-size variant extends it with contiguous storage. Zero pointer
// indirection on the hot path — m_ring[idx] IS the data, no m_buffer
// dereference.
//
// RecvSide<T> and SendSide<T> operate on GuardedPassage<T>*, seeing only
// the base type. Ring capacity is runtime (m_capacity) but the access
// pattern is direct array indexing.
//
// Cooperative park/wake is zero-allocation and demand-activated:
// - Passages that only ever call TryPush/TryPop leave m_wakeEnabled == false
//   permanently and execute zero memory fences beyond SPSC acquire/release.
// - SendSide::Push / PushKill and RecvSide::Pop / PopKill block cooperatively
//   using embedded default Coordinators and stackless SubmissionEntry wakes.
// - RecvSide::BindWake / ArmWake / DisarmWake (and symmetric SendSide helpers)
//   let N:1 fan-in receivers or 1:M fan-out senders multiplex many passages
//   onto one caller-owned Coordinator doorbell with zero busy-yield spinning.
//

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <new>
#include <thread>
#include <unistd.h>
#include <utility>

#if defined(__linux__)
#include <linux/membarrier.h>
#include <sys/syscall.h>
#ifndef MEMBARRIER_CMD_PRIVATE_EXPEDITED
#define MEMBARRIER_CMD_PRIVATE_EXPEDITED (1 << 3)
#endif
#ifndef MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED
#define MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED (1 << 4)
#endif
#endif

#include "coop/context.h"
#include "coop/coordinate_with.h"
#include "coop/coordinator.h"
#include "coop/cooperator.h"
#include "coop/detail/submission_entry.h"
#include "coop/self.h"
#include "coop/thunk.h"

namespace coop::chan
{

enum class GuardedPassageState : uint8_t
{
    Created       = 0,
    RecvOnly      = 1,
    SendRecv      = 2,
    SendShutdown  = 3,
    RecvShutdown  = 4,
    Shutdown      = 5,
};

template<typename T>
struct RecvSide;

template<typename T>
struct SendSide;

namespace detail
{

// One-time process-local asymmetric barrier used only if park/wake is lazily
// enabled for the first time while both endpoints are already attached in
// SendRecv, serializing against any concurrent fence-free TryPush/TryPop.
//
// Under seccomp or environments where SYS_membarrier registration or execution
// fails, MembarrierAvailable() returns false and GuardedPassage initializes
// m_wakeEnabled to true from construction so no wake can ever be lost.
//
inline std::atomic<bool> g_forceMembarrierUnavailableForTesting{false};

inline void SetForceMembarrierUnavailableForTesting(bool unavailable) noexcept
{
    g_forceMembarrierUnavailableForTesting.store(unavailable, std::memory_order_release);
}

inline std::atomic<int>& MembarrierStateStorage() noexcept
{
    static std::atomic<int> s_state{0}; // 0 = uninit, 1 = available, -1 = unavailable
    return s_state;
}

inline bool MembarrierAvailable() noexcept
{
    if (g_forceMembarrierUnavailableForTesting.load(std::memory_order_acquire)) [[unlikely]]
    {
        return false;
    }
#if defined(__linux__) && defined(SYS_membarrier)
    auto& state = MembarrierStateStorage();
    int st = state.load(std::memory_order_acquire);
    if (st == 0) [[unlikely]]
    {
        long rc = ::syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0);
        if (rc == 0)
        {
            rc = ::syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0);
        }
        st = (rc == 0) ? 1 : -1;
        state.store(st, std::memory_order_release);
    }
    return st > 0;
#else
    return false;
#endif
}

inline bool ExpeditePassageWakeBarrier() noexcept
{
    if (!MembarrierAvailable()) [[unlikely]]
    {
        return false;
    }
#if defined(__linux__) && defined(SYS_membarrier)
    if (::syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0) == 0) [[likely]]
    {
        return true;
    }
    MembarrierStateStorage().store(-1, std::memory_order_release);
    return false;
#else
    return false;
#endif
}

struct BindLockGuard
{
    std::atomic_flag& m_flag;

    explicit BindLockGuard(std::atomic_flag& flag) noexcept : m_flag(flag)
    {
        while (m_flag.test_and_set(std::memory_order_acquire))
        {
            coop::detail::WakePause();
        }
    }

    ~BindLockGuard()
    {
        m_flag.clear(std::memory_order_release);
    }

    BindLockGuard(BindLockGuard const&) = delete;
    BindLockGuard& operator=(BindLockGuard const&) = delete;
};

template<typename Passage>
void CompleteRecvTeardown(Passage& passage)
{
    while (true)
    {
        auto s = passage.State();
        if (s == GuardedPassageState::RecvOnly)
        {
            if (passage.TransitionTo(GuardedPassageState::RecvOnly,
                                     GuardedPassageState::Shutdown))
                return;
        }
        else if (s == GuardedPassageState::SendRecv)
        {
            if (passage.TransitionTo(GuardedPassageState::SendRecv,
                                     GuardedPassageState::RecvShutdown))
                return;
        }
        else if (s == GuardedPassageState::SendShutdown)
        {
            if (passage.TransitionTo(GuardedPassageState::SendShutdown,
                                     GuardedPassageState::Shutdown))
                return;
        }
        else
        {
            // RecvShutdown/Shutdown/Created: this side is already accounted
            // for (or was never paired), and no transition is owed.
            //
            return;
        }
    }
}

template<typename Passage>
void CompleteSendTeardown(Passage& passage)
{
    while (true)
    {
        auto s = passage.State();
        if (s == GuardedPassageState::SendRecv)
        {
            if (passage.TransitionTo(GuardedPassageState::SendRecv,
                                     GuardedPassageState::SendShutdown))
                return;
        }
        else if (s == GuardedPassageState::RecvShutdown)
        {
            if (passage.TransitionTo(GuardedPassageState::RecvShutdown,
                                     GuardedPassageState::Shutdown))
                return;
        }
        else
        {
            // SendShutdown/Shutdown: already accounted for. RecvOnly/Created:
            // this side's constructor never committed the handshake, so it
            // owes nothing.
            //
            return;
        }
    }
}

} // namespace detail

// ---------------------------------------------------------------------------
// GuardedPassage<T>: base with flexible array member.
//
// Hot path (TryPush/TryPop) is non-virtual, operates on m_ring[] directly.
//

template<typename T>
struct GuardedPassage
{
    // Use FixedGuardedPassage<T, N> to construct.
    //

    // A full queue leaves the caller's value intact for retry.
    //
    template<typename U = T>
    bool TryPush(U&& value)
    {
        size_t tail = m_tail.load(std::memory_order_relaxed);
        size_t head = m_head.load(std::memory_order_acquire);
        if ((tail - head) == m_capacity)
            return false;
        m_ring[tail % m_capacity] = std::forward<U>(value);
        m_tail.store(tail + 1, std::memory_order_release);
        std::atomic_signal_fence(std::memory_order_seq_cst);
        if (m_wakeEnabled.load(std::memory_order_relaxed)) [[unlikely]]
        {
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (m_consumerWaiting.load(std::memory_order_relaxed)) [[unlikely]]
            {
                NotifyConsumer();
            }
        }
        return true;
    }

    bool TryPop(T& value)
    {
        size_t head = m_head.load(std::memory_order_relaxed);
        size_t tail = m_tail.load(std::memory_order_acquire);
        if (head == tail)
            return false;
        value = std::move(m_ring[head % m_capacity]);
        m_head.store(head + 1, std::memory_order_release);
        std::atomic_signal_fence(std::memory_order_seq_cst);
        if (m_wakeEnabled.load(std::memory_order_relaxed)) [[unlikely]]
        {
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (m_producerWaiting.load(std::memory_order_relaxed)) [[unlikely]]
            {
                NotifyProducer();
            }
        }
        return true;
    }

    bool IsEmpty() const
    {
        return m_head.load(std::memory_order_relaxed) ==
               m_tail.load(std::memory_order_acquire);
    }

    bool IsFull() const
    {
        size_t tail = m_tail.load(std::memory_order_relaxed);
        size_t head = m_head.load(std::memory_order_acquire);
        return (tail - head) == m_capacity;
    }

    size_t Capacity() const noexcept { return m_capacity; }

    GuardedPassageState State() const
    {
        return m_state.load(std::memory_order_acquire);
    }

    bool IsShutdown() const { return State() == GuardedPassageState::Shutdown; }

    uint32_t WakesInFlight() const noexcept
    {
        return m_wakesInFlight.load(std::memory_order_acquire);
    }

    bool IsWakeEnabled() const noexcept
    {
        return m_wakeEnabled.load(std::memory_order_acquire);
    }

    // Returns whether this call performed the transition. A false return means
    // the state was not `expected` -- either a peer moved it first, or the
    // caller's pairing assumption is wrong. Side destructors below re-read and
    // retry on false; other callers are free to ignore the result.
    //
    bool TransitionTo(GuardedPassageState expected, GuardedPassageState next)
    {
        return m_state.compare_exchange_strong(expected, next,
            std::memory_order_seq_cst, std::memory_order_acquire);
    }

    // Destructor waits for Shutdown -- the terminal state only reached once both
    // RecvSide and SendSide have run their destructors -- AND for any in-flight
    // embedded SubmissionEntry wake notifications to finish retiring. On the
    // healthy path that handshake completes within microseconds of the second
    // side tearing down.
    //
    // A caller can drop the last reference to a passage whose peer side never ran
    // its destructor at all (e.g. a context torn down before constructing its
    // side, or one whose side object was destroyed without transitioning state --
    // both are pairing bugs at the call site, not something this destructor can
    // detect ahead of time). Waiting unboundedly for that peer turns a call-site
    // bug into a permanently wedged thread -- worse than the bug itself, and it
    // masks the bug rather than surfacing it. So the wait is bounded: 5 seconds
    // (no existing coop precedent covers a destructor spin; this is a generous
    // multiple of the healthy-path handshake latency, chosen purely as a hang
    // backstop) with the same doubling backoff as the healthy wait. Expiry aborts
    // in every build: elapsed time cannot prove the peer has stopped accessing
    // the passage, so returning would let destruction reclaim live storage.
    //
    ~GuardedPassage() { WaitForShutdown(); }

protected:
    friend struct RecvSide<T>;
    friend struct SendSide<T>;

    static constexpr uint32_t kWakeIdle   = 0;
    static constexpr uint32_t kWakeQueued = 1;
    static constexpr uint32_t kWakeDirty  = 2;

    struct WakeEntry : coop::SubmissionEntry
    {
        GuardedPassage* m_owner{nullptr};
    };

    bool IsSendSideDone() const noexcept
    {
        auto s = State();
        return s == GuardedPassageState::SendShutdown || s == GuardedPassageState::Shutdown;
    }

    bool IsRecvSideDone() const noexcept
    {
        auto s = State();
        return s == GuardedPassageState::RecvShutdown || s == GuardedPassageState::Shutdown;
    }

    void EnableWake() noexcept
    {
        if (m_wakeEnabled.load(std::memory_order_acquire)) [[likely]]
        {
            return;
        }
        EnableWakeSlow();
    }

    [[gnu::noinline]]
    void EnableWakeSlow() noexcept
    {
        if (!m_wakeEnabled.exchange(true, std::memory_order_seq_cst))
        {
            if (m_state.load(std::memory_order_seq_cst) == GuardedPassageState::SendRecv)
            {
                if (!detail::ExpeditePassageWakeBarrier()) [[unlikely]]
                {
                    // Dynamic post-construction membarrier refusal (e.g. seccomp installed after
                    // GuardedPassage construction): yield briefly so any concurrent store-buffered
                    // TryPush/TryPop retires before the waiter arms. Subsequent passages start
                    // with m_wakeEnabled == true from construction.
                    //
                    std::this_thread::yield();
                }
            }
        }
    }

    void BindConsumerWake(Cooperator* coop, Coordinator* doorbell) noexcept
    {
        assert(coop != nullptr && "RecvSide::BindWake requires non-null Cooperator*");
        assert(doorbell != nullptr && "RecvSide::BindWake requires non-null Coordinator*");
        assert(Cooperator::thread_cooperator == coop &&
               "RecvSide::BindWake must run on the bound Cooperator");
        EnableWake();
        detail::BindLockGuard lock(m_consumerBindLock);
        m_boundConsumerCoord = doorbell;
        m_consumerCoord = doorbell;
        m_consumerCoop.store(coop, std::memory_order_release);
    }

    void UnbindConsumerWake() noexcept
    {
        detail::BindLockGuard lock(m_consumerBindLock);
        m_consumerWaiting.store(false, std::memory_order_release);
        [[maybe_unused]] Cooperator* bound = m_consumerCoop.load(std::memory_order_relaxed);
        assert(bound == nullptr || Cooperator::thread_cooperator == nullptr ||
               Cooperator::thread_cooperator == bound);
        m_boundConsumerCoord = nullptr;
        m_consumerCoord = nullptr;
        m_consumerCoop.store(nullptr, std::memory_order_release);
    }

    Coordinator* ArmConsumerWait(Context* ctx) noexcept
    {
        Cooperator* coop = ctx->GetCooperator();
        assert(coop != nullptr && Cooperator::thread_cooperator == coop);
        Coordinator* coord =
            m_boundConsumerCoord ? m_boundConsumerCoord : &m_defaultConsumerCoord;
        if (!coord->IsHeld())
        {
            [[maybe_unused]] bool acquired = coord->TryAcquire(ctx);
            assert(acquired);
        }
        {
            detail::BindLockGuard lock(m_consumerBindLock);
            m_consumerCoord = coord;
            m_consumerCoop.store(coop, std::memory_order_release);
            m_consumerWaiting.store(true, std::memory_order_release);
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return coord;
    }

    bool ArmBoundConsumerWake() noexcept
    {
        EnableWake();
        {
            detail::BindLockGuard lock(m_consumerBindLock);
            [[maybe_unused]] Cooperator* coop = m_consumerCoop.load(std::memory_order_relaxed);
            assert(coop != nullptr && "RecvSide::ArmWake requires BindWake first");
            assert(Cooperator::thread_cooperator == coop &&
                   "RecvSide::ArmWake must run on the bound Cooperator");

            Coordinator* coord = m_consumerCoord;
            assert(coord != nullptr && "RecvSide::ArmWake requires a bound Coordinator");
            if (!coord->IsHeld())
            {
                [[maybe_unused]] bool acquired = coord->TryAcquire();
                assert(acquired);
            }
            m_consumerWaiting.store(true, std::memory_order_release);
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);

        if (!IsEmpty() || IsSendSideDone())
        {
            DisarmConsumerWake();
            return true;
        }
        return false;
    }

    void DisarmConsumerWake() noexcept
    {
        if (m_consumerWaiting.load(std::memory_order_relaxed))
        {
            detail::BindLockGuard lock(m_consumerBindLock);
            m_consumerWaiting.store(false, std::memory_order_release);
        }
    }

    void BindProducerWake(Cooperator* coop, Coordinator* doorbell) noexcept
    {
        assert(coop != nullptr && "SendSide::BindWake requires non-null Cooperator*");
        assert(doorbell != nullptr && "SendSide::BindWake requires non-null Coordinator*");
        assert(Cooperator::thread_cooperator == coop &&
               "SendSide::BindWake must run on the bound Cooperator");
        EnableWake();
        detail::BindLockGuard lock(m_producerBindLock);
        m_boundProducerCoord = doorbell;
        m_producerCoord = doorbell;
        m_producerCoop.store(coop, std::memory_order_release);
    }

    void UnbindProducerWake() noexcept
    {
        detail::BindLockGuard lock(m_producerBindLock);
        m_producerWaiting.store(false, std::memory_order_release);
        [[maybe_unused]] Cooperator* bound = m_producerCoop.load(std::memory_order_relaxed);
        assert(bound == nullptr || Cooperator::thread_cooperator == nullptr ||
               Cooperator::thread_cooperator == bound);
        m_boundProducerCoord = nullptr;
        m_producerCoord = nullptr;
        m_producerCoop.store(nullptr, std::memory_order_release);
    }

    Coordinator* ArmProducerWait(Context* ctx) noexcept
    {
        Cooperator* coop = ctx->GetCooperator();
        assert(coop != nullptr && Cooperator::thread_cooperator == coop);
        Coordinator* coord =
            m_boundProducerCoord ? m_boundProducerCoord : &m_defaultProducerCoord;
        if (!coord->IsHeld())
        {
            [[maybe_unused]] bool acquired = coord->TryAcquire(ctx);
            assert(acquired);
        }
        {
            detail::BindLockGuard lock(m_producerBindLock);
            m_producerCoord = coord;
            m_producerCoop.store(coop, std::memory_order_release);
            m_producerWaiting.store(true, std::memory_order_release);
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return coord;
    }

    bool ArmBoundProducerWake() noexcept
    {
        EnableWake();
        {
            detail::BindLockGuard lock(m_producerBindLock);
            [[maybe_unused]] Cooperator* coop = m_producerCoop.load(std::memory_order_relaxed);
            assert(coop != nullptr && "SendSide::ArmWake requires BindWake first");
            assert(Cooperator::thread_cooperator == coop &&
                   "SendSide::ArmWake must run on the bound Cooperator");

            Coordinator* coord = m_producerCoord;
            assert(coord != nullptr && "SendSide::ArmWake requires a bound Coordinator");
            if (!coord->IsHeld())
            {
                [[maybe_unused]] bool acquired = coord->TryAcquire();
                assert(acquired);
            }
            m_producerWaiting.store(true, std::memory_order_release);
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);

        if (!IsFull() || IsRecvSideDone())
        {
            DisarmProducerWake();
            return true;
        }
        return false;
    }

    void DisarmProducerWake() noexcept
    {
        if (m_producerWaiting.load(std::memory_order_relaxed))
        {
            detail::BindLockGuard lock(m_producerBindLock);
            m_producerWaiting.store(false, std::memory_order_release);
        }
    }

    [[gnu::noinline]]
    void NotifyConsumer() noexcept
    {
        Cooperator* target = m_consumerCoop.load(std::memory_order_acquire);
        if (target == nullptr)
        {
            return;
        }

        if (Cooperator::thread_cooperator == target)
        {
            detail::BindLockGuard lock(m_consumerBindLock);
            if (m_consumerCoop.load(std::memory_order_relaxed) == target &&
                m_consumerWaiting.load(std::memory_order_acquire))
            {
                m_consumerWaiting.store(false, std::memory_order_release);
                Coordinator* coord = m_consumerCoord;
                if (coord != nullptr && coord->IsHeld())
                {
                    coord->Release(nullptr, false);
                }
            }
            return;
        }

        uint32_t state = m_consumerWakeState.load(std::memory_order_acquire);
        while (true)
        {
            if (state == kWakeDirty)
            {
                return;
            }
            if (state == kWakeIdle)
            {
                if (m_consumerWakeState.compare_exchange_weak(
                        state, kWakeQueued,
                        std::memory_order_acq_rel, std::memory_order_acquire))
                {
                    m_wakesInFlight.fetch_add(1, std::memory_order_acq_rel);
                    Cooperator* currentTarget = m_consumerCoop.load(std::memory_order_acquire);
                    if (currentTarget == nullptr ||
                        !currentTarget->PostCompletionNotification(&m_consumerWakeEntry))
                    {
                        m_consumerWakeState.store(kWakeIdle, std::memory_order_release);
                        m_wakesInFlight.fetch_sub(1, std::memory_order_acq_rel);
                    }
                    return;
                }
            }
            else
            {
                if (m_consumerWakeState.compare_exchange_weak(
                        state, kWakeDirty,
                        std::memory_order_acq_rel, std::memory_order_acquire))
                {
                    return;
                }
            }
        }
    }

    [[gnu::noinline]]
    void NotifyProducer() noexcept
    {
        Cooperator* target = m_producerCoop.load(std::memory_order_acquire);
        if (target == nullptr)
        {
            return;
        }

        if (Cooperator::thread_cooperator == target)
        {
            detail::BindLockGuard lock(m_producerBindLock);
            if (m_producerCoop.load(std::memory_order_relaxed) == target &&
                m_producerWaiting.load(std::memory_order_acquire))
            {
                m_producerWaiting.store(false, std::memory_order_release);
                Coordinator* coord = m_producerCoord;
                if (coord != nullptr && coord->IsHeld())
                {
                    coord->Release(nullptr, false);
                }
            }
            return;
        }

        uint32_t state = m_producerWakeState.load(std::memory_order_acquire);
        while (true)
        {
            if (state == kWakeDirty)
            {
                return;
            }
            if (state == kWakeIdle)
            {
                if (m_producerWakeState.compare_exchange_weak(
                        state, kWakeQueued,
                        std::memory_order_acq_rel, std::memory_order_acquire))
                {
                    m_wakesInFlight.fetch_add(1, std::memory_order_acq_rel);
                    Cooperator* currentTarget = m_producerCoop.load(std::memory_order_acquire);
                    if (currentTarget == nullptr ||
                        !currentTarget->PostCompletionNotification(&m_producerWakeEntry))
                    {
                        m_producerWakeState.store(kWakeIdle, std::memory_order_release);
                        m_wakesInFlight.fetch_sub(1, std::memory_order_acq_rel);
                    }
                    return;
                }
            }
            else
            {
                if (m_producerWakeState.compare_exchange_weak(
                        state, kWakeDirty,
                        std::memory_order_acq_rel, std::memory_order_acquire))
                {
                    return;
                }
            }
        }
    }

    static void InvokeConsumerWake(coop::SubmissionEntry* entry, coop::Context* ctx) noexcept
    {
        GuardedPassage* self = static_cast<WakeEntry*>(entry)->m_owner;
        while (true)
        {
            uint32_t prev = kWakeDirty;
            self->m_consumerWakeState.compare_exchange_strong(
                prev, kWakeQueued,
                std::memory_order_acq_rel, std::memory_order_relaxed);

            bool migrated = false;
            {
                detail::BindLockGuard lock(self->m_consumerBindLock);
                Cooperator* target = self->m_consumerCoop.load(std::memory_order_relaxed);
                if (target != nullptr && Cooperator::thread_cooperator == target)
                {
                    if (self->m_consumerWaiting.load(std::memory_order_acquire))
                    {
                        Coordinator* coord = self->m_consumerCoord;
                        if (coord != nullptr && coord->IsHeld())
                        {
                            coord->Release(ctx, false);
                        }
                    }
                }
                else if (target != nullptr && Cooperator::thread_cooperator != nullptr)
                {
                    migrated = true;
                }
            }

            uint32_t expected = kWakeQueued;
            if (self->m_consumerWakeState.compare_exchange_strong(
                    expected, kWakeIdle,
                    std::memory_order_acq_rel, std::memory_order_acquire))
            {
                if (migrated && self->m_consumerWaiting.load(std::memory_order_acquire))
                {
                    self->NotifyConsumer();
                }
                return;
            }

            if (migrated)
            {
                self->m_consumerWakeState.store(kWakeIdle, std::memory_order_release);
                self->NotifyConsumer();
                return;
            }
        }
    }

    static void InvokeProducerWake(coop::SubmissionEntry* entry, coop::Context* ctx) noexcept
    {
        GuardedPassage* self = static_cast<WakeEntry*>(entry)->m_owner;
        while (true)
        {
            uint32_t prev = kWakeDirty;
            self->m_producerWakeState.compare_exchange_strong(
                prev, kWakeQueued,
                std::memory_order_acq_rel, std::memory_order_relaxed);

            bool migrated = false;
            {
                detail::BindLockGuard lock(self->m_producerBindLock);
                Cooperator* target = self->m_producerCoop.load(std::memory_order_relaxed);
                if (target != nullptr && Cooperator::thread_cooperator == target)
                {
                    if (self->m_producerWaiting.load(std::memory_order_acquire))
                    {
                        Coordinator* coord = self->m_producerCoord;
                        if (coord != nullptr && coord->IsHeld())
                        {
                            coord->Release(ctx, false);
                        }
                    }
                }
                else if (target != nullptr && Cooperator::thread_cooperator != nullptr)
                {
                    migrated = true;
                }
            }

            uint32_t expected = kWakeQueued;
            if (self->m_producerWakeState.compare_exchange_strong(
                    expected, kWakeIdle,
                    std::memory_order_acq_rel, std::memory_order_acquire))
            {
                if (migrated && self->m_producerWaiting.load(std::memory_order_acquire))
                {
                    self->NotifyProducer();
                }
                return;
            }

            if (migrated)
            {
                self->m_producerWakeState.store(kWakeIdle, std::memory_order_release);
                self->NotifyProducer();
                return;
            }
        }
    }

    static void DestroyWake(coop::SubmissionEntry* entry) noexcept
    {
        GuardedPassage* self = static_cast<WakeEntry*>(entry)->m_owner;
        // Final touch of `self` on the target cooperator's drain: releases WaitForShutdown().
        //
        self->m_wakesInFlight.fetch_sub(1, std::memory_order_acq_rel);
    }

    void TeardownRecvEndpoint() noexcept
    {
        m_wakesInFlight.fetch_add(1, std::memory_order_acq_rel);

        {
            detail::BindLockGuard lock(m_consumerBindLock);
            m_consumerWaiting.store(false, std::memory_order_release);
            m_boundConsumerCoord = nullptr;
            m_consumerCoord = nullptr;
            m_consumerCoop.store(nullptr, std::memory_order_release);
        }

        detail::CompleteRecvTeardown(*this);

        if (m_wakeEnabled.load(std::memory_order_seq_cst))
        {
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (m_producerWaiting.load(std::memory_order_relaxed))
            {
                NotifyProducer();
            }
        }

        m_wakesInFlight.fetch_sub(1, std::memory_order_acq_rel);
    }

    void ReleaseUnpairedRecvEndpoint() noexcept
    {
        m_wakesInFlight.fetch_add(1, std::memory_order_acq_rel);

        if (State() == GuardedPassageState::RecvOnly)
        {
            {
                detail::BindLockGuard lock(m_consumerBindLock);
                m_consumerWaiting.store(false, std::memory_order_release);
                m_boundConsumerCoord = nullptr;
                m_consumerCoord = nullptr;
                m_consumerCoop.store(nullptr, std::memory_order_release);
            }
            TransitionTo(GuardedPassageState::RecvOnly, GuardedPassageState::Shutdown);
        }

        m_wakesInFlight.fetch_sub(1, std::memory_order_acq_rel);
    }

    void TeardownSendEndpoint() noexcept
    {
        m_wakesInFlight.fetch_add(1, std::memory_order_acq_rel);

        {
            detail::BindLockGuard lock(m_producerBindLock);
            m_producerWaiting.store(false, std::memory_order_release);
            m_boundProducerCoord = nullptr;
            m_producerCoord = nullptr;
            m_producerCoop.store(nullptr, std::memory_order_release);
        }

        detail::CompleteSendTeardown(*this);

        if (m_wakeEnabled.load(std::memory_order_seq_cst))
        {
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (m_consumerWaiting.load(std::memory_order_relaxed))
            {
                NotifyConsumer();
            }
        }

        m_wakesInFlight.fetch_sub(1, std::memory_order_acq_rel);
    }

    // The storage owner must wait before destroying its elements.
    //
    void WaitForShutdown()
    {
        if (m_state.load(std::memory_order_acquire) == GuardedPassageState::Created &&
            m_wakesInFlight.load(std::memory_order_acquire) == 0)
        {
            return;
        }

        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        int backoffUs = 10;
        int coopYieldSpins = 0;

        while (m_state.load(std::memory_order_acquire) != GuardedPassageState::Shutdown ||
               m_wakesInFlight.load(std::memory_order_acquire) != 0)
        {
            if (std::chrono::steady_clock::now() >= deadline)
            {
                GuardedPassageState stuck = m_state.load(std::memory_order_acquire);
                uint32_t inFlight = m_wakesInFlight.load(std::memory_order_acquire);
                fprintf(stderr,
                    "coop::chan::GuardedPassage: destructor timed out waiting for "
                    "Shutdown, state stuck at %d (wakesInFlight=%u); aborting before "
                    "reclaiming live storage\n",
                    static_cast<int>(stuck), inFlight);
                std::abort();
            }

            Cooperator* co = Cooperator::thread_cooperator;
            if (coop::CanYield())
            {
                co->Scheduled()->Yield(true);
                if (m_state.load(std::memory_order_acquire) == GuardedPassageState::Shutdown &&
                    m_wakesInFlight.load(std::memory_order_acquire) == 0)
                {
                    break;
                }
                if (coopYieldSpins < 32)
                {
                    ++coopYieldSpins;
                    continue;
                }
            }
            else if (co != nullptr && co->CanPumpSubmissionsInline())
            {
                co->DrainSubmissions();
                if (m_state.load(std::memory_order_acquire) == GuardedPassageState::Shutdown &&
                    m_wakesInFlight.load(std::memory_order_acquire) == 0)
                {
                    break;
                }
            }

            usleep(backoffUs);
            if (backoffUs < 10000)
                backoffUs *= 2;
        }
    }

    // Only constructed by FixedGuardedPassage.
    //
    explicit GuardedPassage(size_t capacity)
    : m_wakeEnabled(!detail::MembarrierAvailable())
    , m_capacity(capacity)
    {
        m_consumerWakeEntry.m_owner = this;
        m_consumerWakeEntry.m_inline = true;
        m_consumerWakeEntry.m_invoke = &GuardedPassage::InvokeConsumerWake;
        m_consumerWakeEntry.m_destroy = &GuardedPassage::DestroyWake;

        m_producerWakeEntry.m_owner = this;
        m_producerWakeEntry.m_inline = true;
        m_producerWakeEntry.m_invoke = &GuardedPassage::InvokeProducerWake;
        m_producerWakeEntry.m_destroy = &GuardedPassage::DestroyWake;
    }

    GuardedPassage(GuardedPassage const&) = delete;
    GuardedPassage& operator=(GuardedPassage const&) = delete;

    std::atomic<GuardedPassageState>  m_state{GuardedPassageState::Created};
    std::atomic<bool>                 m_wakeEnabled{false};
    std::atomic<uint32_t>             m_wakesInFlight{0};

    alignas(64) std::atomic<size_t>   m_tail{0};
    alignas(64) std::atomic<size_t>   m_head{0};

    alignas(64) std::atomic<bool>     m_consumerWaiting{false};
    std::atomic_flag                  m_consumerBindLock = ATOMIC_FLAG_INIT;
    std::atomic<uint32_t>             m_consumerWakeState{kWakeIdle};
    std::atomic<Cooperator*>          m_consumerCoop{nullptr};
    Coordinator*                      m_consumerCoord{nullptr};
    Coordinator*                      m_boundConsumerCoord{nullptr};
    Coordinator                       m_defaultConsumerCoord{};
    WakeEntry                         m_consumerWakeEntry{};

    alignas(64) std::atomic<bool>     m_producerWaiting{false};
    std::atomic_flag                  m_producerBindLock = ATOMIC_FLAG_INIT;
    std::atomic<uint32_t>             m_producerWakeState{kWakeIdle};
    std::atomic<Cooperator*>          m_producerCoop{nullptr};
    Coordinator*                      m_producerCoord{nullptr};
    Coordinator*                      m_boundProducerCoord{nullptr};
    Coordinator                       m_defaultProducerCoord{};
    WakeEntry                         m_producerWakeEntry{};

    alignas(64) size_t                m_capacity;
    T                                 m_ring[0];  // flexible array — storage follows
};

// ---------------------------------------------------------------------------
// FixedGuardedPassage<T, N>: contiguous storage for N elements.
// m_ring[0] overlaps m_storage[0].
//

template<typename T, size_t N>
struct FixedGuardedPassage : GuardedPassage<T>
{
    static_assert(N > 0, "Capacity must be positive");

    FixedGuardedPassage() : GuardedPassage<T>(N)
    {
        assert(static_cast<void*>(&this->m_ring[0]) == static_cast<void*>(&m_storage[0]) &&
               "FixedGuardedPassage::m_storage[0] must overlap GuardedPassage::m_ring[0]");
    }
    ~FixedGuardedPassage() { this->WaitForShutdown(); }

private:
    T m_storage[N];
};

// ---------------------------------------------------------------------------
// RecvSide<T>: RAII consumer guard. Operates on GuardedPassage<T>*.
//

template<typename T>
struct RecvSide
{
    explicit RecvSide(GuardedPassage<T>& core) : m_core(&core)
    {
        core.TransitionTo(GuardedPassageState::Created, GuardedPassageState::RecvOnly);
    }

    // The peer side can be tearing down concurrently on another thread -- that is
    // the normal case for a passage bridging two cooperators. Reading the state
    // once and issuing a single CAS loses that race: both sides observe SendRecv,
    // one CAS wins, and the loser's CAS silently fails, leaving the passage parked
    // at SendShutdown/RecvShutdown with no side left alive to move it to Shutdown.
    // Re-read and retry until this side's transition actually lands.
    //
    ~RecvSide()
    {
        if (!m_core) return;
        m_core->TeardownRecvEndpoint();
    }

    RecvSide(RecvSide const&) = delete;
    RecvSide& operator=(RecvSide const&) = delete;
    RecvSide(RecvSide&& o) noexcept : m_core(o.m_core) { o.m_core = nullptr; }
    RecvSide& operator=(RecvSide&& o) noexcept
    {
        if (this != &o)
        {
            if (m_core)
            {
                m_core->TeardownRecvEndpoint();
            }
            m_core = o.m_core;
            o.m_core = nullptr;
        }
        return *this;
    }

    void Release()
    {
        if (!m_core) return;
        m_core->ReleaseUnpairedRecvEndpoint();
        m_core = nullptr;
    }

    bool TryPop(T& value) { return m_core->TryPop(value); }
    bool IsEmpty() const { return m_core->IsEmpty(); }

    bool SenderDone() const
    {
        return m_core->IsSendSideDone();
    }

    // Cooperative blocking pop. Parks without busy-spinning when the ring is
    // empty until an item arrives (returns true) or the sender tears down and
    // all queued items have been drained (returns false).
    //
    bool Pop(Context* ctx, T& value)
    {
        return PopWait<false>(ctx, value);
    }

    bool Pop(T& value)
    {
        return PopWait<false>(Self(), value);
    }

    // Kill- and deadline-aware cooperative blocking pop. Returns false if ctx
    // is cancelled before an item can be popped, or if the sender tears down
    // with an empty ring.
    //
    bool PopKill(Context* ctx, T& value)
    {
        return PopWait<true>(ctx, value);
    }

    bool PopKill(T& value)
    {
        return PopWait<true>(Self(), value);
    }

    // Multi-passage N:1 fan-in doorbell API:
    // BindWake attaches this endpoint's consumer wake channel to a caller-owned
    // shared Coordinator on `coop`. When a round-robin TryPop sweep across all
    // endpoints finds every ring empty, call ArmWake() on each live endpoint:
    // - ArmWake() returns true immediately (leaving this endpoint disarmed) if
    //   an item arrived or the sender shut down — disarm previously armed
    //   siblings via DisarmWake() and drain immediately.
    // - If ArmWake() returns false across all live endpoints, park once via
    //   CoordinateWith(ctx, doorbell) or CoordinateWithKill(ctx, doorbell),
    //   then DisarmWake() after resuming.
    //
    void BindWake(Cooperator* coop, Coordinator* doorbell)
    {
        assert(m_core != nullptr);
        m_core->BindConsumerWake(coop, doorbell);
    }

    void BindWake(Context* ctx, Coordinator* doorbell)
    {
        assert(ctx != nullptr);
        BindWake(ctx->GetCooperator(), doorbell);
    }

    void UnbindWake() noexcept
    {
        if (m_core)
        {
            m_core->UnbindConsumerWake();
        }
    }

    bool ArmWake()
    {
        assert(m_core != nullptr);
        return m_core->ArmBoundConsumerWake();
    }

    void DisarmWake() noexcept
    {
        if (m_core)
        {
            m_core->DisarmConsumerWake();
        }
    }

    void CancelWake() noexcept { DisarmWake(); }

private:
    template<bool KillAware>
    bool PopWait(Context* ctx, T& value)
    {
        assert(m_core != nullptr);
        assert(ctx != nullptr && ctx->GetCooperator() == Cooperator::thread_cooperator);

        if constexpr (KillAware)
        {
            if (coop::detail::KillAwareWaitCancelled(ctx))
            {
                return false;
            }
        }

        if (TryPop(value))
        {
            return true;
        }
        if (SenderDone())
        {
            return TryPop(value);
        }

        return PopWaitSlow<KillAware>(ctx, value);
    }

    template<bool KillAware>
    [[gnu::noinline]]
    bool PopWaitSlow(Context* ctx, T& value)
    {
        coop::detail::AssertNotInThunk();
        m_core->EnableWake();
        [[maybe_unused]] coop::detail::ConditionalCompletionWaitGuard<!KillAware>
            completionWait(ctx->GetCooperator());

        while (true)
        {
            if constexpr (KillAware)
            {
                if (coop::detail::KillAwareWaitCancelled(ctx))
                {
                    m_core->DisarmConsumerWake();
                    return false;
                }
            }

            if (TryPop(value))
            {
                m_core->DisarmConsumerWake();
                return true;
            }
            if (SenderDone())
            {
                m_core->DisarmConsumerWake();
                return TryPop(value);
            }

            Coordinator* coord = m_core->ArmConsumerWait(ctx);

            if (TryPop(value))
            {
                m_core->DisarmConsumerWake();
                return true;
            }
            if (SenderDone())
            {
                m_core->DisarmConsumerWake();
                return TryPop(value);
            }

            if constexpr (KillAware)
            {
                auto r = CoordinateWithKill(ctx, coord);
                if (r.Killed())
                {
                    m_core->DisarmConsumerWake();
                    return false;
                }
            }
            else
            {
                CoordinateWith(ctx, coord);
            }
        }
    }

    GuardedPassage<T>* m_core;
};

// ---------------------------------------------------------------------------
// SendSide<T>: RAII producer guard. Operates on GuardedPassage<T>*.
//

template<typename T>
struct SendSide
{
    explicit SendSide(GuardedPassage<T>& core) : m_core(&core)
    {
        core.TransitionTo(GuardedPassageState::RecvOnly, GuardedPassageState::SendRecv);
    }

    // Retries for the same reason ~RecvSide does: a single read-then-CAS loses a
    // concurrent teardown race against the peer side and parks the passage one
    // transition short of Shutdown.
    //
    ~SendSide()
    {
        if (!m_core) return;
        m_core->TeardownSendEndpoint();
    }

    SendSide(SendSide const&) = delete;
    SendSide& operator=(SendSide const&) = delete;
    SendSide(SendSide&& o) noexcept : m_core(o.m_core) { o.m_core = nullptr; }
    SendSide& operator=(SendSide&& o) noexcept
    {
        if (this != &o)
        {
            if (m_core)
            {
                m_core->TeardownSendEndpoint();
            }
            m_core = o.m_core;
            o.m_core = nullptr;
        }
        return *this;
    }

    template<typename U = T>
    bool TryPush(U&& value) { return m_core->TryPush(std::forward<U>(value)); }

    bool IsFull() const { return m_core->IsFull(); }

    bool ReceiverDone() const
    {
        return m_core->IsRecvSideDone();
    }

    // Cooperative blocking push. Parks without busy-spinning when the ring is
    // full until space frees up (returns true) or the receiver tears down
    // (returns false, leaving `value` intact for the caller).
    //
    template<typename U = T>
    bool Push(Context* ctx, U&& value)
    {
        return PushWait<false>(ctx, std::forward<U>(value));
    }

    template<typename U = T>
    bool Push(U&& value)
    {
        return PushWait<false>(Self(), std::forward<U>(value));
    }

    // Kill- and deadline-aware cooperative blocking push. Returns false (leaving
    // `value` intact) if ctx is cancelled or the receiver tears down before the
    // value is enqueued.
    //
    template<typename U = T>
    bool PushKill(Context* ctx, U&& value)
    {
        return PushWait<true>(ctx, std::forward<U>(value));
    }

    template<typename U = T>
    bool PushKill(U&& value)
    {
        return PushWait<true>(Self(), std::forward<U>(value));
    }

    // Symmetric multi-passage 1:M fan-out doorbell API.
    //
    void BindWake(Cooperator* coop, Coordinator* doorbell)
    {
        assert(m_core != nullptr);
        m_core->BindProducerWake(coop, doorbell);
    }

    void BindWake(Context* ctx, Coordinator* doorbell)
    {
        assert(ctx != nullptr);
        BindWake(ctx->GetCooperator(), doorbell);
    }

    void UnbindWake() noexcept
    {
        if (m_core)
        {
            m_core->UnbindProducerWake();
        }
    }

    bool ArmWake()
    {
        assert(m_core != nullptr);
        return m_core->ArmBoundProducerWake();
    }

    void DisarmWake() noexcept
    {
        if (m_core)
        {
            m_core->DisarmProducerWake();
        }
    }

    void CancelWake() noexcept { DisarmWake(); }

private:
    template<bool KillAware, typename U>
    bool PushWait(Context* ctx, U&& value)
    {
        assert(m_core != nullptr);
        assert(ctx != nullptr && ctx->GetCooperator() == Cooperator::thread_cooperator);

        if constexpr (KillAware)
        {
            if (coop::detail::KillAwareWaitCancelled(ctx))
            {
                return false;
            }
        }

        if (ReceiverDone())
        {
            return false;
        }

        if (TryPush(std::forward<U>(value)))
        {
            return true;
        }

        if (ReceiverDone())
        {
            return false;
        }

        return PushWaitSlow<KillAware>(ctx, std::forward<U>(value));
    }

    template<bool KillAware, typename U>
    [[gnu::noinline]]
    bool PushWaitSlow(Context* ctx, U&& value)
    {
        coop::detail::AssertNotInThunk();
        m_core->EnableWake();
        [[maybe_unused]] coop::detail::ConditionalCompletionWaitGuard<!KillAware>
            completionWait(ctx->GetCooperator());

        while (true)
        {
            if constexpr (KillAware)
            {
                if (coop::detail::KillAwareWaitCancelled(ctx))
                {
                    m_core->DisarmProducerWake();
                    return false;
                }
            }

            if (ReceiverDone())
            {
                m_core->DisarmProducerWake();
                return false;
            }

            if (TryPush(std::forward<U>(value)))
            {
                m_core->DisarmProducerWake();
                return true;
            }

            Coordinator* coord = m_core->ArmProducerWait(ctx);

            if (ReceiverDone())
            {
                m_core->DisarmProducerWake();
                return false;
            }

            if (TryPush(std::forward<U>(value)))
            {
                m_core->DisarmProducerWake();
                return true;
            }

            if constexpr (KillAware)
            {
                auto r = CoordinateWithKill(ctx, coord);
                if (r.Killed())
                {
                    m_core->DisarmProducerWake();
                    return false;
                }
            }
            else
            {
                CoordinateWith(ctx, coord);
            }
        }
    }

    GuardedPassage<T>* m_core;
};

} // namespace coop::chan
