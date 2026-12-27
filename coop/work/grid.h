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
class AssistGroup;
enum class AssistReturnReason : uint8_t;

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
    ~Grid();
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

    int Size() const noexcept { return m_n; }
    int JoinedCount() const noexcept { return m_joined.load(std::memory_order_acquire); }

    struct ExternalInjectSlot : SubmissionEntry
    {
        Grid*          m_grid = nullptr;
        Participation* m_part = nullptr;
        Erg*           m_erg  = nullptr;
    };

    // Owner of shard's cooperator only (the local stealer, or in-cooperator code that ran there).
    // Returns false if the shard is full (the caller decides how to absorb the overflow).
    //
    bool ShedErg(int shard, Erg* e) { return m_shards.Shed(shard, e); }

    // Inject a caller-owned Erg from a non-participating cooperator onto a live joined shard using
    // a caller-hosted inline SubmissionEntry (zero heap allocation). Returns false without touching
    // *slot if no joined participant cooperator is live to accept admission.
    //
    bool InjectExternalErg(Erg* e, ExternalInjectSlot* slot) noexcept;

    // Wake up to one parked peer stealer when localShard has surplus queued work (>= 2 items) that
    // an idle peer can steal immediately instead of waiting out its adaptive recheck timer.
    //
    void NotifyShed(int localShard)
    {
        if (m_n <= 1)
        {
            return;
        }
        const int64_t approx = m_shards.SizeApprox(localShard);
        if (approx < 2)
        {
            return;
        }
        if (approx == 2)
        {
            // Dekker fence on the transition into surplus work: pairs with StealerLoop's seq_cst
            // m_parkedMask bit publication + AnyMayHaveWork() re-check so a peer parking
            // concurrently either sees the new items or exposes its parked bit here.
            //
            std::atomic_thread_fence(std::memory_order_seq_cst);
        }
        const uint64_t selfBit = localShard < 64 ? (uint64_t{1} << localShard) : 0;
        if ((m_parkedMask.load(std::memory_order_acquire) & ~selfBit) != 0) [[unlikely]]
        {
            WakeIdlePeers(localShard, 1);
        }
    }

    // Wake up to maxWakes parked peer stealers, preferring same-LLC, then same-NUMA, then
    // remote-NUMA peers. Issues a seq_cst fence before reading m_parkedMask so callers such as
    // ParallelFor that stay busy on the owner context wake idle peers even for a single worker Erg.
    //
    void WakeIdlePeers(int localShard, size_t maxWakes = 1);

    // Wake up to maxWakes parked stealers whose shard bit is set in `eligibleMask` (excluding
    // `localShard` when >= 0; safe to call from cooperators external to the Grid with
    // `localShard == -1`), ordered by LLC -> NUMA -> remote locality relative to the calling
    // cooperator. When `requireSchedulerIdle` is true, skips parked stealers whose host cooperator
    // is actively executing non-daemon CPU fibers. Returns the number of parked peers woken.
    //
    size_t WakeEligiblePeers(
        int localShard,
        uint64_t eligibleMask,
        size_t maxWakes = 1,
        bool requireSchedulerIdle = false) noexcept;

    // Select a target participant shard for work::ShedContext in locality-tier order (giving the
    // caller's own shard its 1/m_n share without cross-thread traffic) and enqueue a remote
    // ContextErg onto that shard's lock-free contextInbox with coalesced submission notification.
    //
    int  SelectContextShard(int localShard);
    void EnqueueContextErg(int targetShard, ContextErg* e);

    // Parks counts idle timer arms. Pulls counts attempts to run an Erg, including throwing
    // bodies. MaxIdleRun is the longest run of consecutive empty re-checks on any stealer.
    // Live reads sample the stealers independently. Read after quiescence for final totals.
    //
    uint64_t Parks() const;
    uint64_t Pulls() const;
    uint64_t MaxIdleRun() const;

    // Advisory lock-free supply and scoreboard-contention queries for adaptive callers:
    //
    // - ParkedPeerMask / ParkedPeerCount: shards (0..63) whose stealer is currently parked in
    //   StealerLoop. Includes both completely idle shards and shards whose user fibers are
    //   currently blocked waiting on IO completions (opportunistic short-turn bubble supply).
    // - IsShardUnoccupied / UnoccupiedPeerMask / UnoccupiedPeerCount: shards (0..63) with an
    //   active stealer, zero live non-daemon user fibers, zero queued submissions, and empty
    //   deque/contextInbox (unoccupied capacity suitable for long-lived fiber placement).
    // - ActiveAssistGroupCount: number of AssistGroups currently registered on m_assistBoard.
    //
    uint64_t ParkedPeerMask(
        uint64_t eligibleMask = ~uint64_t{0}, int excludeShard = -1) const noexcept;
    uint32_t ParkedPeerCount(
        uint64_t eligibleMask = ~uint64_t{0}, int excludeShard = -1) const noexcept
    {
        return static_cast<uint32_t>(
            __builtin_popcountll(ParkedPeerMask(eligibleMask, excludeShard)));
    }

    // Subset of ParkedPeerMask whose cooperator scheduler is also genuinely idle in WaitTiered /
    // WaitAndPoll (zero runnable CPU fibers). Includes both unoccupied shards and shards whose
    // user fibers are blocked waiting on IO completions (opportunistic bubble supply), while
    // excluding shards where a user fiber is actively burning CPU after the stealer parked.
    //
    uint64_t IdlePeerMask(
        uint64_t eligibleMask = ~uint64_t{0}, int excludeShard = -1) const noexcept;
    uint32_t IdlePeerCount(
        uint64_t eligibleMask = ~uint64_t{0}, int excludeShard = -1) const noexcept
    {
        return static_cast<uint32_t>(
            __builtin_popcountll(IdlePeerMask(eligibleMask, excludeShard)));
    }

    bool     IsShardUnoccupied(int shard) const noexcept;
    uint64_t UnoccupiedPeerMask(
        uint64_t eligibleMask = ~uint64_t{0}, int excludeShard = -1) const noexcept;
    uint32_t UnoccupiedPeerCount(
        uint64_t eligibleMask = ~uint64_t{0}, int excludeShard = -1) const noexcept
    {
        return static_cast<uint32_t>(
            __builtin_popcountll(UnoccupiedPeerMask(eligibleMask, excludeShard)));
    }

    uint32_t ActiveAssistGroupCount() const noexcept
    {
        return static_cast<uint32_t>(
            __builtin_popcountll(m_activeAssistMask.load(std::memory_order_relaxed)));
    }

    // Count of registered AssistGroups currently offering or running at least one helper slot
    // (excludes multi-round sessions sitting idle between rounds).
    //
    uint32_t OfferedAssistGroupCount() const noexcept;

  private:
    friend class AssistGroup;

    static constexpr uint32_t kMaxAssistGroups = 64;

    struct alignas(64) AssistBoardSlot
    {
        static constexpr uint64_t kRefMask       = 0xFFFFFFFFULL;
        static constexpr uint64_t kActiveBit     = uint64_t{1} << 32;
        static constexpr uint64_t kClosingBit    = uint64_t{1} << 33;
        static constexpr uint64_t kAllocatingBit = uint64_t{1} << 34;

        std::atomic<uint64_t>     state{0};
        std::atomic<AssistGroup*> group{nullptr};
        std::atomic<uint64_t>     eligibleMask{0};
    };

    // Each participant publishes to its own line. Keep statistics off the doorbell lines,
    // which the shedding context and the stealer use on their cooperator.
    //
    struct alignas(64) StealerStats
    {
        std::atomic<uint64_t> parks{0};
        std::atomic<uint64_t> pulls{0};
        std::atomic<uint64_t> maxIdleRun{0};
    };

    int  RegisterAssistGroup(AssistGroup* grp, uint64_t eligibleMask) noexcept;
    void UpdateAssistParticipants(int boardSlot, uint64_t eligibleMask) noexcept;
    bool BeginUnregisterAssistGroup(int boardSlot, AssistGroup* grp) noexcept;
    bool HasEligibleAssistWork(int shard) noexcept;
    bool TryRunAssist(
        Context* ctx,
        int shard,
        uint32_t& cursor,
        uint64_t quantumDeadlineTicks,
        AssistReturnReason* outReason,
        bool* outRenewed = nullptr,
        uint64_t* outEligibleMask = nullptr,
        bool* outWakeSchedulerIdle = nullptr) noexcept;

    void StealerLoop(Context* ctx, int shard);
    void DrainShardErgs(int shard) noexcept;
    void DrainAllShards() noexcept;
    void PopulatePeerTierMasks(int shard);
    void WakePeerShard(int peerShard);

    detail::Shards<Erg*>             m_shards;
    std::unique_ptr<Participation[]> m_parts;
    std::atomic<int>                 m_joined{0};
    std::atomic<int>                 m_ready{0};
    std::atomic<uint32_t>            m_externalCursor{0};
    int                              m_n = 0;
    time::Interval                   m_recheckMin    = std::chrono::microseconds(10);
    time::Interval                   m_recheckMax    = std::chrono::microseconds(200);
    int                              m_idleGrowAfter = 8;

    std::unique_ptr<StealerStats[]>  m_stats;

    // Bitmask of stealers currently parked in CoordinateWithKill (shards 0..63). Isolated on its
    // own cache line so idle-park/wake transitions never dirty read-mostly Grid fields.
    //
    alignas(64) std::atomic<uint64_t> m_parkedMask{0};

    // Active AssistGroup scoreboard. When no AssistGroup is registered (m_activeAssistMask == 0),
    // StealerLoop pays a single shared L1 load and predicted-not-taken branch.
    //
    alignas(64) std::atomic<uint64_t> m_activeAssistMask{0};
    std::atomic<uint32_t>             m_assistAllocCursor{0};
    AssistBoardSlot                   m_assistBoard[kMaxAssistGroups]{};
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
        work::Erg* e = work::MakeErg(p->ergPool, std::forward<Fn>(fn));
        if (!p->grid->ShedErg(p->shard, e))
        {
            // The bounded shard cannot take ownership. Execute and free the Erg here rather than
            // lose a closure behind a void API; RunErg also enforces the no-suspension contract.
            //
            work::RunErg(e);
        }

        // Ring the doorbell so an idle local stealer drains this Erg on the next scheduler pass
        // instead of waiting out its backed-off recheck timer, and wake a parked peer if surplus
        // work is queued. schedule=false: do not switch to the stealer mid-shed -- keep running so
        // a burst of sheds stays on this context and the stealer picks the work up once we yield.
        // Same cooperator, so the local release is atomic-free; nullptr is safe from continuations.
        //
        p->doorbell.Release(nullptr, /*schedule=*/false);
        p->grid->NotifyShed(p->shard);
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
        if (!p->grid->ShedErg(p->shard, e))
        {
            return false;
        }
        p->grid->NotifyShed(p->shard);
        return true;
    }
    return false;
}

