#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>

#include "deque.h"

namespace coop
{
namespace work
{
namespace detail
{

struct StealTierSpan
{
    int offset = 0;
    int count  = 0;
};

struct StealTiers
{
    StealTierSpan tiers[3];
    int           numTiers = 0;
};

// Partition peer shard indices (all v != self in [0, n)) into up to three locality tiers in
// outPeers: [same-LLC (within same-NUMA) | same-NUMA (other LLC) | remote-NUMA]. Empty tiers
// collapse out of StealTiers::tiers so a uniform single-LLC or single-socket grid pays zero
// extra tier branches on steal scans. When outTierMasks is non-null, populates the corresponding
// bitmasks (for shards < 64) in the same collapsed tier order for nearest-idle-peer wakeups.
//
inline StealTiers BuildStealTiers(
    int self,
    const int* shardLlcs,
    const int* shardNodes,
    int n,
    int* outPeers,
    uint64_t outTierMasks[3] = nullptr)
{
    StealTiers result{};
    if (outTierMasks)
    {
        outTierMasks[0] = 0;
        outTierMasks[1] = 0;
        outTierMasks[2] = 0;
    }
    if (n <= 1)
    {
        return result;
    }

    const int myNode = shardNodes ? shardNodes[self] : -1;
    const int myLlc  = shardLlcs ? shardLlcs[self] : -1;

    int w = 0;
    auto appendTier = [&](auto predicate)
    {
        const int start = w;
        uint64_t mask = 0;
        for (int v = 0; v < n; ++v)
        {
            if (v != self && predicate(v))
            {
                outPeers[w++] = v;
                if (v < 64)
                {
                    mask |= (uint64_t{1} << v);
                }
            }
        }
        const int count = w - start;
        if (count > 0)
        {
            const int idx = result.numTiers++;
            result.tiers[idx] = {start, count};
            if (outTierMasks)
            {
                outTierMasks[idx] = mask;
            }
        }
    };

    if (myNode < 0)
    {
        appendTier([](int) { return true; });
        return result;
    }

    if (myLlc >= 0)
    {
        appendTier([&](int v) { return shardNodes[v] == myNode && shardLlcs[v] == myLlc; });
        appendTier([&](int v) { return shardNodes[v] == myNode && shardLlcs[v] != myLlc; });
    }
    else
    {
        appendTier([&](int v) { return shardNodes[v] == myNode; });
    }
    appendTier([&](int v) { return shardNodes[v] != myNode; });
    return result;
}

// Partition peer shard indices (all v != self in [0, n)) into up to two NUMA tiers in outPeers:
// same-NUMA peers first [0, localCount), remote-NUMA peers second [localCount, n - 1).
//
// When the caller's NUMA node is unknown (< 0), all peers share its NUMA node, or no peer shares
// its NUMA node, all n - 1 peers collapse into a single tier (returns localCount == n - 1, leaving
// the remote tier empty) so stealers do not pay for an empty tier scan.
//
inline int BuildStealTiers(int self, const int* shardNodes, int n, int* outPeers)
{
    if (n <= 1)
    {
        return 0;
    }
    const int peerCount = n - 1;
    const int myNode = shardNodes[self];
    if (myNode < 0)
    {
        int w = 0;
        for (int v = 0; v < n; ++v)
        {
            if (v != self)
            {
                outPeers[w++] = v;
            }
        }
        return peerCount;
    }

    int w = 0;
    for (int v = 0; v < n; ++v)
    {
        if (v != self && shardNodes[v] == myNode)
        {
            outPeers[w++] = v;
        }
    }
    const int localCount = w;
    for (int v = 0; v < n; ++v)
    {
        if (v != self && shardNodes[v] != myNode)
        {
            outPeers[w++] = v;
        }
    }
    return localCount > 0 ? localCount : peerCount;
}

// Sharded work-stealing pool: one bounded Deque per worker. Shed pushes to the caller's OWN shard
// (owner-only). Pull pops the local shard, then steals from the other shards. The Deque's single-
// owner invariant is honored because Shed(w, ...) and the local pull inside Pull(w) only ever run on
// worker w's thread; other workers reach shard w solely through Steal.
//
// Generic on the payload T (a trivially-copyable nullable pointer). The Grid uses T = Erg*; a caller
// with a stable typed work item (an IO pipeline that re-sheds itself each stage) can use its own
// pointer to avoid a per-shed allocation. This is the steal mechanism; the Grid layers the
// cooperator participation, stealers, and the Shed verb on top.
//
template<typename T>
class Shards
{
    using Deque = detail::Deque<T, 8192>;
    static constexpr int kMaxStealPasses = 4;

  public:
    void Init(int n) { m_n = n; m_shards.reset(new Deque[n]); }
    int  Workers() const { return m_n; }

    // Owner of shard w only. Returns false if the shard is full (caller overflows out of band).
    //
    bool Shed(int w, T t) { return m_shards[w].PushBottom(t); }

    bool MayHaveWork(int w) const { return m_shards[w].MayHaveWork(); }

    bool AnyMayHaveWork() const
    {
        for (int i = 0; i < m_n; ++i)
        {
            if (m_shards[i].MayHaveWork())
            {
                return true;
            }
        }
        return false;
    }

    int64_t SizeApprox(int w) const { return m_shards[w].SizeApprox(); }

    // Claim up to maxBatch items from the top of shard w without fair-share halving, used when a
    // shutting-down stealer or ~Grid drains remaining queued Ergs.
    //
    size_t DrainBatch(int w, T* out, size_t maxBatch)
    {
        while (m_shards[w].MayHaveWork())
        {
            if (const size_t n = m_shards[w].StealBatch(out, maxBatch, /*takeHalf=*/false))
            {
                return n;
            }
        }
        return 0;
    }

