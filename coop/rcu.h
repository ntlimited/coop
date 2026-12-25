#pragma once

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "coop/burst.h"
#include "coop/cooperator.h"

namespace coop
{
namespace rcu
{

// Zero-instruction read-side RCU / userspace CONFIG_PREEMPT_NONE QSBR guard.
//
// Because a coop Context never migrates across OS threads, is never preempted by a sibling Context
// on its owning Cooperator, and is forbidden from suspending inside NoYieldScope, every scheduler
// dispatch boundary and every idle io_uring park on a Cooperator is an automatic quiescent state.
//
// Read-side critical sections therefore require zero shared-memory writes, zero thread-local
// counter updates, and zero hardware memory fences: in NDEBUG release builds (without
// COOP_ENABLE_BURST_CHECKS), Guard compiles down to compiler-only signal fences and zero machine
// instructions on both x86_64 and aarch64.
//
struct [[maybe_unused]] Guard
{
    explicit Guard(char const* site = __builtin_FUNCTION()) noexcept
    : m_noYield(site)
    {
        std::atomic_signal_fence(std::memory_order_acquire);
    }

    ~Guard() noexcept
    {
        std::atomic_signal_fence(std::memory_order_release);
    }

    Guard(Guard const&) = delete;
    Guard& operator=(Guard const&) = delete;
    Guard(Guard&&) = delete;
    Guard& operator=(Guard&&) = delete;

    constexpr BurstToken Token() const noexcept { return m_noYield.Token(); }

  private:
    [[no_unique_address]] NoYieldScope m_noYield;
};

#if !COOP_BURST_CHECKS_ACTIVE
static_assert(std::is_empty_v<Guard>);
static_assert(sizeof(Guard) == 1);
#endif

// Acquire-load an RCU-protected pointer under proof of a live Guard.
//
template<typename T>
[[nodiscard]] inline T* Load(std::atomic<T*> const& ptr, Guard const&) noexcept
{
    return ptr.load(std::memory_order_acquire);
}

// Publish a newly initialized pointer to RCU readers.
//
template<typename T>
inline void Store(std::atomic<T*>& ptr, T* desired) noexcept
{
    ptr.store(desired, std::memory_order_release);
}

// Atomically swap in a newly initialized pointer and return the displaced version for retirement.
//
template<typename T>
[[nodiscard]] inline T* Exchange(std::atomic<T*>& ptr, T* desired) noexcept
{
    return ptr.exchange(desired, std::memory_order_acq_rel);
}

// Intrusive retirement node. Embed in RCU-managed objects for zero-allocation retirement, or pass
// non-intrusive pointers to the typed Retire<T>(T*) overload below.
//
struct RetireEntry
{
    RetireEntry* m_next{nullptr};
    uint64_t     m_graceEpoch{0};
    void         (*m_reclaim)(RetireEntry*) noexcept {nullptr};
};

// Advance the global grace-period epoch and enqueue an intrusive RetireEntry onto the current
// cooperator's retire list. Safe to call both outside and inside an active rcu::Guard.
//
void Retire(RetireEntry* entry) noexcept;

// Enqueue a pre-linked FIFO chain [head..tail] of count unlinked entries under a single global
// grace-period advancement.
//
void RetireBatch(RetireEntry* head, RetireEntry* tail, size_t count) noexcept;

namespace detail
{

template<typename T>
struct BoxedRetireEntry final : RetireEntry
{
    T*   m_ptr;
    void (*m_deleter)(T*) noexcept;

    BoxedRetireEntry(T* ptr, void (*deleter)(T*) noexcept) noexcept
    : m_ptr(ptr)
    , m_deleter(deleter)
    {
        m_reclaim = [](RetireEntry* base) noexcept
        {
            auto* self = static_cast<BoxedRetireEntry*>(base);
            if (self->m_deleter != nullptr)
            {
                self->m_deleter(self->m_ptr);
            }
            else
            {
                delete self->m_ptr;
            }
            delete self;
        };
    }
};

} // end namespace detail

// Typed retirement helper. Intrusive types deriving from RetireEntry use zero heap allocation
// (defaulting m_reclaim to `delete static_cast<T*>(e)` when unset and no custom deleter is given);
// non-intrusive types allocate a small wrapper node reclaimed alongside the retired object.
//
template<typename T>
requires (!std::is_same_v<std::remove_cv_t<T>, RetireEntry>)
inline void Retire(T* ptr, void (*deleter)(T*) noexcept = nullptr)
{
    if (ptr == nullptr)
    {
        return;
    }

    if constexpr (std::is_base_of_v<RetireEntry, T>)
    {
        if (deleter == nullptr)
        {
            auto* base = static_cast<RetireEntry*>(ptr);
            if (base->m_reclaim == nullptr)
            {
                base->m_reclaim = [](RetireEntry* entry) noexcept
                {
                    delete static_cast<T*>(entry);
                };
            }
            Retire(base);
            return;
        }
    }

    auto* boxed = new detail::BoxedRetireEntry<T>(ptr, deleter);
    Retire(static_cast<RetireEntry*>(boxed));
}

// Non-blocking reclamation poll on the current cooperator. Quiesces the calling cooperator, scans
// active cooperator slots (parked/offline cooperators hold 0 and never delay reclamation), and
// invokes m_reclaim on all retired entries whose grace period has completed. Must be called
// outside any NoYieldScope / rcu::Guard.
//
size_t PollReclaim() noexcept;

// Passive non-quiescing reclamation poll on the current cooperator. Reclaims only retired entries
// whose grace period has already completed across all online cooperators WITHOUT advancing the
// calling cooperator's own RCU quiescent state, making it safe even when nested inside an outer
// rcu::Guard / NoYieldScope in release builds.
//
size_t ReclaimCompleted() noexcept;

// Number of retired entries awaiting reclamation on the current cooperator.
//
size_t PendingCount() noexcept;

// Cooperative grace-period barrier (analogous to synchronize_rcu). Advances the global epoch and
// yields / sleeps in short 50us intervals until every currently online cooperator has passed at
// least one quiescent state or parked offline. Works unconditionally even if ctx is killed. Must
// be called outside any NoYieldScope / rcu::Guard.
//
void Synchronize(Context* ctx) noexcept;

inline void Synchronize() noexcept
{
    Synchronize(Self());
}

// Observability queries for the current global RCU epoch (always even, >= 2) and the highest grace
// epoch already observed by all currently active cooperators.
//
uint64_t CurrentEpoch() noexcept;
uint64_t CompletedEpoch() noexcept;

} // end namespace rcu
} // end namespace coop