namespace work
{

// Shed a full stackful Context across the Grid: cycles across joined participants in locality-tier
// order (spawning the caller's 1/N share directly on the local cooperator with zero Erg allocation
// and routing remote placements through each peer's lock-free MPSC contextInbox with coalesced
// submission-drain wakeup) so bursts of short or immediately-blocking IO workers distribute across
// cooperators instead of being vacuumed onto the local stealer before peers wake. Unlike a plain
// Erg (which runs to completion inside ThunkScope), fn receives its own Context* and may block on
// io_uring, sleep, acquire Coordinators or Semaphores, pin epochs, and yield. Falls back to local
// deferred Spawn when the caller's cooperator has not joined a Grid.
//
template<typename Fn>
inline void ShedContext(SpawnConfiguration const& config, Fn&& fn)
{
    SpawnConfiguration deferred = config;
    deferred.defer = true;
    deferred.detached = true;

    Cooperator* co = GetCooperator();
    if (work::Participation* p = co ? co->m_participation : nullptr)
    {
        const int targetShard = p->grid->SelectContextShard(p->shard);
        if (targetShard != p->shard)
        {
            work::ContextErg* e = work::MakeContextErg(
                p->ergPool, deferred, std::forward<Fn>(fn));
            p->grid->EnqueueContextErg(targetShard, e);
            return;
        }
        co->Spawn(deferred, std::forward<Fn>(fn));
        return;
    }
    Spawn(deferred, std::forward<Fn>(fn));
}

template<typename Fn>
inline void ShedContext(Fn&& fn)
{
    ShedContext(s_defaultConfiguration, std::forward<Fn>(fn));
}

} // end namespace work

} // end namespace coop

#include "parallel.h"
#include "ask.h"
#include "assist.h"
