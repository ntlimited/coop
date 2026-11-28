#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <utility>

#include "coop/cooperator.h"
#include "coop/cooperator.hpp"
#include "coop/coordinator.h"
#include "coop/self.h"
#include "coop/time/interval.h"
#include "detail/shards.h"
#include "erg.h"

namespace coop
{
namespace work
{

namespace detail
{
    // Busy stealers service IO and runnable contexts at this interval between indivisible Ergs.
    //
    inline constexpr auto kStealerRunQuantum = std::chrono::microseconds(200);
}

class Grid;

// What a cooperator's Cooperator::m_participation points to once it has joined a Grid: the grid,
// this cooperator's shard index, and the doorbell its own idle stealer parks on. Owned by the Grid
// (one per joined cooperator).
//
// The doorbell wakes the local consumer of a shard: its own stealer. That stealer
// parks on an io_uring timer when idle. Without a wake, a cooperator that sheds locally and then
// goes idle would not drain its own freshly-shed work until its stealer's next timer tick -- up to
// the backed-off recheck cap. The doorbell closes that hole: a local Shed releases it, and because
// the shedder and the stealer run on the same cooperator (same thread), the wake is a plain
// same-thread Coordinator release with no atomics and no cross-thread signal.
//
// Held-state convention: the stealer "owns" the doorbell whenever it is not parked on it. Idle, it
// blocks trying to re-acquire; a local Shed releases it to hand ownership back, waking the stealer.
// A Shed that lands while the stealer is busy (not parked) simply leaves the doorbell released, so
// the stealer's next idle pre-check picks it up without sleeping and re-takes ownership -- the
// doorbell is a single-bit "work may be local, do not sleep" latch, not a count.
//
struct Participation
{
    Grid*       grid  = nullptr;
    int         shard = -1;
    Coordinator doorbell;
};

// A Grid is the work-sharing domain: a set of cooperators that balance Ergs among themselves by
// stealing. Each joined cooperator owns one shard (a Deque) and runs a daemon stealer context that
// pulls oldest local work, steals from peers, and runs each Erg to completion. Under sustained load it
// yields between Ergs every 200us of elapsed time; idle, it parks on a short io_uring timer to
// re-check for stealable work. Opt-in: a cooperator that never joins a Grid is
// untouched, and Shed() on it falls back to Spawn.
//
class Grid
{
  public:
    Grid() = default;
    Grid(const Grid&) = delete;
    Grid& operator=(const Grid&) = delete;

    // Size for n cooperators. The remaining parameters tune the idle stealer's park/re-check
    // policy, which trades idle-core wakeup rate against worst-case rebalancing latency.
    //
    // An idle stealer parks on an io_uring timer, wakes, re-checks for stealable work, and parks
    // again. A short interval notices clustered work quickly (tight rebalancing tail) but a fully
    // idle core then wakes tens of thousands of times a second doing nothing -- a steady timer-CQE
    // drip that scales with the number of idle cores. To get both, the interval is adaptive: it
    // starts at recheckMin and, after idleGrowAfter consecutive empty re-checks, doubles each empty
    // re-check up to recheckMax. Any successful pull (local work or a steal) snaps it back to
    // recheckMin, so a stealer that is finding work stays aggressive and only a persistently
    // quiescent core coasts up to the cap. recheckMin therefore still bounds rebalancing latency
    // while load is present; recheckMax bounds it after the core has gone fully idle -- the worst
    // case a cross-thread steal-wake would address.
    //
    void Init(int n,
              time::Interval recheckMin    = std::chrono::microseconds(10),
              time::Interval recheckMax    = std::chrono::microseconds(200),
              int            idleGrowAfter = 8);

    // Opt the cooperator into this grid: assign it the next shard, set its participation field, and
    // spawn its stealer. Call once per cooperator, after Init, before sheddding to it.
    //
    void Join(Cooperator* co);

    // Owner of shard's cooperator only (the local stealer, or in-cooperator code that ran there).
    // Returns false if the shard is full (the caller decides how to absorb the overflow).
    //
    bool ShedErg(int shard, Erg* e) { return m_shards.Shed(shard, e); }

