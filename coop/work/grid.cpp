#include "grid.h"
#include "assist.h"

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
    m_activeAssistMask.store(0, std::memory_order_relaxed);
    m_assistAllocCursor.store(0, std::memory_order_relaxed);
    for (uint32_t g = 0; g < kMaxAssistGroups; ++g)
    {
        m_assistBoard[g].state.store(0, std::memory_order_relaxed);
        m_assistBoard[g].group.store(nullptr, std::memory_order_relaxed);
        m_assistBoard[g].eligibleMask.store(0, std::memory_order_relaxed);
    }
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

uint64_t Grid::ParkedPeerMask(uint64_t eligibleMask, int excludeShard) const noexcept
{
    if (m_n <= 0)
    {
        return 0;
    }
    const int capped = std::min(m_n, 64);
    const uint64_t validMask = capped == 64 ? ~uint64_t{0} : ((uint64_t{1} << capped) - 1ULL);
    const uint64_t selfBit =
        (excludeShard >= 0 && excludeShard < 64) ? (uint64_t{1} << excludeShard) : 0ULL;
    return m_parkedMask.load(std::memory_order_relaxed) & validMask & eligibleMask & ~selfBit;
}

uint64_t Grid::IdlePeerMask(uint64_t eligibleMask, int excludeShard) const noexcept
{
    if (!m_parts || m_n <= 0)
    {
        return 0;
    }
    uint64_t candidates = ParkedPeerMask(eligibleMask, excludeShard);
    uint64_t idle = 0;
    while (candidates != 0)
    {
        const int s = __builtin_ctzll(candidates);
        candidates &= (candidates - 1ULL);
        const Participation& p = m_parts[s];
        if (!p.stealerActive.load(std::memory_order_acquire))
        {
            continue;
        }
        Participation::PinnedOwner const owner(p);
        if (owner && owner->IsSchedulerIdleApprox())
        {
            idle |= (uint64_t{1} << s);
        }
    }
    return idle;
}

bool Grid::IsShardUnoccupied(int shard) const noexcept
{
    if (!m_parts || shard < 0 || shard >= m_n)
    {
        return false;
    }
    const Participation& p = m_parts[shard];
    if (!p.stealerActive.load(std::memory_order_acquire))
    {
        return false;
    }
    Participation::PinnedOwner const owner(p);
    if (!owner || !owner->IsUnoccupiedApprox())
    {
        return false;
    }
    if (p.contextInbox.load(std::memory_order_relaxed) != nullptr ||
        m_shards.SizeApprox(shard) > 0)
    {
        return false;
    }
    return true;
}

uint64_t Grid::UnoccupiedPeerMask(uint64_t eligibleMask, int excludeShard) const noexcept
{
    if (!m_parts || m_n <= 0)
    {
        return 0;
    }
    const int capped = std::min(m_n, 64);
    const uint64_t validMask = capped == 64 ? ~uint64_t{0} : ((uint64_t{1} << capped) - 1ULL);
    const uint64_t selfBit =
        (excludeShard >= 0 && excludeShard < 64) ? (uint64_t{1} << excludeShard) : 0ULL;
    uint64_t candidates = validMask & eligibleMask & ~selfBit;
    uint64_t unoccupied = 0;
    while (candidates != 0)
    {
        const int s = __builtin_ctzll(candidates);
        candidates &= (candidates - 1ULL);
        if (IsShardUnoccupied(s))
        {
            unoccupied |= (uint64_t{1} << s);
        }
    }
    return unoccupied;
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
        part->ownerPinState.store(Participation::kOwnerActiveBit, std::memory_order_release);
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
            part->ownerPinState.fetch_and(
                ~Participation::kOwnerActiveBit, std::memory_order_acq_rel);
            while ((part->ownerPinState.load(std::memory_order_acquire) &
                    Participation::kOwnerRefMask) != 0)
            {
                coop::detail::WakePause();
            }
            part->owner.store(nullptr, std::memory_order_release);
            owner->m_participation = nullptr;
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
    Participation::PinnedOwner peerOwner(*peerPart);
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
    (void)WakeEligiblePeers(localShard, ~uint64_t{0}, maxWakes, /*requireSchedulerIdle=*/false);
}

