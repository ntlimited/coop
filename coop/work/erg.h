#pragma once

#include <atomic>
#include <cassert>
#include <new>
#include <type_traits>
#include <utility>

#include "coop/cooperator.h"
#include "coop/coordinator.h"
#include "coop/thunk.h"
#include "detail/erg_pool.h"

namespace coop
{
namespace work
{

class Grid;

// What a cooperator's Cooperator::m_participation points to once it has joined a Grid: the grid,
// this cooperator's shard index and NUMA node, the doorbell its own idle stealer parks on, and the
// per-shard ErgPool backing MakeErg. Owned by the Grid (one cache-line-isolated slot per joined
// cooperator).
//
// The doorbell wakes the local consumer of a shard: its own stealer. That stealer parks on an
// io_uring timer when idle. Without a wake, a cooperator that sheds locally and then goes idle
// would not drain its own freshly-shed work until its stealer's next timer tick -- up to the
// backed-off recheck cap. The doorbell closes that hole: a local Shed releases it, and because the
// shedder and the stealer run on the same cooperator (same thread), the wake is a plain
// same-thread Coordinator release with no atomics and no cross-thread signal.
//
// Held-state convention: the stealer "owns" the doorbell whenever it is not parked on it. Idle, it
// blocks trying to re-acquire; a local Shed releases it to hand ownership back, waking the stealer.
// A Shed that lands while the stealer is busy (not parked) simply leaves the doorbell released, so
// the stealer's next idle pre-check picks it up without sleeping and re-takes ownership -- the
// doorbell is a single-bit "work may be local, do not sleep" latch, not a count.
//
struct alignas(64) Participation
{
    Grid*            grid  = nullptr;
    int              shard = -1;
    std::atomic<int> numaNode{-1};
    Coordinator      doorbell;
    detail::ErgPool  ergPool;
};

namespace detail
{

inline ErgPool* CurrentErgPool() noexcept
{
    Cooperator* co = Cooperator::thread_cooperator;
    if (!co || !co->m_participation)
    {
        return nullptr;
    }
    return &co->m_participation->ergPool;
}

} // end namespace detail

// An Erg is the cross-core Thunk species (the CGS unit of work): a stackless, run-to-completion
// morsel shed into a Grid and run by a stealer on whatever cooperator pulls it. Unlike a
// Continuation (single-cooperator, never migrates), an Erg is owned cross-thread -- run and freed on
// a possibly different core than it was shed -- so it must run to completion without blocking the
// stealer (hand off async follow-on via Continuations). When created on a Grid participant, MakeErg
// allocates from the shedding shard's ErgPool and RunErg returns stolen blocks through the pool's
// lock-free cross-thread return list; non-participating threads, oversized closures, and
// over-aligned closures fall back to direct new/delete.
//
// Lifetime is a per-Erg property. A transient, allocated Erg (MakeErg) is stealer-owned: the stealer
// frees it after Run(). A reusable Erg -- a stable, long-lived work item that re-sheds itself each
// stage of an IO pipeline -- is caller-owned: the stealer runs it and does NOT free it, because the
// same object will be shed again. Caller-owned removes the per-shed allocation entirely for the
// re-shedding pattern (the substrate's headline workload), where the allocation is pure waste.
//
// A successful shed publishes the Erg immediately: a peer can steal it and enter the next Run()
// before the publishing Run() returns. Finish all shared-state updates before re-shedding; after
// that handoff, the old invocation may use only invocation-local state or explicitly synchronized
// external state, not the Erg's fields. A failed shed leaves ownership with the caller. Never
// publish the same Erg twice without an intervening pull.
//
// The caller must keep reusable storage alive, and m_stealerOwned unchanged, until every Run()
// invocation has retired. An IO pipeline can avoid overlapping invocations by re-shedding only
// from the submitting cooperator's completion continuation, which runs after its prior Run returns.
//
struct Erg : Thunk
{
    // false => caller-owned (reusable): RunErg runs but does not free. Default true => stealer frees
    // after Run() (the MakeErg path).
    //
    bool m_stealerOwned = true;

    // Non-zero when MakeErg allocated this Erg from a shard's ErgPool; zero for direct heap
    // allocations and caller-owned reusable Ergs.
    //
    detail::ErgPoolTag m_poolTag{};
};

template<typename Fn>
struct ErgImpl final : Erg
{
    explicit ErgImpl(Fn fn) : m_fn(std::move(fn)) {}
    void Run() final { m_fn(); }
    Fn m_fn;
};

template<typename Fn>
inline Erg* MakeErg(Fn&& fn)
{
    using Impl = ErgImpl<std::decay_t<Fn>>;
    if constexpr (sizeof(Impl) <= detail::ErgPool::kMaxSize &&
                  alignof(Impl) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__)
    {
        if (detail::ErgPool* pool = detail::CurrentErgPool())
        {
            constexpr size_t kClass = detail::ErgPool::ClassFor(sizeof(Impl));
            void* raw = pool->Allocate(kClass);
            Impl* e;
            try
            {
                e = ::new (raw) Impl(std::forward<Fn>(fn));
            }
            catch (...)
            {
                pool->FreeLocal(raw, kClass);
                throw;
            }
            assert(static_cast<void*>(static_cast<Erg*>(e)) == raw);
            e->m_poolTag = detail::ErgPoolTag::Make(pool, kClass);
            return e;
        }
    }
    return new Impl(std::forward<Fn>(fn));
}

namespace detail
{

inline void DestroyErg(Erg* e, ErgPoolTag tag) noexcept
{
    if (!tag.IsPooled())
    {
        delete e;
        return;
    }
    e->~Erg();
    ErgPool* pool = tag.Pool();
    const size_t classIdx = tag.ClassIndex();
    if (CurrentErgPool() == pool)
    {
        pool->FreeLocal(e, classIdx);
    }
    else
    {
        pool->FreeRemote(e, classIdx);
    }
}

} // end namespace detail

inline void RunErg(Erg* e)
{
    coop::detail::ThunkScope inThunk;    // debug: forbid suspending inside the Erg's Run
    // Snapshot disposition before invoking user code: a reusable Erg can publish itself to a
    // peer during Run(). The retiring invocation must not access caller-owned e afterward.
    //
    const bool owned = e->m_stealerOwned;
    const detail::ErgPoolTag tag = e->m_poolTag;
    // Preserve synchronous exception delivery while retiring owned storage. Grid stealers catch
    // this boundary to keep consuming work; an inline caller may catch the exception itself.
    try
    {
        e->Run();
    }
    catch (...)
    {
        if (owned) detail::DestroyErg(e, tag);
        throw;
    }
    if (owned)
    {
        detail::DestroyErg(e, tag);
    }
}

} // end namespace work
} // end namespace coop
