#include "grid.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <memory>

#include "coop/context.h"
#include "coop/coordinate_with.h"
#include "coop/coordinator.h"
#include "coop/detail/exception.h"
#include "coop/perf/flight_recorder.h"
#include "coop/prng.h"
#include "coop/time/sleep.h"
#include "coop/topology.h"
#include "detail/hw_ticks.h"

namespace coop
{
namespace work
{

namespace
{

ContextErg* ReverseContextList(ContextErg* lifo) noexcept
{
    ContextErg* fifo = nullptr;
    while (lifo)
    {
        ContextErg* next = lifo->m_inboxNext;
        lifo->m_inboxNext = fifo;
        fifo = lifo;
        lifo = next;
    }
    return fifo;
}

} // end anonymous namespace

void Participation::DrainContextInbox() noexcept
{
    ContextErg* list = ReverseContextList(
        contextInbox.exchange(nullptr, std::memory_order_acq_rel));
    while (list)
    {
        ContextErg* e = list;
        list = list->m_inboxNext;
        e->m_inboxNext = nullptr;
        try
        {
            RunErg(e);
        }
        catch (...)
        {
            ::coop::detail::ReportUnhandledException("grid shed context");
        }
    }
}

void Participation::CancelContextInbox() noexcept
{
    ContextErg* list = ReverseContextList(
        contextInbox.exchange(nullptr, std::memory_order_acq_rel));
    while (list)
    {
        ContextErg* e = list;
        list = list->m_inboxNext;
        e->m_inboxNext = nullptr;
        detail::DestroyErg(e, e->m_poolClass);
    }
}

void Participation::FinishContextWakeCycle(bool spawnAllowed) noexcept
{
    while (true)
    {
        if (spawnAllowed && !Cooperator::thread_cooperator->IsShuttingDown())
        {
            DrainContextInbox();
        }
        else
        {
            CancelContextInbox();
        }

        uint32_t expected = 1;
        if (contextWakeState.compare_exchange_strong(
                expected, 0, std::memory_order_acq_rel, std::memory_order_acquire))
        {
            break;
        }
        contextWakeState.exchange(1, std::memory_order_acq_rel);
    }
}

void Grid::DrainShardErgs(int shard) noexcept
{
    static constexpr size_t kDrainBatch = 16;
    Erg* batch[kDrainBatch];
    uint64_t callerPulls = 0;

    while (const size_t n = m_shards.DrainBatch(shard, batch, kDrainBatch))
    {
        for (size_t i = 0; i < n; ++i)
        {
            Erg* e = batch[i];
            if (!e->m_stealerOwned)
            {
                try
                {
                    RunErg(e);
                }
                catch (...)
                {
                    ::coop::detail::ReportUnhandledException("grid work item");
                }
                ++callerPulls;
            }
            else
            {
                detail::DestroyErg(e, e->m_poolClass);
            }
        }
    }

    if (callerPulls != 0 && m_stats)
    {
        m_stats[shard].pulls.fetch_add(callerPulls, std::memory_order_relaxed);
    }
}

void Grid::DrainAllShards() noexcept
{
    if (!m_parts)
    {
        return;
    }
    for (int i = 0; i < m_n; ++i)
    {
        m_parts[i].CancelContextInbox();
        DrainShardErgs(i);
    }
}

Grid::~Grid()
{
    DrainAllShards();
}

void Grid::Init(int n, time::Interval recheckMin, time::Interval recheckMax, int idleGrowAfter)
{
    DrainAllShards();
    m_recheckMin = recheckMin;
    m_recheckMax = recheckMax;
    m_idleGrowAfter = idleGrowAfter;
    m_joined.store(0, std::memory_order_relaxed);
    m_ready.store(0, std::memory_order_relaxed);
    m_externalCursor.store(0, std::memory_order_relaxed);
    m_parkedMask.store(0, std::memory_order_relaxed);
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

    p->remoteWakeEntry.part = p;
    p->remoteWakeEntry.m_inline = true;
    p->remoteWakeEntry.m_invoke = [](SubmissionEntry* entry, Context* ctx)
    {
        Participation* part = static_cast<Participation::RemoteWake*>(entry)->part;
        if (Cooperator::thread_cooperator == part->owner.load(std::memory_order_relaxed))
        {
            part->doorbell.Release(ctx, /*schedule=*/false);
        }
    };
    p->remoteWakeEntry.m_destroy = [](SubmissionEntry* entry)
    {
        Participation* part = static_cast<Participation::RemoteWake*>(entry)->part;
        part->wakeInFlight.store(false, std::memory_order_release);
    };

    p->contextWakeEntry.part = p;
    p->contextWakeEntry.m_inline = true;
    p->contextWakeEntry.m_invoke = [](SubmissionEntry*, Context*) {};
    p->contextWakeEntry.m_destroy = [](SubmissionEntry* entry)
    {
        Participation* part = static_cast<Participation::RemoteWake*>(entry)->part;
        Cooperator* owner = Cooperator::thread_cooperator;
        const bool ok = owner && owner == part->targetCoop.load(std::memory_order_acquire) &&
                        !owner->IsShuttingDown();
        part->FinishContextWakeCycle(ok);
    };

    // Run setup inline on the cooperator's own scheduler thread via an embedded notification
    // entry: zero heap allocation, zero transient setup context stranded in m_yielded, and the
    // stealer enters its initial park before subsequent submissions run.
    //
    p->joinEntry.part = p;
    p->joinEntry.m_inline = true;
    p->joinEntry.m_invoke = [](SubmissionEntry* entry, Context*)
    {
        Participation* part = static_cast<Participation::RemoteWake*>(entry)->part;
        Cooperator* owner = Cooperator::thread_cooperator;
        if (!owner || owner->IsShuttingDown())
        {
            return;
        }
        Grid* self = part->grid;
        const int sIdx = part->shard;
        part->owner.store(owner, std::memory_order_release);
        part->numaNode.store(owner->NumaNode(), std::memory_order_relaxed);
        part->llcId.store(GetTopology().LlcForCpu(owner->CpuId()), std::memory_order_relaxed);
        owner->m_participation = part;
        part->stealerActive.store(true, std::memory_order_release);
        self->m_ready.fetch_add(1, std::memory_order_release);
        static constexpr SpawnConfiguration daemonConfig = {
            .priority = 0,
            .stackSize = COOP_DEFAULT_STACK_SIZE,
            .daemon = true,
            .defer = false,
            .detached = true,
        };
        if (!owner->Spawn(daemonConfig, [self, sIdx](Context* s)
        {
            self->StealerLoop(s, sIdx);
        }))
        {
            part->stealerActive.store(false, std::memory_order_release);
        }
    };
    p->joinEntry.m_destroy = [](SubmissionEntry*) {};

    if (co->PostNotification(&p->joinEntry))
    {
        p->targetCoop.store(co, std::memory_order_release);
    }
}

void Grid::PopulatePeerTierMasks(int shard)
{
    Participation& selfPart = m_parts[shard];
    if (selfPart.peerTierCount.load(std::memory_order_acquire) != 0 || m_n <= 1)
    {
        return;
    }
    if (m_ready.load(std::memory_order_acquire) != m_n)
    {
        return;
    }

    int stackLlcs[64];
    int stackNodes[64];
    int stackPeers[64];
    std::unique_ptr<int[]> heapBuf;
    int* llcs  = stackLlcs;
    int* nodes = stackNodes;
    int* peers = stackPeers;
    if (m_n > 64) [[unlikely]]
    {
        heapBuf.reset(new int[static_cast<size_t>(m_n) * 3]);
        llcs  = heapBuf.get();
        nodes = llcs + m_n;
        peers = nodes + m_n;
    }

    for (int i = 0; i < m_n; ++i)
    {
        llcs[i]  = m_parts[i].llcId.load(std::memory_order_relaxed);
        nodes[i] = m_parts[i].numaNode.load(std::memory_order_relaxed);
    }

    uint64_t masks[3] = {};
    const detail::StealTiers tiers = detail::BuildStealTiers(
        shard, llcs, nodes, m_n, peers, masks);
    for (int t = 0; t < tiers.numTiers; ++t)
    {
        selfPart.peerTierMasks[t].store(masks[t], std::memory_order_relaxed);
    }
    selfPart.peerTierCount.store(tiers.numTiers, std::memory_order_release);
}

void Grid::WakePeerShard(int peerShard)
{
    Participation* peerPart = &m_parts[peerShard];
    Cooperator* peerOwner = peerPart->owner.load(std::memory_order_acquire);
    if (!peerOwner)
    {
        return;
    }
    if (peerPart->wakeInFlight.exchange(true, std::memory_order_acq_rel))
    {
        return;
    }
    if (!peerOwner->PostNotification(&peerPart->remoteWakeEntry))
    {
        peerPart->wakeInFlight.store(false, std::memory_order_release);
        return;
    }
}

int Grid::SelectContextShard(int localShard)
{
    if (m_n <= 1)
    {
        return localShard;
    }

    Participation& selfPart = m_parts[localShard];
    int tierCount = selfPart.peerTierCount.load(std::memory_order_acquire);
    if (tierCount == 0) [[unlikely]]
    {
        PopulatePeerTierMasks(localShard);
        tierCount = selfPart.peerTierCount.load(std::memory_order_acquire);
    }

    const uint32_t slot = selfPart.contextCursor++ % static_cast<uint32_t>(m_n);
    if (slot == static_cast<uint32_t>(m_n - 1))
    {
        return localShard;
    }

    if (tierCount > 0 && m_n <= 64)
    {
        uint32_t rem = slot;
        for (int t = 0; t < tierCount; ++t)
        {
            uint64_t mask = selfPart.peerTierMasks[t].load(std::memory_order_relaxed);
            const uint32_t cnt = static_cast<uint32_t>(__builtin_popcountll(mask));
            if (rem < cnt)
            {
                while (rem-- > 0)
                {
                    mask &= (mask - 1);
                }
                const int candidate = __builtin_ctzll(mask);
                Cooperator* c = m_parts[candidate].targetCoop.load(std::memory_order_acquire);
                if (c && !c->IsShuttingDown())
                {
                    return candidate;
                }
                break;
            }
            rem -= cnt;
        }
    }

    const uint32_t peerSpan = static_cast<uint32_t>(m_n - 1);
    for (uint32_t step = 0; step < peerSpan; ++step)
    {
        const int candidate =
            (localShard + 1 + static_cast<int>((slot + step) % peerSpan)) % m_n;
        Cooperator* c = m_parts[candidate].targetCoop.load(std::memory_order_acquire);
        if (c && !c->IsShuttingDown())
        {
            return candidate;
        }
    }
    return localShard;
}

void Grid::EnqueueContextErg(int targetShard, ContextErg* e)
{
    Participation* targetPart = &m_parts[targetShard];
    Cooperator* targetOwner = targetPart->targetCoop.load(std::memory_order_acquire);
    if (!targetOwner || targetOwner->IsShuttingDown()) [[unlikely]]
    {
        detail::DestroyErg(e, e->m_poolClass);
        return;
    }

    ContextErg* head = targetPart->contextInbox.load(std::memory_order_relaxed);
    do
    {
        e->m_inboxNext = head;
    } while (!targetPart->contextInbox.compare_exchange_weak(
        head, e, std::memory_order_acq_rel, std::memory_order_relaxed));

    uint32_t s = targetPart->contextWakeState.load(std::memory_order_acquire);
    while (true)
    {
        if (s == 2)
        {
            return;
        }
        const uint32_t next = (s == 0) ? 1u : 2u;
        if (targetPart->contextWakeState.compare_exchange_weak(
                s, next, std::memory_order_acq_rel, std::memory_order_acquire))
        {
            if (s == 0 && !targetOwner->PostNotification(&targetPart->contextWakeEntry))
            {
                targetPart->FinishContextWakeCycle(/*spawnAllowed=*/false);
            }
            return;
        }
    }
}

bool Grid::InjectExternalErg(Erg* e, ExternalInjectSlot* slot) noexcept
{
    if (m_n <= 0 || m_joined.load(std::memory_order_acquire) <= 0)
    {
        return false;
    }

    const uint32_t start = m_externalCursor.fetch_add(1, std::memory_order_relaxed);
    for (int step = 0; step < m_n; ++step)
    {
        const int targetShard =
            static_cast<int>((start + static_cast<uint32_t>(step)) % static_cast<uint32_t>(m_n));
        Participation* part = &m_parts[targetShard];
        Cooperator* targetCoop = part->targetCoop.load(std::memory_order_acquire);
        if (!targetCoop || targetCoop->IsShuttingDown())
        {
            continue;
        }

        slot->m_next = nullptr;
        slot->m_inline = true;
        slot->m_grid = this;
        slot->m_part = part;
        slot->m_erg = e;
        slot->m_destroy = [](SubmissionEntry*) {};
        slot->m_invoke = [](SubmissionEntry* entry, Context*)
        {
            auto* s = static_cast<ExternalInjectSlot*>(entry);
            Grid* g = s->m_grid;
            Participation* p = s->m_part;
            Erg* erg = s->m_erg;
            Cooperator* owner = Cooperator::thread_cooperator;
            if (owner && owner == p->owner.load(std::memory_order_relaxed) &&
                !owner->IsShuttingDown() &&
                p->stealerActive.load(std::memory_order_acquire))
            {
                if (g->ShedErg(p->shard, erg))
                {
                    p->doorbell.Release(nullptr, /*schedule=*/false);
                    g->WakeIdlePeers(p->shard, 1);
                    return;
                }
            }
            try
            {
                RunErg(erg);
            }
            catch (...)
            {
                ::coop::detail::ReportUnhandledException("grid injected work item");
            }
        };

        if (targetCoop->PostNotification(slot))
        {
            return true;
        }
    }
    return false;
}

void Grid::WakeIdlePeers(int localShard, size_t maxWakes)
{
    if (m_n <= 1 || maxWakes == 0)
    {
        return;
    }

    std::atomic_thread_fence(std::memory_order_seq_cst);
    const uint64_t selfBit = localShard < 64 ? (uint64_t{1} << localShard) : 0;
    uint64_t parked = m_parkedMask.load(std::memory_order_acquire) & ~selfBit;
    if (parked == 0)
    {
        return;
    }

    Participation& selfPart = m_parts[localShard];
    int tierCount = selfPart.peerTierCount.load(std::memory_order_acquire);
    if (tierCount == 0) [[unlikely]]
    {
        PopulatePeerTierMasks(localShard);
        tierCount = selfPart.peerTierCount.load(std::memory_order_acquire);
    }

    uint64_t masks[3];
    int numMasks = 0;
    if (tierCount > 0)
    {
        numMasks = tierCount;
        for (int t = 0; t < tierCount; ++t)
        {
            masks[t] = selfPart.peerTierMasks[t].load(std::memory_order_relaxed);
        }
    }
    else
    {
        numMasks = 1;
        masks[0] = ~selfBit;
    }

    size_t woken = 0;
    while (woken < maxWakes && parked != 0)
    {
        uint64_t candidates = 0;
        for (int t = 0; t < numMasks; ++t)
        {
            candidates = parked & masks[t];
            if (candidates != 0)
            {
                break;
            }
        }
        if (candidates == 0)
        {
            break;
        }
        const int peerShard = __builtin_ctzll(candidates);
        const uint64_t peerBit = uint64_t{1} << peerShard;
        const uint64_t prev = m_parkedMask.fetch_and(~peerBit, std::memory_order_acq_rel);
        parked = prev & ~peerBit & ~selfBit;
        if ((prev & peerBit) != 0)
        {
            WakePeerShard(peerShard);
            ++woken;
        }
    }
}

void Grid::StealerLoop(Context* ctx, int shard)
{
    static constexpr size_t kStealBatchMax = 8;

    // Adaptive park interval: start aggressive, coast up to the cap only while persistently idle.
    // Both the interval and the idle-run counter are per-stealer locals -- no atomics, no shared
    // state, so the policy is entirely contained to this daemon (opt-in stays free).
    //
    time::Interval interval = m_recheckMin;
    int idleRun = 0;
    bool shortTurn = false;

    // Peer victim tiers: start with a single flat tier of all peers while sibling cooperators
    // finish their asynchronous Join setup, then partition once into up to three locality tiers
    // [same-LLC | same-NUMA | remote-NUMA] with empty tiers collapsed. Each scan starts from a
    // stealer-private PRNG offset so idle stealers spread across busy victims instead of colliding
    // in cyclic order on the first non-empty shard's top CAS.
    //
    const int peerCount = m_n > 1 ? m_n - 1 : 0;
    int inlinePeers[64];
    std::unique_ptr<int[]> heapPeers;
    int* peers = inlinePeers;
    if (peerCount > 64) [[unlikely]]
    {
        heapPeers.reset(new int[static_cast<size_t>(peerCount)]);
        peers = heapPeers.get();
    }
    for (int v = 0, w = 0; v < m_n; ++v)
    {
        if (v != shard)
        {
            peers[w++] = v;
        }
    }
    detail::StealTiers stealTiers{};
    if (peerCount > 0)
    {
        stealTiers.numTiers = 1;
        stealTiers.tiers[0] = {0, peerCount};
    }
    bool tiersReady = (m_n <= 1);
    Prng rng = Prng::Seeded(
        ctx->GetCooperator()->Seed() ^
        (static_cast<uint64_t>(shard + 1) * 0x9e3779b97f4a7c15ULL));

    // Local stack batch buffer: amortizes m_top seq_cst fences and CAS operations across up to
    // kStealBatchMax items. Any items remaining in batch[batchIdx .. batchCount) stay owned by
    // this stealer across quantum yields and are drained to completion even if ctx is killed
    // mid-batch, preserving single-item no-drop retirement semantics.
    //
    Erg* batch[kStealBatchMax];
    size_t batchIdx = 0;
    size_t batchCount = 0;

    auto pullNext = [&]() -> Erg*
    {
        if (batchIdx < batchCount)
        {
            return batch[batchIdx++];
        }
        if (ctx->IsKilled()) [[unlikely]]
        {
            return nullptr;
        }

        // CQE service can re-shed a pipeline while older work is still queued. Pull oldest first
        // so fresh stages cannot continually jump ahead and lengthen the older pipelines' tails.
        //
        if (const size_t n = m_shards.PullLocalBatch(shard, batch, kStealBatchMax))
        {
            batchIdx = 1;
            batchCount = n;
            return batch[0];
        }
        if (peerCount == 0)
        {
            return nullptr;
        }
        if (!tiersReady && m_ready.load(std::memory_order_acquire) == m_n) [[unlikely]]
        {
            int stackLlcs[64];
            int stackNodes[64];
            std::unique_ptr<int[]> heapTopo;
            int* llcs  = stackLlcs;
            int* nodes = stackNodes;
            if (m_n > 64) [[unlikely]]
            {
                heapTopo.reset(new int[static_cast<size_t>(m_n) * 2]);
                llcs  = heapTopo.get();
                nodes = llcs + m_n;
            }
            for (int i = 0; i < m_n; ++i)
            {
                llcs[i]  = m_parts[i].llcId.load(std::memory_order_relaxed);
                nodes[i] = m_parts[i].numaNode.load(std::memory_order_relaxed);
            }
            uint64_t masks[3] = {};
            stealTiers = detail::BuildStealTiers(
                shard, llcs, nodes, m_n, peers, masks);
            Participation& selfPart = m_parts[shard];
            if (selfPart.peerTierCount.load(std::memory_order_acquire) == 0)
            {
                for (int t = 0; t < stealTiers.numTiers; ++t)
                {
                    selfPart.peerTierMasks[t].store(masks[t], std::memory_order_relaxed);
                }
                selfPart.peerTierCount.store(stealTiers.numTiers, std::memory_order_release);
            }
            tiersReady = true;
        }
        for (int t = 0; t < stealTiers.numTiers; ++t)
        {
            const auto& span = stealTiers.tiers[t];
            const int start = static_cast<int>(rng.Below(static_cast<uint64_t>(span.count)));
            int victim = -1;
            if (const size_t n = m_shards.StealPeersBatch(
                    peers + span.offset, span.count, start, batch, kStealBatchMax, &victim))
            {
                COOP_FLIGHT_RECORD(perf::FlightEventKind::GridSteal,
                                   static_cast<uint64_t>(victim >= 0 ? victim : 0),
                                   static_cast<uint32_t>(n));
                batchIdx = 1;
                batchCount = n;
                return batch[0];
            }
        }
        return nullptr;
    };

    // Busy stealers must give the cooperator time to reap CQEs and service other contexts. Use a
    // 200us service interval, measured live between indivisible Ergs via the hardware cycle
    // counter (~4ns, zero vDSO calls), rather than an item count whose latency would depend on
    // morsel cost.
    //
    const uint64_t quantumTicks    = detail::HwTicksForInterval(detail::kStealerRunQuantum);
    const uint64_t recheckMinTicks = detail::HwTicksForInterval(m_recheckMin);
    uint64_t runStartTicks = detail::HwTicks();
    uint64_t lastPullTicks = runStartTicks;

    const uint64_t myBit = shard < 64 ? (uint64_t{1} << shard) : 0;
    Coordinator& doorbell = m_parts[shard].doorbell;
    StealerStats& stats = m_stats[shard];
    uint64_t parks = 0;
    uint64_t pulls = 0;
    int maxIdleRun = 0;

    while (batchIdx < batchCount || !ctx->IsKilled())
    {
        if (Erg* e = pullNext())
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
            lastPullTicks = detail::HwTicks();
            if (!ctx->IsKilled() && lastPullTicks - runStartTicks >= quantumTicks)
            {
                // The scheduler batches SQE submission across resumes. Flush and reap here so
                // this quantum also bounds IO service when the stealer is the only runnable context.
                //
                ctx->GetCooperator()->GetUring()->Poll();
                ctx->Yield(true); // outside RunErg's ThunkScope; force a scheduling opportunity
                runStartTicks = detail::HwTicks();
            }
            continue;
        }

        if (ctx->IsKilled()) [[unlikely]]
        {
            break;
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

        // With another runnable application context, a timer or its cancellation can sit
        // unsubmitted for a whole scheduler batch. Give the other contexts a turn and then retry
        // the pull in normal queue order. Allow fast turns for one minimum recheck interval after
        // work, then park after an empty fast turn. Slow turns already pace retries. A newly woken
        // waiter or a fresh Spawn parent alone is poor evidence of ongoing compute, and the
        // runtime's eventfd wake drainer is not an application producer. Retry when at least two
        // application contexts are queued or the sole runnable application context has voluntarily
        // yielded before.
        //
        Cooperator* owner = ctx->GetCooperator();
        auto& ready = owner->m_yielded;
        bool shouldYieldRetry = false;
        if (parks != 0 && !shortTurn && !ready.IsEmpty())
        {
            Context* firstApp = nullptr;
            for (Context* c = ready.Peek(); c != nullptr; c = ready.Next(c))
            {
                if (owner->IsWakeContext(c))
                {
                    continue;
                }
                if (firstApp != nullptr)
                {
                    shouldYieldRetry = true;
                    break;
                }
                firstApp = c;
            }
            if (!shouldYieldRetry && firstApp != nullptr && firstApp->m_statistics.yields != 0)
            {
                shouldYieldRetry = true;
            }
        }
        if (shouldYieldRetry)
        {
            const uint64_t startTicks = detail::HwTicks();
            ctx->Yield(true);
            runStartTicks = detail::HwTicks();
            shortTurn = runStartTicks - startTicks < recheckMinTicks &&
                        runStartTicks - lastPullTicks >= recheckMinTicks;
            continue;
        }
        shortTurn = false;

        // Publish our parked bit with seq_cst ordering and re-verify that every shard is still
        // empty and the local doorbell has not been rung. Pairs with NotifyShed / WakeIdlePeers
        // so a cross-cooperator burst cannot slip past our scan without seeing myBit set.
        //
        if (myBit != 0)
        {
            m_parkedMask.fetch_or(myBit, std::memory_order_seq_cst);
            if (doorbell.TryAcquire(ctx) || m_shards.AnyMayHaveWork())
            {
                m_parkedMask.fetch_and(~myBit, std::memory_order_relaxed);
                continue;
            }
        }

        // Idle: park until either the recheck timer fires or a local/remote Shed rings the
        // doorbell, whichever comes first (kill-aware).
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

        // Park explicitly on the cooperator's shared userspace timer queue regardless of the
        // cooperator's default TimerMode: a doorbell wake unlinks m_node in userspace (~5ns) with
        // zero IORING_OP_ASYNC_CANCEL SQEs and zero Handle::Flash() suspension.
        //
        time::Sleeper sleeper(ctx, interval);
        sleeper.ArmUserspaceQueue();

        CoordinateWithKill(ctx, &doorbell, sleeper.GetCoordinator());
        if (myBit != 0)
        {
            m_parkedMask.fetch_and(~myBit, std::memory_order_relaxed);
        }
        runStartTicks = detail::HwTicks(); // idle time does not consume the next active quantum
    }

    if (myBit != 0)
    {
        m_parkedMask.fetch_and(~myBit, std::memory_order_relaxed);
    }

    // Drain remaining Ergs queued on this shard before exiting: caller-owned Ergs (ParallelFor,
    // Ask, reusable pipelines) must run so unconditional CountdownLatches never hang during
    // shutdown, and stealer-owned Shed closures must destroy/recycle cleanly without leaking.
    // Clear owner/targetCoop so the Grid never dereferences this Cooperator after Shutdown/destroy.
    //
    m_parts[shard].stealerActive.store(false, std::memory_order_release);
    m_parts[shard].targetCoop.store(nullptr, std::memory_order_release);
    m_parts[shard].owner.store(nullptr, std::memory_order_release);
    ctx->GetCooperator()->m_participation = nullptr;
    DrainShardErgs(shard);
}

} // end namespace work
} // end namespace coop
