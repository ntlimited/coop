#include "grid.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdint>

#include "coop/context.h"
#include "coop/coordinate_with.h"
#include "coop/coordinator.h"
#include "coop/detail/exception.h"
#include "coop/time/sleep.h"

namespace coop
{
namespace work
{

void Grid::Init(int n, time::Interval recheckMin, time::Interval recheckMax, int idleGrowAfter)
{
    m_recheckMin = recheckMin;
    m_recheckMax = recheckMax;
    m_idleGrowAfter = idleGrowAfter;
    m_shards.Init(n);
    m_parts.reset(new Participation[n]);
    m_stats.reset(new StealerStats[n]);
    m_n = n;
}

uint64_t Grid::Parks() const
{
    uint64_t total = 0;
    for (int i = 0; i < m_n; ++i)
        total += m_stats[i].parks.load(std::memory_order_relaxed);
    return total;
}

uint64_t Grid::Pulls() const
{
    uint64_t total = 0;
    for (int i = 0; i < m_n; ++i)
        total += m_stats[i].pulls.load(std::memory_order_relaxed);
    return total;
}

uint64_t Grid::MaxIdleRun() const
{
    uint64_t longest = 0;
    for (int i = 0; i < m_n; ++i)
        longest = std::max(longest, m_stats[i].maxIdleRun.load(std::memory_order_relaxed));
    return longest;
}

void Grid::Join(Cooperator* co)
{
    const int shard = m_joined.fetch_add(1, std::memory_order_relaxed);
    assert(shard < m_n && "Grid::Join called more times than Init sized for");
    m_parts[shard].grid  = this;
    m_parts[shard].shard = shard;
    Participation* p = &m_parts[shard];

    // Run setup on the cooperator's own thread: publish its participation field, then spawn the
    // stealer as a detached daemon (so the transient setup context exiting does not kill it).
    //
    co->Submit([this, p, shard](Context* ctx)
    {
        ctx->GetCooperator()->m_participation = p;
        static constexpr SpawnConfiguration daemonConfig = {
            .priority = 0, .stackSize = COOP_DEFAULT_STACK_SIZE, .daemon = true };
        Spawn(daemonConfig, [this, shard](Context* s)
        {
            s->Detach();
            StealerLoop(s, shard);
        });
    });
}

void Grid::StealerLoop(Context* ctx, int shard)
{
    // Adaptive park interval: start aggressive, coast up to the cap only while persistently idle.
    // Both the interval and the idle-run counter are per-stealer locals -- no atomics, no shared
    // state, so the policy is entirely contained to this daemon (opt-in stays free).
    //
    time::Interval interval = m_recheckMin;
    int idleRun = 0;
    bool shortTurn = false;

    // Busy stealers must give the cooperator time to reap CQEs and service other contexts. Use a
    // 200us service interval, measured live between indivisible Ergs, rather than an item count
    // whose latency would depend on morsel cost. This clock and the yield belong only to stealers.
    //
    using Clock = std::chrono::steady_clock;
    auto runStart = Clock::now();
    auto lastPull = runStart;

    Coordinator& doorbell = m_parts[shard].doorbell;
    StealerStats& stats = m_stats[shard];
    uint64_t parks = 0;
    uint64_t pulls = 0;
    int maxIdleRun = 0;

    while (!ctx->IsKilled())
    {
        // CQE service can re-shed a pipeline while older work is still queued. Pull oldest first
        // so fresh stages cannot continually jump ahead and lengthen the older pipelines' tails.
        //
        if (Erg* e = m_shards.Pull(shard, true /* oldestFirst */))
        {
            try
            {
                RunErg(e);                                   // run-to-completion on this stealer
            }
            catch (...)
            {
                ::coop::detail::ReportUnhandledException("grid work item");
            }
            stats.pulls.store(++pulls, std::memory_order_relaxed);
            interval = m_recheckMin;                         // work found: snap back to aggressive
            idleRun = 0;
            shortTurn = false;
            lastPull = Clock::now();
            if (lastPull - runStart >= detail::kStealerRunQuantum)
            {
                // The scheduler batches SQE submission across resumes. Flush and reap here so
                // this quantum also bounds IO service when the stealer is the only runnable context.
                //
                ctx->GetCooperator()->GetUring()->Poll();
                ctx->Yield(true); // outside RunErg's ThunkScope; force a scheduling opportunity
                runStart = Clock::now();
            }
            continue;
        }

        // No work to pull. Before sleeping, drain the doorbell: if a local Shed rang it while this
        // stealer was busy, TryAcquire takes ownership and we loop straight back to Pull instead of
        // arming a timer. This is the self-heal for sheds that land while the stealer is not parked
        // -- one extra non-sleeping re-check, never a spin (the doorbell is single-bit).
        //
        if (doorbell.TryAcquire(ctx))
        {
            continue;
        }

        // With another runnable context, a timer or its cancellation can sit unsubmitted
        // for a whole scheduler batch. Give the other contexts a turn and then retry the
        // pull in normal queue order. Allow fast turns for one minimum recheck interval
        // after work, then park after an empty fast turn. Slow turns already pace retries.
        // A newly woken waiter or a fresh Spawn parent alone is poor evidence
        // of ongoing compute. Retry when there is a queue behind it or the
        // sole runnable context has voluntarily yielded before.
        //
        auto& ready = ctx->GetCooperator()->m_yielded;
        if (parks != 0 && !shortTurn && !ready.IsEmpty() &&
            (ready.Next(ready.Peek()) || ready.Peek()->m_statistics.yields != 0))
        {
            const auto start = Clock::now();
            ctx->Yield(true);
            runStart = Clock::now();
            shortTurn = runStart - start < m_recheckMin &&
                        runStart - lastPull >= m_recheckMin;
            continue;
        }
        shortTurn = false;

        // Idle: park until either the recheck timer fires or a local Shed rings the doorbell,
        // whichever comes first (kill-aware). The timer bounds cross-cooperator rebalancing latency
        // and is what lets this core steal from busy peers; the doorbell bounds local-shed pickup to
        // a single scheduler pass regardless of how far the timer has backed off. Each consecutive
        // empty re-check past idleGrowAfter doubles the interval up to recheckMax, so a fully
        // quiescent core stops waking tens of thousands of times a second once it is clear there is
        // nothing to steal -- and the doorbell means that backoff no longer delays its own work.
        //
        if (++idleRun > m_idleGrowAfter && interval < m_recheckMax)
        {
            interval = std::min(interval * 2, m_recheckMax);
        }
        stats.parks.store(++parks, std::memory_order_relaxed);
        if (idleRun > maxIdleRun)
        {
            maxIdleRun = idleRun;
            stats.maxIdleRun.store(static_cast<uint64_t>(maxIdleRun), std::memory_order_relaxed);
        }

        // Park on the shared per-cooperator timer queue instead of arming a private
        // IORING_OP_TIMEOUT each park: the recheck deadline rides the one kernel timer the
        // cooperator already maintains (docs/timer_wheel_001.md). The park is exact (no slack) — a
        // recheck deadline that drifted would loosen rebalancing latency.
        //
        time::Sleeper sleeper(ctx, interval);
        sleeper.Arm();

        // Block on the doorbell and the park timer together. On a doorbell win the timer node is
        // still queued; the Sleeper destructor removes it. A doorbell win re-takes ownership of the
        // doorbell, so the next idle pass parks correctly rather than spinning.
        //
        CoordinateWithKill(ctx, &doorbell, sleeper.GetCoordinator());
        runStart = Clock::now(); // idle time does not consume the next active quantum
    }
}

} // end namespace work
} // end namespace coop