size_t Grid::WakeEligiblePeers(
    int localShard,
    uint64_t eligibleMask,
    size_t maxWakes,
    bool requireSchedulerIdle) noexcept
{
    if (m_n <= 0 || maxWakes == 0 || eligibleMask == 0)
    {
        return 0;
    }
    if (localShard >= 0 && m_n <= 1)
    {
        return 0;
    }

    std::atomic_thread_fence(std::memory_order_seq_cst);
    const uint64_t selfBit =
        (localShard >= 0 && localShard < 64) ? (uint64_t{1} << localShard) : 0ULL;
    uint64_t rawParked = m_parkedMask.load(std::memory_order_acquire) & eligibleMask & ~selfBit;
    if (rawParked == 0)
    {
        return 0;
    }
    uint64_t parked = rawParked;
    if (requireSchedulerIdle)
    {
        // Filter out shards whose stealer parked earlier while a non-daemon user fiber is actively
        // executing CPU work (not in WaitTiered / WaitAndPoll). Completely unoccupied shards
        // (LiveUserContextsApprox() == 0) and IO-blocked shards (IsSchedulerIdleApprox() == true)
        // remain eligible for immediate wakeup.
        parked = 0;
        uint64_t rem = rawParked;
        while (rem != 0)
        {
            int const s = __builtin_ctzll(rem);
            rem &= (rem - 1ULL);
            if (s >= m_n)
            {
                continue;
            }
            Participation::PinnedOwner const owner(m_parts[s]);
            if (owner &&
                (owner->LiveUserContextsApprox() == 0 || owner->IsSchedulerIdleApprox()))
            {
                parked |= (uint64_t{1} << s);
            }
        }
    }
    if (parked == 0)
    {
        return 0;
    }

    uint64_t masks[3];
    int numMasks = 0;
    if (localShard >= 0 && localShard < m_n)
    {
        Participation& selfPart = m_parts[localShard];
        int tierCount = selfPart.peerTierCount.load(std::memory_order_acquire);
        if (tierCount == 0) [[unlikely]]
        {
            PopulatePeerTierMasks(localShard);
            tierCount = selfPart.peerTierCount.load(std::memory_order_acquire);
        }
        if (tierCount > 0)
        {
            numMasks = tierCount;
            for (int t = 0; t < tierCount; ++t)
            {
                masks[t] = selfPart.peerTierMasks[t].load(std::memory_order_relaxed) & eligibleMask;
            }
        }
    }
    else if (Cooperator* const caller = Cooperator::thread_cooperator)
    {
        int const myNode = caller->NumaNode();
        int const myLlc  = GetTopology().LlcForCpu(caller->CpuId());
        if (myNode >= 0)
        {
            uint64_t sameLlc = 0;
            uint64_t sameNode = 0;
            uint64_t remote = 0;
            int const limit = m_n < 64 ? m_n : 64;
            for (int i = 0; i < limit; ++i)
            {
                uint64_t const bit = uint64_t{1} << i;
                if ((eligibleMask & bit) == 0)
                {
                    continue;
                }
                int const pNode = m_parts[i].numaNode.load(std::memory_order_relaxed);
                int const pLlc  = m_parts[i].llcId.load(std::memory_order_relaxed);
                if (pNode == myNode && myLlc >= 0 && pLlc == myLlc)
                {
                    sameLlc |= bit;
                }
                else if (pNode == myNode)
                {
                    sameNode |= bit;
                }
                else
                {
                    remote |= bit;
                }
            }
            if (sameLlc != 0) masks[numMasks++] = sameLlc;
            if (sameNode != 0) masks[numMasks++] = sameNode;
            if (remote != 0) masks[numMasks++] = remote;
        }
    }

    if (numMasks == 0)
    {
        numMasks = 1;
        masks[0] = eligibleMask & ~selfBit;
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
        parked &= prev & ~peerBit;
        if ((prev & peerBit) != 0)
        {
            WakePeerShard(peerShard);
            ++woken;
        }
    }
    return woken;
}

int Grid::RegisterAssistGroup(AssistGroup* grp, uint64_t eligibleMask) noexcept
{
    if (m_n <= 0 || eligibleMask == 0 || grp == nullptr)
    {
        return -1;
    }

    uint32_t const start = m_assistAllocCursor.fetch_add(1, std::memory_order_relaxed);
    for (uint32_t step = 0; step < kMaxAssistGroups; ++step)
    {
        uint32_t const idx = (start + step) % kMaxAssistGroups;
        AssistBoardSlot& slot = m_assistBoard[idx];
        uint64_t expected = 0;
        if (!slot.state.compare_exchange_strong(
                expected,
                AssistBoardSlot::kAllocatingBit,
                std::memory_order_acq_rel,
                std::memory_order_relaxed))
        {
            continue;
        }

        grp->m_joinLatch.Reset(1);
        slot.group.store(grp, std::memory_order_relaxed);
        slot.eligibleMask.store(eligibleMask, std::memory_order_relaxed);
        slot.state.store(AssistBoardSlot::kActiveBit, std::memory_order_release);
        m_activeAssistMask.fetch_or(uint64_t{1} << idx, std::memory_order_release);
        return static_cast<int>(idx);
    }
    return -1;
}