    // Stealer instrumentation, summed across all shards. Written only by the idle daemon stealers
    // (off the in-cooperator Shed hot path); meant to be read after quiescence. Parks counts idle
    // timer arms -- one per idle-core wakeup, the cost the backoff exists to cut. Pulls counts work
    // units a stealer attempted, including throwing bodies. MaxIdleRun is the longest observed run
    // of consecutive empty re-checks.
    // A production build would route these through the perf system rather than carry the atomics.
    //
    uint64_t Parks() const { return m_parks.load(std::memory_order_relaxed); }
    uint64_t Pulls() const { return m_pulls.load(std::memory_order_relaxed); }
    uint64_t MaxIdleRun() const { return m_maxIdleRun.load(std::memory_order_relaxed); }

  private:
    void StealerLoop(Context* ctx, int shard);

    detail::Shards<Erg*>             m_shards;
    std::unique_ptr<Participation[]> m_parts;
    std::atomic<int>                 m_joined{0};
    int                              m_n = 0;
    time::Interval                   m_recheckMin    = std::chrono::microseconds(10);
    time::Interval                   m_recheckMax    = std::chrono::microseconds(200);
    int                              m_idleGrowAfter = 8;

    std::atomic<uint64_t>            m_parks{0};
    std::atomic<uint64_t>            m_pulls{0};
    std::atomic<uint64_t>            m_maxIdleRun{0};
};

} // end namespace work

// Shed -- the balanced-work verb, sibling to Spawn. On a cooperator that has joined a work::Grid it
// sheds a run-to-completion Erg that any participating cooperator may steal; otherwise it falls back
// to Spawn (the "shed = spawn" default). The run-to-completion contract (no suspending) applies only
// on the Grid path, where the Erg runs on a shared stealer; the Spawn fallback gives fn its own
// context and may block. A full Grid shard runs the closure inline on the shedding context,
// under the same run-to-completion contract, so overflow never loses work or its captures.
//
// Constrained off any pointer convertible to work::Erg* so a caller passing its own (reusable) Erg
// subclass pointer binds the zero-allocation Shed(Erg*) overload below, not this allocating closure
// path -- without the constraint the exact-match pointer would outrank the base-pointer overload.
//
template<typename Fn>
    requires (!std::is_convertible_v<std::decay_t<Fn>, work::Erg*>)
inline void Shed(Fn&& fn)
{
    Cooperator* co = GetCooperator();
    if (work::Participation* p = co->m_participation)
    {
        work::Erg* e = work::MakeErg(std::forward<Fn>(fn));
        if (!p->grid->ShedErg(p->shard, e))
        {
            // The bounded shard cannot take ownership. Execute and free the Erg here rather than
            // lose a closure behind a void API; RunErg also enforces the no-suspension contract.
            //
            work::RunErg(e);
        }

        // Ring the doorbell so an idle local stealer drains this Erg on the next scheduler pass
        // instead of waiting out its backed-off recheck timer. schedule=false: do not switch to
        // the stealer mid-shed -- keep running so a burst of sheds stays on this context and the
        // stealer picks the work up once we yield. Same cooperator, so this is an atomic-free
        // same-thread release; the Context* argument is unused by Release.
        //
        p->doorbell.Release(Self(), /*schedule=*/false);
    }
    else
    {
        // shed = spawn: fn is nullary (a morsel; uses Self() for context access), so adapt it to
        // Spawn's (Context*) signature.
        //
        Spawn([f = std::forward<Fn>(fn)](Context*) mutable { f(); });
    }
}

// Shed an existing, caller-owned Erg -- the zero-allocation companion to Shed(fn). A stable pipeline
// stage subclasses Erg once and re-sheds the same object each stage (typically from its async op's
// completion continuation), so there is no per-stage malloc/free: the work item IS the long-lived
// Erg, not a freshly allocated closure. The Erg must have m_stealerOwned=false so the stealer runs
// it without freeing it.
//
// Only meaningful on a cooperator that has joined a Grid (a reusable Erg is a Grid concept); returns
// false if this cooperator does not participate, or if its shard is full. Like Shed(int,Erg*) on the
// Grid, this pushes to the caller's own shard, so it must run on the owning cooperator's thread --
// which the in-cooperator re-shed (stealer Run or completion continuation) always does. A true
// return publishes immediately to peers, even before this call returns; follow Erg's handoff and
// storage-lifetime contract when re-shedding during Run().
//
inline bool Shed(work::Erg* e)
{
    Cooperator* co = GetCooperator();
    if (work::Participation* p = co->m_participation)
    {
        return p->grid->ShedErg(p->shard, e);
    }
    return false;
}

} // end namespace coop