    // Owner of shard w only, oldest-first batch pull. On a single-worker grid claims up to
    // maxBatch items outright; on a multi-worker grid bounds the batch by the shard's fair share
    // across m_n workers so small parallel bursts (such as M - 1 ParallelFor workers or M
    // ShedContext tasks) leave items for sibling stealers while deep bursts claim full batches.
    //
    size_t PullLocalBatch(int w, T* out, size_t maxBatch)
    {
        const bool hasPeers = m_n > 1;
        while (m_shards[w].MayHaveWork())
        {
            size_t cap = maxBatch;
            if (hasPeers)
            {
                const size_t approx = static_cast<size_t>(m_shards[w].SizeApprox());
                cap = std::clamp<size_t>(approx / static_cast<size_t>(m_n), 1, maxBatch);
            }
            if (const size_t n = m_shards[w].StealBatch(out, cap, /*takeHalf=*/hasPeers))
            {
                return n;
            }
        }
        return 0;
    }

    // Owner of shard w only. Check MayHaveWork() before paying a seq_cst barrier on an empty
    // local deque. In oldestFirst mode the owner arbitrates at the thief end via top CAS, so
    // retry if a concurrent thief won one CAS race while items remain on this shard.
    //
    T PullLocal(int w, bool oldestFirst = false)
    {
        T t;
        if (oldestFirst)
        {
            while (m_shards[w].MayHaveWork())
            {
                if (m_shards[w].Steal(t))
                {
                    return t;
                }
            }
            return nullptr;
        }
        if (m_shards[w].MayHaveWork() && m_shards[w].PopBottom(t))
        {
            return t;
        }
        return nullptr;
    }

    // Probe a single peer shard, skipping Steal's seq_cst fence when the shard is empty.
    //
    T StealFrom(int victim)
    {
        T t;
        if (m_shards[victim].MayHaveWork() && m_shards[victim].Steal(t))
        {
            return t;
        }
        return nullptr;
    }

    // Scan a tier of peer shard indices starting at `start` (in [0, count)), wrapping around
    // without division. If a non-empty victim loses a top CAS race to another thief, scan the
    // remaining peers in the tier first so uncontended shards absorb load; retry boundedly only if
    // no other peer satisfied the steal and a victim still has items queued.
    //
    T StealPeers(const int* peers, int count, int start)
    {
        if (count <= 0)
        {
            return nullptr;
        }
        for (int pass = 0; pass < kMaxStealPasses; ++pass)
        {
            bool contended = false;
            int idx = start;
            for (int i = 0; i < count; ++i)
            {
                const int v = peers[idx];
                if (++idx == count)
                {
                    idx = 0;
                }
                if (!m_shards[v].MayHaveWork())
                {
                    continue;
                }
                T t;
                if (m_shards[v].Steal(t))
                {
                    return t;
                }
                if (m_shards[v].MayHaveWork())
                {
                    contended = true;
                }
            }
            if (!contended)
            {
                break;
            }
        }
        return nullptr;
    }

    // Batch-steal variant of StealPeers: claims up to a fair-share batch from the first non-empty
    // victim in the tier with a single m_top CAS.
    //
    size_t StealPeersBatch(
        const int* peers, int count, int start, T* out, size_t maxBatch, int* victimOut = nullptr)
    {
        if (count <= 0 || maxBatch == 0)
        {
            return 0;
        }
        const size_t workers = m_n > 1 ? static_cast<size_t>(m_n) : 1;
        for (int pass = 0; pass < kMaxStealPasses; ++pass)
        {
            bool contended = false;
            int idx = start;
            for (int i = 0; i < count; ++i)
            {
                const int v = peers[idx];
                if (++idx == count)
                {
                    idx = 0;
                }
                if (!m_shards[v].MayHaveWork())
                {
                    continue;
                }
                const size_t approx = static_cast<size_t>(m_shards[v].SizeApprox());
                const size_t cap = std::clamp<size_t>(approx / workers, 1, maxBatch);
                if (const size_t n = m_shards[v].StealBatch(out, cap, /*takeHalf=*/true))
                {
                    if (victimOut)
                    {
                        *victimOut = v;
                    }
                    return n;
                }
                if (m_shards[v].MayHaveWork())
                {
                    contended = true;
                }
            }
            if (!contended)
            {
                break;
            }
        }
        return 0;
    }

    // Worker w: take local work, else steal from another shard (FIFO). nullptr if no item was claimed.
    // Local work defaults to LIFO for locality; oldestFirst uses the thief end to prevent newer
    // re-sheds overtaking queued work when Grid interleaves pulls with completion service.
    //
    T Pull(int w, bool oldestFirst = false)
    {
        if (T t = PullLocal(w, oldestFirst))
        {
            return t;
        }
        for (int pass = 0; pass < kMaxStealPasses; ++pass)
        {
            bool contended = false;
            for (int i = 1; i < m_n; i++)
            {
                const int v = (w + i) % m_n;
                if (!m_shards[v].MayHaveWork())
                {
                    continue;
                }
                T t;
                if (m_shards[v].Steal(t))
                {
                    return t;
                }
                if (m_shards[v].MayHaveWork())
                {
                    contended = true;
                }
            }
            if (!contended)
            {
                break;
            }
        }
        return nullptr;
    }

  private:
    std::unique_ptr<Deque[]> m_shards;
    int m_n = 0;
};

} // end namespace detail
} // end namespace work
} // end namespace coop