void Grid::UpdateAssistParticipants(int boardSlot, uint64_t eligibleMask) noexcept
{
    assert(boardSlot >= 0 && static_cast<uint32_t>(boardSlot) < kMaxAssistGroups);
    m_assistBoard[boardSlot].eligibleMask.store(eligibleMask, std::memory_order_release);
}

uint32_t Grid::OfferedAssistGroupCount() const noexcept
{
    uint64_t active = m_activeAssistMask.load(std::memory_order_acquire);
    uint32_t count = 0;
    while (active != 0)
    {
        unsigned const idx = static_cast<unsigned>(__builtin_ctzll(active));
        active &= (active - 1ULL);

        AssistBoardSlot const& slot = m_assistBoard[idx];
        uint64_t s = slot.state.load(std::memory_order_acquire);
        AssistGroup* pinned = nullptr;
        auto& mutState = const_cast<std::atomic<uint64_t>&>(slot.state);
        while ((s & AssistBoardSlot::kActiveBit) != 0 &&
               (s & AssistBoardSlot::kClosingBit) == 0)
        {
            if (mutState.compare_exchange_weak(
                    s, s + 1, std::memory_order_acq_rel, std::memory_order_acquire))
            {
                pinned = slot.group.load(std::memory_order_relaxed);
                break;
            }
        }
        if (!pinned)
        {
            continue;
        }
        bool const busy = pinned->HasOfferedSlots() || pinned->ActiveHelpers() > 0;
        CountdownLatch* const joinLatch = &pinned->m_joinLatch;
        uint64_t const prev = mutState.fetch_sub(1, std::memory_order_acq_rel);
        if (prev == (AssistBoardSlot::kClosingBit | 1ULL))
        {
            auto& mutSlot = const_cast<AssistBoardSlot&>(slot);
            mutSlot.group.store(nullptr, std::memory_order_relaxed);
            mutSlot.eligibleMask.store(0, std::memory_order_relaxed);
            mutSlot.state.store(0, std::memory_order_release);
            joinLatch->Arrive();
        }
        if (busy)
        {
            ++count;
        }
    }
    return count;
}

bool Grid::BeginUnregisterAssistGroup(int boardSlot, AssistGroup* grp) noexcept
{
    assert(boardSlot >= 0 && static_cast<uint32_t>(boardSlot) < kMaxAssistGroups);
    uint64_t const bit = uint64_t{1} << static_cast<unsigned>(boardSlot);
    m_activeAssistMask.fetch_and(~bit, std::memory_order_acq_rel);

    AssistBoardSlot& slot = m_assistBoard[boardSlot];
    uint64_t s = slot.state.load(std::memory_order_acquire);
    for (;;)
    {
        assert((s & AssistBoardSlot::kActiveBit) != 0 &&
               (s & AssistBoardSlot::kClosingBit) == 0);
        uint64_t const refs = (s & AssistBoardSlot::kRefMask);
        uint64_t const next = AssistBoardSlot::kClosingBit | refs;
        if (slot.state.compare_exchange_weak(
                s, next, std::memory_order_acq_rel, std::memory_order_acquire))
        {
            if (refs == 0)
            {
                slot.group.store(nullptr, std::memory_order_relaxed);
                slot.eligibleMask.store(0, std::memory_order_relaxed);
                slot.state.store(0, std::memory_order_release);
                grp->m_joinLatch.Reset(0);
                return true;
            }
            return false;
        }
    }
}

bool Grid::HasEligibleAssistWork(int shard) noexcept
{
    if (shard < 0 || shard >= 64)
    {
        return false;
    }
    uint64_t active = m_activeAssistMask.load(std::memory_order_acquire);
    if (active == 0) [[likely]]
    {
        return false;
    }

    uint64_t const myBit = uint64_t{1} << static_cast<unsigned>(shard);
    while (active != 0)
    {
        unsigned const idx = static_cast<unsigned>(__builtin_ctzll(active));
        active &= (active - 1);

        AssistBoardSlot& slot = m_assistBoard[idx];
        if ((slot.eligibleMask.load(std::memory_order_relaxed) & myBit) == 0)
        {
            continue;
        }

        uint64_t s = slot.state.load(std::memory_order_acquire);
        AssistGroup* pinned = nullptr;
        while ((s & AssistBoardSlot::kActiveBit) != 0 &&
               (s & AssistBoardSlot::kClosingBit) == 0)
        {
            if (slot.state.compare_exchange_weak(
                    s, s + 1, std::memory_order_acq_rel, std::memory_order_acquire))
            {
                pinned = slot.group.load(std::memory_order_relaxed);
                break;
            }
        }
        if (!pinned)
        {
            continue;
        }

        bool const hasOffers = pinned->HasOfferedSlots();
        CountdownLatch* const joinLatch = &pinned->m_joinLatch;
        uint64_t const prev = slot.state.fetch_sub(1, std::memory_order_acq_rel);
        if (prev == (AssistBoardSlot::kClosingBit | 1ULL))
        {
            slot.group.store(nullptr, std::memory_order_relaxed);
            slot.eligibleMask.store(0, std::memory_order_relaxed);
            slot.state.store(0, std::memory_order_release);
            joinLatch->Arrive();
        }
        if (hasOffers)
        {
            return true;
        }
    }
    return false;
}

bool Grid::TryRunAssist(
    Context* ctx,
    int shard,
    uint32_t& cursor,
    uint64_t quantumDeadlineTicks,
    AssistReturnReason* outReason,
    bool* outRenewed,
    uint64_t* outEligibleMask,
    bool* outWakeSchedulerIdle) noexcept
{
    if (outRenewed)
    {
        *outRenewed = false;
    }
    if (outEligibleMask)
    {
        *outEligibleMask = 0;
    }
    if (outWakeSchedulerIdle)
    {
        *outWakeSchedulerIdle = false;
    }
    if (shard < 0 || shard >= 64 || (ctx != nullptr && ctx->IsKilled()))
    {
        return false;
    }

    uint64_t const active = m_activeAssistMask.load(std::memory_order_acquire);
    if (active == 0) [[likely]]
    {
        return false;
    }

    uint64_t const myBit = uint64_t{1} << static_cast<unsigned>(shard);
    uint32_t const rot = cursor++ & 63u;
    uint64_t rem = active;
    while (rem != 0)
    {
        uint64_t const shifted = (rot == 0) ? rem : ((rem >> rot) | (rem << (64u - rot)));
        unsigned const bitOffset = static_cast<unsigned>(__builtin_ctzll(shifted));
        unsigned const idx = (bitOffset + rot) & 63u;
        rem &= ~(uint64_t{1} << idx);

        AssistBoardSlot& boardSlot = m_assistBoard[idx];
        uint64_t const eligible = boardSlot.eligibleMask.load(std::memory_order_acquire);
        if ((eligible & myBit) == 0)
        {
            continue;
        }

        uint64_t s = boardSlot.state.load(std::memory_order_acquire);
        AssistGroup* grp = nullptr;
        while ((s & AssistBoardSlot::kActiveBit) != 0 &&
               (s & AssistBoardSlot::kClosingBit) == 0)
        {
            if (boardSlot.state.compare_exchange_weak(
                    s, s + 1, std::memory_order_acq_rel, std::memory_order_acquire))
            {
                grp = boardSlot.group.load(std::memory_order_relaxed);
                break;
            }
        }
        if (!grp)
        {
            continue;
        }

        uint64_t const pinnedEligible = boardSlot.eligibleMask.load(std::memory_order_acquire);
        int const claimedSlot =
            ((pinnedEligible & myBit) != 0)
                ? grp->ClaimOfferedSlot(static_cast<unsigned>(shard))
                : -1;

        AssistReturnReason reason = AssistReturnReason::None;
        bool renewed = false;
        bool wakeSchedulerIdle = false;
        if (claimedSlot > 0)
        {
            reason = grp->ExecuteClaimedSlot(
                static_cast<unsigned>(claimedSlot),
                ctx,
                static_cast<unsigned>(shard),
                quantumDeadlineTicks,
                &renewed,
                &wakeSchedulerIdle);
        }

        CountdownLatch* const joinLatch = &grp->m_joinLatch;
        uint64_t const prev = boardSlot.state.fetch_sub(1, std::memory_order_acq_rel);
        assert((prev & AssistBoardSlot::kRefMask) >= 1);
        if (prev == (AssistBoardSlot::kClosingBit | 1ULL))
        {
            boardSlot.group.store(nullptr, std::memory_order_relaxed);
            boardSlot.eligibleMask.store(0, std::memory_order_relaxed);
            boardSlot.state.store(0, std::memory_order_release);
            joinLatch->Arrive();
        }

        if (claimedSlot > 0)
        {
            if (outReason)
            {
                *outReason = reason;
            }
            if (outRenewed)
            {
                *outRenewed = renewed;
            }
            if (outEligibleMask)
            {
                *outEligibleMask = pinnedEligible;
            }
            if (outWakeSchedulerIdle)
            {
                *outWakeSchedulerIdle = wakeSchedulerIdle;
            }
            return true;
        }
    }
    return false;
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
    uint32_t assistCursor = static_cast<uint32_t>(shard);
    bool preferAssistNext = false;

    while (batchIdx < batchCount || !ctx->IsKilled())
    {
        // Interleave bounded AssistGroup turns fairly with Erg pulls so neither starves the other,
        // while keeping batch-held local/stolen Ergs draining whenever no assist group is active.
        //
        AssistReturnReason assistReason = AssistReturnReason::None;
        bool assistRenewed = false;
        bool assistWakeSchedulerIdle = false;
        uint64_t assistEligibleMask = 0;
        auto finishAssistTurn = [&]()
        {
            stats.pulls.store(++pulls, std::memory_order_relaxed);
            interval = m_recheckMin;
            idleRun = 0;
            shortTurn = false;
            lastPullTicks = detail::HwTicks();
            if (assistRenewed)
            {
                // Advertise the renewed offer with WakeEligiblePeers' full seq_cst Dekker fence so
                // an idle eligible peer wakes even if this stealer next drains a batch of Ergs,
                // yields for local service pressure, or exits on shutdown.
                (void)WakeEligiblePeers(shard, assistEligibleMask, 1, assistWakeSchedulerIdle);
            }
            bool const serviceNow =
                (assistReason == AssistReturnReason::ServicePressure ||
                 assistReason == AssistReturnReason::QuantumBudget ||
                 lastPullTicks - runStartTicks >= quantumTicks);
            if (!ctx->IsKilled() && serviceNow)
            {
                Cooperator* const host = ctx->GetCooperator();
                host->GetUring()->Poll();
                host->DrainSubmissions();
                host->DrainContinuationsPaced();
                ctx->Yield(true);
                runStartTicks = detail::HwTicks();
            }
        };

        bool const checkAssistFirst =
            preferAssistNext && batchIdx >= batchCount &&
            m_activeAssistMask.load(std::memory_order_relaxed) != 0;
        if (checkAssistFirst &&
            TryRunAssist(
                ctx,
                shard,
                assistCursor,
                runStartTicks + quantumTicks,
                &assistReason,
                &assistRenewed,
                &assistEligibleMask,
                &assistWakeSchedulerIdle))
        {
            preferAssistNext = false;
            finishAssistTurn();
            continue;
        }

        if (Erg* e = pullNext())
        {
            preferAssistNext = true;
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
                Cooperator* const host = ctx->GetCooperator();
                host->GetUring()->Poll();
                host->DrainSubmissions();
                host->DrainContinuationsPaced();
                ctx->Yield(true); // outside RunErg's ThunkScope; force a scheduling opportunity
                runStartTicks = detail::HwTicks();
            }
            continue;
        }

        if (TryRunAssist(
                ctx,
                shard,
                assistCursor,
                runStartTicks + quantumTicks,
                &assistReason,
                &assistRenewed,
                &assistEligibleMask,
                &assistWakeSchedulerIdle))
        {
            finishAssistTurn();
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
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (doorbell.TryAcquire(ctx) || m_shards.AnyMayHaveWork() ||
                HasEligibleAssistWork(shard))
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
    m_parts[shard].ownerPinState.fetch_and(
        ~Participation::kOwnerActiveBit, std::memory_order_acq_rel);
    while ((m_parts[shard].ownerPinState.load(std::memory_order_acquire) &
            Participation::kOwnerRefMask) != 0)
    {
        coop::detail::WakePause();
    }
    m_parts[shard].targetCoop.store(nullptr, std::memory_order_release);
    m_parts[shard].owner.store(nullptr, std::memory_order_release);
    ctx->GetCooperator()->m_participation = nullptr;
    DrainShardErgs(shard);
}

} // end namespace work
} // end namespace coop
