#include "epoch.h"
#include "coop/cooperator.h"
#include "coop/perf/probe.h"

#if defined(__x86_64__)
#include <immintrin.h>
#endif

namespace coop
{
namespace epoch
{

static __thread Manager* t_manager{nullptr};

namespace detail
{
namespace
{

inline void SpinPause() noexcept
{
#if defined(__x86_64__)
    _mm_pause();
#elif defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#endif
}

// Monotonic counter incremented exclusively by PinDerived() after publishing the derived pin into
// the receiving cooperator's WatermarkSlot and PublishedPinSlot.
//
// Fresh OLTP Pin()/TryPin(), AdvancePin()/TryAdvancePin(), Unpin(), and Guard Enter()/Exit() never
// write this line, so it remains clean in Shared L1 cache across all cores. SafeEpoch() and
// SnapshotAllApplicationPins() bracket each pass with acquire loads of this counter: when
// unchanged, no cross-slot derived handoff could have slipped from a high slot index to an
// already-scanned low slot index. If all bounded passes witness active handoff churn, both scans
// return their unconditional conservative floor (Epoch{1}).
//
struct alignas(64) DerivedHandoffTracker
{
    std::atomic<uint64_t> m_gen{0};
};

DerivedHandoffTracker s_derivedHandoff;

struct alignas(64) WatermarkSlot
{
    std::atomic<Epoch> m_watermark{Epoch::Alive()};
    std::atomic<bool>  m_occupied{false};
};

static_assert(std::atomic<Epoch>::is_always_lock_free);
static_assert(sizeof(WatermarkSlot) == 64);

void WritePublishedPinSlot(
    PublishedPinSlot* dst,
    uint32_t count,
    Epoch truncatedFrom,
    Epoch const* epochs) noexcept
{
    uint64_t const seq = dst->m_seq.load(std::memory_order_relaxed);
    assert((seq & 1u) == 0u);
    dst->m_seq.store(seq + 1, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);

    dst->m_count.store(count, std::memory_order_relaxed);
    dst->m_truncatedFrom.store(truncatedFrom, std::memory_order_relaxed);
    for (uint32_t i = 0; i < count; ++i)
    {
        dst->m_epochs[i].store(epochs[i], std::memory_order_relaxed);
    }

    dst->m_seq.store(seq + 2, std::memory_order_release);
}

void PublishDistinctCacheToSlot(PublishedPinSlot* dst, DistinctPinCache const& cache) noexcept
{
    uint64_t const seq = dst->m_seq.load(std::memory_order_relaxed);
    assert((seq & 1u) == 0u);
    dst->m_seq.store(seq + 1, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);

    uint32_t const count = cache.PublishedCount();
    dst->m_count.store(count, std::memory_order_relaxed);
    dst->m_truncatedFrom.store(cache.TruncatedFrom(), std::memory_order_relaxed);
    auto const* entries = cache.Entries();
    for (uint32_t i = 0; i < count; ++i)
    {
        dst->m_epochs[i].store(entries[i].epoch, std::memory_order_relaxed);
    }

    dst->m_seq.store(seq + 2, std::memory_order_release);
}

struct EpochSlotTable
{
    static constexpr uint32_t kChunkSlots = 64;
    static constexpr uint32_t kMaxSeqlockSpins = 256;
    static constexpr uint32_t kMaxHandoffPasses = 4;

    struct Chunk
    {
        WatermarkSlot       m_watermarks[kChunkSlots]{};
        PublishedPinSlot    m_pinSets[kChunkSlots]{};
        std::atomic<Chunk*> m_next{nullptr};
    };

    Chunk                 m_root{};
    std::atomic<uint32_t> m_activeBound{0};

    void Acquire(
        Epoch initialWatermark,
        PublishedPinSlot const& initialPins,
        uint32_t* slotIndexOut,
        std::atomic<Epoch>** watermarkSlotOut,
        PublishedPinSlot** pinSlotOut)
    {
        Chunk* chunk = &m_root;
        uint32_t base = 0;

        while (true)
        {
            for (uint32_t i = 0; i < kChunkSlots; ++i)
            {
                WatermarkSlot& wmSlot = chunk->m_watermarks[i];
                if (wmSlot.m_occupied.load(std::memory_order_relaxed))
                {
                    continue;
                }
                bool expected = false;
                if (wmSlot.m_occupied.compare_exchange_strong(
                        expected, true,
                        std::memory_order_acq_rel,
                        std::memory_order_relaxed))
                {
                    uint32_t const globalIdx = base + i;
                    PublishedPinSlot& pinSlot = chunk->m_pinSets[i];

                    wmSlot.m_watermark.store(initialWatermark, std::memory_order_release);

                    uint32_t const initCount = initialPins.m_count.load(std::memory_order_relaxed);
                    Epoch const initTrunc =
                        initialPins.m_truncatedFrom.load(std::memory_order_relaxed);
                    Epoch localBuf[PublishedPinSlot::kCapacity];
                    for (uint32_t k = 0; k < initCount; ++k)
                    {
                        localBuf[k] = initialPins.m_epochs[k].load(std::memory_order_relaxed);
                    }
                    WritePublishedPinSlot(&pinSlot, initCount, initTrunc, localBuf);

                    uint32_t bound = m_activeBound.load(std::memory_order_acquire);
                    while (bound <= globalIdx &&
                           !m_activeBound.compare_exchange_weak(
                               bound, globalIdx + 1,
                               std::memory_order_release,
                               std::memory_order_acquire))
                    {
                    }

                    // Order slot activation and any pre-existing pins before context execution or
                    // external observation of Launch() registration.
                    //
                    std::atomic_thread_fence(std::memory_order_seq_cst);
                    *slotIndexOut = globalIdx;
                    *watermarkSlotOut = &wmSlot.m_watermark;
                    *pinSlotOut = &pinSlot;
                    return;
                }
            }

            Chunk* next = chunk->m_next.load(std::memory_order_acquire);
            if (!next)
            {
                auto* candidate = new Chunk();
                Chunk* expectedNull = nullptr;
                if (chunk->m_next.compare_exchange_strong(
                        expectedNull, candidate,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire))
                {
                    next = candidate;
                }
                else
                {
                    delete candidate;
                    next = expectedNull;
                }
            }
            chunk = next;
            base += kChunkSlots;
        }
    }

    Chunk* LocateChunk(uint32_t slotIndex, uint32_t* localIdxOut) noexcept
    {
        Chunk* chunk = &m_root;
        uint32_t rem = slotIndex;
        while (rem >= kChunkSlots)
        {
            chunk = chunk->m_next.load(std::memory_order_acquire);
            assert(chunk != nullptr);
            rem -= kChunkSlots;
        }
        *localIdxOut = rem;
        return chunk;
    }

    void Release(uint32_t slotIndex) noexcept
    {
        uint32_t localIdx = 0;
        Chunk* chunk = LocateChunk(slotIndex, &localIdx);
        WatermarkSlot& wmSlot = chunk->m_watermarks[localIdx];
        PublishedPinSlot& pinSlot = chunk->m_pinSets[localIdx];
        assert(wmSlot.m_occupied.load(std::memory_order_relaxed));

        // Reset both published surfaces to Alive() / empty before clearing m_occupied so
        // concurrent scans and any subsequent occupier never observe a retired cooperator's state.
        //
        WritePublishedPinSlot(&pinSlot, 0, Epoch::Alive(), nullptr);
        wmSlot.m_watermark.store(Epoch::Alive(), std::memory_order_release);
        wmSlot.m_occupied.store(false, std::memory_order_release);
    }

    Epoch PeekWatermark(uint32_t slotIndex) noexcept
    {
        if (slotIndex < kChunkSlots) [[likely]]
        {
            return m_root.m_watermarks[slotIndex].m_watermark.load(std::memory_order_relaxed);
        }
        uint32_t localIdx = 0;
        Chunk* chunk = LocateChunk(slotIndex, &localIdx);
        return chunk->m_watermarks[localIdx].m_watermark.load(std::memory_order_relaxed);
    }

    Epoch ScanMinOnce(uint32_t* blockerSlotOut) noexcept
    {
        Epoch safe = Epoch::Alive();
        uint32_t blocker = UINT32_MAX;
        uint32_t const bound = m_activeBound.load(std::memory_order_acquire);
        Chunk* chunk = &m_root;
        uint32_t base = 0;

        while (base < bound && chunk != nullptr)
        {
            uint32_t const limit = (bound - base < kChunkSlots) ? (bound - base) : kChunkSlots;
            for (uint32_t i = 0; i < limit; ++i)
            {
                Epoch const w = chunk->m_watermarks[i].m_watermark.load(std::memory_order_acquire);
                if (w < safe)
                {
                    safe = w;
                    blocker = base + i;
                }
            }
            base += kChunkSlots;
            if (base < bound) [[unlikely]]
            {
                chunk = chunk->m_next.load(std::memory_order_acquire);
            }
        }

        if (blockerSlotOut)
        {
            *blockerSlotOut = blocker;
        }
        return safe;
    }

    Epoch ScanMin(uint32_t* blockerSlotOut) noexcept
    {
        uint64_t h1 = s_derivedHandoff.m_gen.load(std::memory_order_acquire);

        for (uint32_t pass = 0; pass < kMaxHandoffPasses; ++pass)
        {
            uint32_t passBlocker = UINT32_MAX;
            Epoch const passSafe = ScanMinOnce(&passBlocker);

            // The acquire fence prevents any slot load in this pass from floating past h2, while
            // loading h2 with memory_order_acquire synchronizes-with PinDerived()'s acq_rel RMW so
            // any subsequent retry pass is ordered after the derived pin publication that produced
            // generation h2 on weak-memory architectures (AArch64).
            //
            std::atomic_thread_fence(std::memory_order_acquire);
            uint64_t const h2 = s_derivedHandoff.m_gen.load(std::memory_order_acquire);
            if (h1 == h2) [[likely]]
            {
                if (blockerSlotOut)
                {
                    *blockerSlotOut = passBlocker;
                }
                return passSafe;
            }
            h1 = h2;
        }

        // All bounded passes witnessed concurrent PinDerived handoffs: return the unconditional
        // domain floor so no continuously held pin can be reclaimed across torn passes.
        //
        if (blockerSlotOut)
        {
            *blockerSlotOut = UINT32_MAX;
        }
        return Epoch{1};
    }

    // Read a single PublishedPinSlot consistently under its seqlock. If the owning OS thread is
    // preempted mid-write (m_seq remains odd across kMaxSeqlockSpins pauses), falls back
    // unconditionally to Epoch{1} so the turn conservatively protects every valid epoch without
    // spinning unboundedly or trusting a multi-Manager watermark.
    //
    static void ReadOnePinSlot(
        PublishedPinSlot const& pinSlot,
        Epoch* scratch,
        uint32_t* countOut,
        Epoch* truncatedOut) noexcept
    {
        for (uint32_t spin = 0; spin < kMaxSeqlockSpins; ++spin)
        {
            uint64_t const s1 = pinSlot.m_seq.load(std::memory_order_acquire);
            if ((s1 & 1u) != 0u) [[unlikely]]
            {
                SpinPause();
                continue;
            }

            uint32_t count = pinSlot.m_count.load(std::memory_order_relaxed);
            if (count > PublishedPinSlot::kCapacity) [[unlikely]]
            {
                count = PublishedPinSlot::kCapacity;
            }
            Epoch const trunc = pinSlot.m_truncatedFrom.load(std::memory_order_relaxed);
            for (uint32_t k = 0; k < count; ++k)
            {
                scratch[k] = pinSlot.m_epochs[k].load(std::memory_order_relaxed);
            }

            std::atomic_thread_fence(std::memory_order_acquire);
            uint64_t const s2 = pinSlot.m_seq.load(std::memory_order_relaxed);
            if (s1 == s2) [[likely]]
            {
                *countOut = count;
                *truncatedOut = trunc;
                return;
            }
            SpinPause();
        }

        *countOut = 0;
        *truncatedOut = Epoch{1};
    }

    template<typename PushFn, typename TruncFn>
    void ScanPinSetsOnce(PushFn&& pushEpoch, TruncFn&& noteTruncated)
    {
        uint32_t const bound = m_activeBound.load(std::memory_order_acquire);
        Chunk* chunk = &m_root;
        uint32_t base = 0;
        Epoch scratch[PublishedPinSlot::kCapacity];

        while (base < bound && chunk != nullptr)
        {
            uint32_t const limit = (bound - base < kChunkSlots) ? (bound - base) : kChunkSlots;
            for (uint32_t i = 0; i < limit; ++i)
            {
                uint32_t count = 0;
                Epoch trunc = Epoch::Alive();
                ReadOnePinSlot(chunk->m_pinSets[i], scratch, &count, &trunc);
                for (uint32_t k = 0; k < count; ++k)
                {
                    pushEpoch(scratch[k]);
                }
                if (!trunc.IsAlive()) [[unlikely]]
                {
                    noteTruncated(trunc);
                }
            }
            base += kChunkSlots;
            if (base < bound) [[unlikely]]
            {
                chunk = chunk->m_next.load(std::memory_order_acquire);
            }
        }
    }
};

EpochSlotTable s_epochSlotTable;

} // end anonymous namespace

void AcquireEpochSlots(
    Epoch initialWatermark,
    PublishedPinSlot const& initialPins,
    uint32_t* slotIndexOut,
    std::atomic<Epoch>** watermarkSlotOut,
    PublishedPinSlot** pinSlotOut)
{
    s_epochSlotTable.Acquire(
        initialWatermark, initialPins, slotIndexOut, watermarkSlotOut, pinSlotOut);
}

void ReleaseEpochSlots(uint32_t slotIndex) noexcept
{
    s_epochSlotTable.Release(slotIndex);
}

void CopyPublishedPinSlotLocal(PublishedPinSlot& dst, PublishedPinSlot const& src) noexcept
{
    uint32_t const count = src.m_count.load(std::memory_order_relaxed);
    Epoch const trunc = src.m_truncatedFrom.load(std::memory_order_relaxed);
    Epoch buf[PublishedPinSlot::kCapacity];
    for (uint32_t i = 0; i < count; ++i)
    {
        buf[i] = src.m_epochs[i].load(std::memory_order_relaxed);
    }
    WritePublishedPinSlot(&dst, count, trunc, buf);
}

} // end namespace detail

Manager* GetManager()
{
    return t_manager;
}

void SetManager(Manager* mgr)
{
    t_manager = mgr;
}

bool Manager::IsCurrentThreadManager() const
{
    return t_manager == this
        && Cooperator::thread_cooperator == m_cooperator;
}

// ---- DistinctPinCache ----

bool DistinctPinCache::InsertInterior(Epoch epoch) noexcept
{
    Entry* const begin = m_entries;
    Entry* const end = m_entries + m_count;
    Entry* const it = std::lower_bound(
        begin, end, epoch,
        [](Entry const& a, Epoch b) { return a.epoch < b; });

    uint32_t const idx = static_cast<uint32_t>(it - begin);
    if (idx < m_count && m_entries[idx].epoch == epoch)
    {
        ++m_entries[idx].refcount;
        return false;
    }

    if (m_count < kCapacity) [[likely]]
    {
        for (uint32_t k = m_count; k > idx; --k)
        {
            m_entries[k] = m_entries[k - 1];
        }
        m_entries[idx] = Entry{epoch, 1};
        ++m_count;
        return idx < kPublishCapacity ||
               (m_count == (kPublishCapacity + 1) && m_uncachedPins == 0);
    }

    Entry const evicted = m_entries[kCapacity - 1];
    m_ceiling = evicted.epoch;
    m_uncachedPins += evicted.refcount;
    for (uint32_t k = kCapacity - 1; k > idx; --k)
    {
        m_entries[k] = m_entries[k - 1];
    }
    m_entries[idx] = Entry{epoch, 1};
    return idx < kPublishCapacity;
}

bool DistinctPinCache::RemoveInterior(Epoch epoch, bool* needsRefillOut) noexcept
{
    Entry* const begin = m_entries;
    Entry* const end = m_entries + m_count;
    Entry* const it = std::lower_bound(
        begin, end, epoch,
        [](Entry const& a, Epoch b) { return a.epoch < b; });

    uint32_t const idx = static_cast<uint32_t>(it - begin);
    assert(idx < m_count && m_entries[idx].epoch == epoch);
    if (idx >= m_count || m_entries[idx].epoch != epoch) [[unlikely]]
    {
        return false;
    }

    if (--m_entries[idx].refcount > 0)
    {
        return false;
    }

    uint32_t const prevCount = m_count;
    --m_count;
    for (uint32_t k = idx; k < m_count; ++k)
    {
        m_entries[k] = m_entries[k + 1];
    }

    if (m_count < kPublishCapacity && m_uncachedPins > 0) [[unlikely]]
    {
        *needsRefillOut = true;
        return true;
    }

    return idx < kPublishCapacity ||
           (prevCount == (kPublishCapacity + 1) && m_uncachedPins == 0);
}

// ---- ApplicationPinHeap ----

ApplicationPinNode* ApplicationPinHeap::MergePairs(ApplicationPinNode* first)
{
    if (!first)
    {
        return nullptr;
    }

    ApplicationPinNode* stack = nullptr;
    ApplicationPinNode* cur = first;
    while (cur)
    {
        ApplicationPinNode* a = cur;
        ApplicationPinNode* b = a->m_appNext;
        if (b)
        {
            cur = b->m_appNext;
            a->m_appNext = a->m_appPrev = nullptr;
            b->m_appNext = b->m_appPrev = nullptr;
            ApplicationPinNode* merged = Meld(a, b);
            merged->m_appNext = stack;
            stack = merged;
        }
        else
        {
            cur = nullptr;
            a->m_appPrev = nullptr;
            a->m_appNext = stack;
            stack = a;
        }
    }

    ApplicationPinNode* result = nullptr;
    while (stack)
    {
        ApplicationPinNode* next = stack->m_appNext;
        stack->m_appNext = nullptr;
        stack->m_appPrev = nullptr;
        result = Meld(result, stack);
        stack = next;
    }
    return result;
}

void ApplicationPinHeap::RemoveSlow(ApplicationPinNode* node)
{
    assert(node != nullptr && node->ApplicationLinked());
#ifndef NDEBUG
    node->m_appLinked = false;
#endif
    node->StoreApplication(Epoch::Unpinned());
    assert(m_count > 0);
    --m_count;

    if (node == m_root)
    {
        m_root = MergePairs(node->m_appChild);
        if (m_root)
        {
            m_root->m_appPrev = nullptr;
        }
    }
    else
    {
        if (node->m_appPrev->m_appChild == node)
        {
            node->m_appPrev->m_appChild = node->m_appNext;
        }
        else
        {
            node->m_appPrev->m_appNext = node->m_appNext;
        }
        if (node->m_appNext)
        {
            node->m_appNext->m_appPrev = node->m_appPrev;
        }

        ApplicationPinNode* sub = MergePairs(node->m_appChild);
        if (sub)
        {
            sub->m_appPrev = nullptr;
        }
        m_root = Meld(m_root, sub);
        if (m_root)
        {
            m_root->m_appPrev = nullptr;
        }
    }

#ifndef NDEBUG
    node->m_appChild = nullptr;
    node->m_appNext = nullptr;
    node->m_appPrev = nullptr;
#endif
}

void ApplicationPinHeap::IncreaseKeySlow(ApplicationPinNode* node, Epoch newer)
{
    assert(node != nullptr && node->ApplicationLinked());
    assert(node->m_appChild != nullptr);
    assert(newer > node->application);

    ApplicationPinNode* children = node->m_appChild;
    node->m_appChild = nullptr;

    if (node == m_root)
    {
        node->StoreApplication(newer);
        ApplicationPinNode* sub = MergePairs(children);
        sub->m_appPrev = nullptr;
        m_root = Meld(node, sub);
        m_root->m_appPrev = nullptr;
        return;
    }

    if (node->m_appPrev->m_appChild == node)
    {
        node->m_appPrev->m_appChild = node->m_appNext;
    }
    else
    {
        node->m_appPrev->m_appNext = node->m_appNext;
    }
    if (node->m_appNext)
    {
        node->m_appNext->m_appPrev = node->m_appPrev;
    }

    node->m_appNext = nullptr;
    node->m_appPrev = nullptr;
    node->StoreApplication(newer);

    ApplicationPinNode* sub = MergePairs(children);
    sub->m_appPrev = nullptr;
    ApplicationPinNode* combined = Meld(node, sub);
    combined->m_appPrev = nullptr;
    m_root = Meld(m_root, combined);
    m_root->m_appPrev = nullptr;
}

bool ApplicationPinHeap::Validate() const
{
    if (!m_root)
    {
        return m_count == 0;
    }
    if (m_root->m_appPrev != nullptr || m_root->m_appNext != nullptr)
    {
        return false;
    }

    size_t seen = 0;
    ApplicationPinNode const* cur = m_root;
    bool descending = true;

    while (true)
    {
        if (descending)
        {
            if (!cur->ApplicationLinked())
            {
                return false;
            }
            if (++seen > m_count)
            {
                return false;
            }

            ApplicationPinNode const* prev = cur;
            for (ApplicationPinNode const* c = cur->m_appChild; c; c = c->m_appNext)
            {
                if (c->m_appPrev != prev || c->application < cur->application)
                {
                    return false;
                }
                prev = c;
            }

            if (cur->m_appChild)
            {
                cur = cur->m_appChild;
                continue;
            }
            if (cur->m_appNext)
            {
                cur = cur->m_appNext;
                continue;
            }
            descending = false;
        }
        else
        {
            while (cur != m_root)
            {
                ApplicationPinNode const* prev = cur->m_appPrev;
                bool const leftmost = (prev->m_appChild == cur);
                cur = prev;
                if (leftmost && cur->m_appNext)
                {
                    cur = cur->m_appNext;
                    descending = true;
                    break;
                }
            }
            if (!descending)
            {
                break;
            }
        }
    }

    return seen == m_count;
}

void Manager::RefillCooperatorDistinctPins(Cooperator* co) noexcept
{
    co->m_distinctApplicationPins.Clear();
    co->m_applicationPins.ForEachEpoch([co](Epoch e)
    {
        (void)co->m_distinctApplicationPins.Insert(e);
    });
    for (Manager* mgr = co->m_epochManagersHead; mgr != nullptr; mgr = mgr->m_nextManager)
    {
        mgr->m_managedPins.ForEachEpoch([co](Epoch e)
        {
            (void)co->m_distinctApplicationPins.Insert(e);
        });
    }
}

void Manager::PublishCooperatorPinSet(Cooperator* co) noexcept
{
    auto* slot = co->m_publishedPinSlot.load(std::memory_order_relaxed);
    detail::PublishDistinctCacheToSlot(slot, co->m_distinctApplicationPins);
    co->m_publishedPinsStale = false;
}

// ---- Cross-cooperator application-pin snapshot ----

void Manager::SnapshotAllApplicationPinsImpl(PinSet& out, Cooperator const* explicitCoop)
{
    out.Clear();

    // EBR / interval-GC snapshot handshake: ordered after the reclaimer's floor publication (or
    // physical unlink) and paired with every reader's post-pin / post-AdvancePin seq_cst fence so
    // the store-buffering outcome (reader misses floor / sees pre-unlink pointer while this scan
    // misses the reader's pin) is forbidden.
    //
    std::atomic_thread_fence(std::memory_order_seq_cst);

    uint64_t h1 = detail::s_derivedHandoff.m_gen.load(std::memory_order_acquire);

    auto readUnlaunched = [&](Cooperator const* co)
    {
        if (co && co->m_epochWatermarkSlotIdx == UINT32_MAX) [[unlikely]]
        {
            Epoch scratch[detail::PublishedPinSlot::kCapacity];
            uint32_t count = 0;
            Epoch trunc = Epoch::Alive();
            detail::EpochSlotTable::ReadOnePinSlot(
                co->m_localPublishedPins, scratch, &count, &trunc);
            for (uint32_t k = 0; k < count; ++k)
            {
                out.PushRaw(scratch[k]);
            }
            if (!trunc.IsAlive())
            {
                out.NoteTruncatedFrom(trunc);
            }
        }
    };

    auto scanOnce = [&]()
    {
        detail::s_epochSlotTable.ScanPinSetsOnce(
            [&](Epoch e) { out.PushRaw(e); },
            [&](Epoch trunc) { out.NoteTruncatedFrom(trunc); });

        Cooperator const* const tlsCoop = Cooperator::thread_cooperator;
        readUnlaunched(tlsCoop);
        if (explicitCoop != nullptr && explicitCoop != tlsCoop)
        {
            readUnlaunched(explicitCoop);
        }
    };

    for (uint32_t pass = 0; pass < detail::EpochSlotTable::kMaxHandoffPasses; ++pass)
    {
        out.Clear();
        scanOnce();

        // The acquire fence orders all slot reads in this pass before h2; loading h2 with
        // memory_order_acquire orders any retry pass after the PinDerived() publication that
        // bumped m_gen on weak-memory hardware (AArch64).
        //
        std::atomic_thread_fence(std::memory_order_acquire);
        uint64_t const h2 = detail::s_derivedHandoff.m_gen.load(std::memory_order_acquire);
        if (h1 == h2) [[likely]]
        {
            out.FinalizeSortedUnique();
            return;
        }
        h1 = h2;
    }

    // All bounded passes witnessed concurrent PinDerived handoffs: conservatively cover [1, inf)
    // for this turn so no continuously held derived pin can slip between torn passes.
    //
    out.Clear();
    out.NoteTruncatedFrom(Epoch{1});
    out.FinalizeSortedUnique();
}

void SnapshotAllApplicationPins(PinSet& out)
{
    Manager::SnapshotAllApplicationPinsImpl(out, nullptr);
}

PinSet SnapshotAllApplicationPins()
{
    PinSet result;
    SnapshotAllApplicationPins(result);
    return result;
}

// ---- Manager ----

void Manager::LinkToCooperator() noexcept
{
    m_prevManager = nullptr;
    m_nextManager = m_cooperator->m_epochManagersHead;
    if (m_cooperator->m_epochManagersHead)
    {
        m_cooperator->m_epochManagersHead->m_prevManager = this;
    }
    m_cooperator->m_epochManagersHead = this;
}

void Manager::UnlinkFromCooperator() noexcept
{
    if (m_prevManager)
    {
        m_prevManager->m_nextManager = m_nextManager;
    }
    else
    {
        m_cooperator->m_epochManagersHead = m_nextManager;
    }
    if (m_nextManager)
    {
        m_nextManager->m_prevManager = m_prevManager;
    }
    m_prevManager = nullptr;
    m_nextManager = nullptr;
}

Manager::Manager()
: m_cooperator(Cooperator::thread_cooperator)
{
    assert(m_cooperator != nullptr &&
        "epoch::Manager created outside a cooperator thread; call from a bootstrap task");
    LinkToCooperator();
}

Manager::Manager(Cooperator* co)
: m_cooperator(co)
{
    assert(co != nullptr);
    LinkToCooperator();
}

Manager::~Manager()
{
    assert(m_managedPins.Empty() &&
           "epoch::Manager destroyed with live managed application pins");
    UnlinkFromCooperator();

    m_cooperator->m_epochExact = Epoch::Unpinned();

    // Reset published watermarks (cooperator, table slot, and external) so SafeEpoch() does not
    // block on a dead manager.
    //
    Store(Epoch::Alive());
}

void Manager::SetExternalWatermark(std::atomic<Epoch>* wm)
{
    m_externalWatermark = wm;
    m_cooperator->m_epochExact = Epoch::Unpinned();
}

bool Manager::IsOwnManager() const
{
    return this == &m_cooperator->m_epochMgr;
}

Epoch Manager::ComputeSafeWatermark() const noexcept
{
    if (m_cooperator->m_activeTraversalPins > 0)
    {
        return Epoch{1};
    }
    Epoch const ctxMin = m_cooperator->m_applicationPins.MinEpoch();
    Epoch const mgdMin = m_managedPins.MinEpoch();
    return ctxMin < mgdMin ? ctxMin : mgdMin;
}

void Manager::PublishWatermark()
{
    if (m_cooperator->m_publishedPinsStale) [[unlikely]]
    {
        PublishCooperatorPinSet(m_cooperator);
    }

    Epoch const safe = ComputeSafeWatermark();
    m_cooperator->m_epochExact = IsOwnManager() ? safe : Epoch::Unpinned();
    Store(safe);
}

void Manager::Store(Epoch value)
{
    m_cooperator->m_epochWatermarkSlot.load(std::memory_order_relaxed)->store(
        value, std::memory_order_release);

    if (m_externalWatermark) [[unlikely]]
    {
        m_externalWatermark->store(value, std::memory_order_release);
    }
}

Epoch Manager::Advance()
{
    m_current = m_current.Next();
    COOP_PERF_INC(Cooperator::thread_cooperator->GetPerfCounters(),
        perf::Counter::EpochAdvance);
    return m_current;
}

Epoch Manager::Enter()
{
    assert(t_manager == this && "epoch::Manager not set for this cooperator; was bootstrap skipped?");
    return Enter(Self());
}

Epoch Manager::Enter(Context* ctx)
{
    assert(ctx != nullptr && "epoch::Manager::Enter requires a non-null context");
    assert(ctx->m_epochState.traversal.IsUnpinned()
           && "traversal epoch already pinned; nested Guard/Enter is not allowed");
    ctx->m_epochState.traversal = Epoch{1};
    if (++m_cooperator->m_activeTraversalPins > 1)
    {
        m_cooperator->m_epochExact = Epoch::Unpinned();
    }
    Store(Epoch{1});
    std::atomic_thread_fence(std::memory_order_seq_cst);
    return ctx->m_epochState.traversal;
}

void Manager::Exit()
{
    assert(t_manager == this && "epoch::Manager not set for this cooperator; was bootstrap skipped?");
    Exit(Self());
}

void Manager::Exit(Context* ctx)
{
    assert(ctx != nullptr && "epoch::Manager::Exit requires a non-null context");
    assert(!ctx->m_epochState.traversal.IsUnpinned()
           && "traversal epoch already unpinned; mismatched Exit/Guard lifetime");
    ctx->m_epochState.traversal = Epoch::Unpinned();
    assert(m_cooperator->m_activeTraversalPins > 0);
    if (--m_cooperator->m_activeTraversalPins > 0)
    {
        m_cooperator->m_epochExact = IsOwnManager() ? Epoch{1} : Epoch::Unpinned();
        Store(Epoch{1});
        return;
    }

    Epoch const exact = m_cooperator->m_epochExact;
    if (exact > Epoch{1} && IsOwnManager() && !m_cooperator->m_publishedPinsStale) [[likely]]
    {
        Store(exact);
        return;
    }
    PublishWatermark();
}

PinToken Manager::Token() const noexcept
{
    assert(t_manager == this && "epoch::Manager not set for this cooperator; was bootstrap skipped?");
    return Token(Self());
}

PinToken Manager::Token(Context const* ctx) const noexcept
{
    assert(ctx != nullptr && "epoch::Manager::Token requires a non-null context");
    assert(!ctx->m_epochState.application.IsUnpinned()
           && "cannot take PinToken from an unpinned context");
    return PinToken(&ctx->m_epochState, ctx->m_epochState.application);
}

bool Manager::PinContextImpl(Context* ctx, Epoch epoch, bool isDerived)
{
    assert(ctx != nullptr && "epoch::Manager::Pin requires a non-null context");
    assert(!epoch.IsUnpinned() && !epoch.IsAlive() && "pin epoch must be in (Unpinned, Alive)");
    if (epoch.IsUnpinned() || epoch.IsAlive()) [[unlikely]]
    {
        return false;
    }
    assert(ctx->m_epochState.application.IsUnpinned()
           && "application epoch already pinned; missing Unpin before Pin");

    if (!isDerived && m_pinFloor != nullptr && epoch < m_pinFloor->Load()) [[unlikely]]
    {
        return false;
    }

    m_cooperator->m_applicationPins.Insert(&ctx->m_epochState, epoch);
    bool const publishedChanged = m_cooperator->m_distinctApplicationPins.Insert(epoch);

    Epoch const safe = ComputeSafeWatermark();
    m_cooperator->m_epochExact = IsOwnManager() ? safe : Epoch::Unpinned();
    Store(safe);

    if (publishedChanged || m_cooperator->m_publishedPinsStale)
    {
        PublishCooperatorPinSet(m_cooperator);
    }

    if (isDerived) [[unlikely]]
    {
        detail::s_derivedHandoff.m_gen.fetch_add(1, std::memory_order_acq_rel);
    }

    std::atomic_thread_fence(std::memory_order_seq_cst);

    // Post-fence admission check: pairs with the reclaimer's `floor.Publish(F) -> seq_cst ->
    // SnapshotAllApplicationPins()` sequence so either the reclaimer observed `epoch` or this load
    // observes `F > epoch` and rolls back the candidate pin before returning false.
    //
    if (!isDerived && m_pinFloor != nullptr && epoch < m_pinFloor->Load()) [[unlikely]]
    {
        Unpin(ctx);
        return false;
    }

    COOP_PERF_INC(m_cooperator->GetPerfCounters(),
        perf::Counter::EpochPin);
    return true;
}

void Manager::Pin(Epoch epoch)
{
    assert(t_manager == this && "epoch::Manager not set for this cooperator; was bootstrap skipped?");
    Pin(Self(), epoch);
}

void Manager::Pin(Context* ctx, Epoch epoch)
{
    bool const admitted = PinContextImpl(ctx, epoch, /*isDerived=*/false);
    assert(admitted
           && "fresh Pin(epoch) is below active PinFloor; use TryPin() or PinDerived(parentToken, epoch)");
    (void)admitted;
}

bool Manager::TryPin(Epoch epoch)
{
    assert(t_manager == this && "epoch::Manager not set for this cooperator; was bootstrap skipped?");
    return PinContextImpl(Self(), epoch, /*isDerived=*/false);
}

bool Manager::TryPin(Context* ctx, Epoch epoch)
{
    return PinContextImpl(ctx, epoch, /*isDerived=*/false);
}

void Manager::PinDerived(PinToken parent, Epoch epoch)
{
    assert(t_manager == this && "epoch::Manager not set for this cooperator; was bootstrap skipped?");
    PinDerived(Self(), parent, epoch);
}

void Manager::PinDerived(Context* ctx, PinToken parent, Epoch epoch)
{
    assert(parent.ParentStillHolds(epoch)
           && "PinDerived requires a live parent PinToken still holding the exact derived epoch");
    bool const admitted = PinContextImpl(ctx, epoch, /*isDerived=*/true);
    assert(admitted && "PinDerived epoch must be in (Unpinned, Alive)");
    (void)admitted;
}

bool Manager::AdvanceContextImpl(Context* ctx, Epoch newer)
{
    assert(ctx != nullptr && "epoch::Manager::AdvancePin requires a non-null context");
    Epoch const old = ctx->m_epochState.application;
    assert(!old.IsUnpinned()
           && "application epoch is not pinned; call Pin before AdvancePin");
    assert(!newer.IsAlive() && "cannot advance pin to Epoch::Alive()");
    assert(newer >= old && "AdvancePin requires newer >= current pinned epoch");
    if (old.IsUnpinned() || newer.IsAlive() || newer < old) [[unlikely]]
    {
        return false;
    }

    if (m_pinFloor == nullptr)
    {
        // Classic-EBR path (no bound interval-GC PinFloor): preserve fence-free monotonic advance.
        //
        if (newer == old)
        {
            return true;
        }
        m_cooperator->m_applicationPins.IncreaseKey(&ctx->m_epochState, newer);
        bool needsRefill = false;
        bool changed = m_cooperator->m_distinctApplicationPins.Remove(old, &needsRefill);
        if (needsRefill) [[unlikely]]
        {
            // IncreaseKey already placed `newer` in m_applicationPins, so refill already includes it.
            //
            RefillCooperatorDistinctPins(m_cooperator);
            changed = true;
        }
        else if (m_cooperator->m_distinctApplicationPins.Insert(newer))
        {
            changed = true;
        }
        if (changed || m_cooperator->m_publishedPinsStale)
        {
            PublishCooperatorPinSet(m_cooperator);
        }
        PublishWatermark();
        COOP_PERF_INC(m_cooperator->GetPerfCounters(),
            perf::Counter::EpochPin);
        return true;
    }

    // Interval-GC path (PinFloor bound): stage `newer` alongside `old` first so `old` remains
    // continuously published if post-fence floor admission rejects `newer`.
    //
    if (newer < m_pinFloor->Load()) [[unlikely]]
    {
        return false;
    }
    if (newer == old)
    {
        return true;
    }

    bool const stageChanged = m_cooperator->m_distinctApplicationPins.Insert(newer);
    if (stageChanged || m_cooperator->m_publishedPinsStale)
    {
        PublishCooperatorPinSet(m_cooperator);
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);

    if (newer < m_pinFloor->Load()) [[unlikely]]
    {
        bool needsRefill = false;
        bool rbChanged = m_cooperator->m_distinctApplicationPins.Remove(newer, &needsRefill);
        if (needsRefill) [[unlikely]]
        {
            RefillCooperatorDistinctPins(m_cooperator);
            rbChanged = true;
        }
        if (rbChanged || m_cooperator->m_publishedPinsStale)
        {
            PublishCooperatorPinSet(m_cooperator);
        }
        return false;
    }

    m_cooperator->m_applicationPins.IncreaseKey(&ctx->m_epochState, newer);
    bool needsRefill = false;
    bool commitChanged = m_cooperator->m_distinctApplicationPins.Remove(old, &needsRefill);
    if (needsRefill) [[unlikely]]
    {
        RefillCooperatorDistinctPins(m_cooperator);
        commitChanged = true;
    }
    if (commitChanged || m_cooperator->m_publishedPinsStale)
    {
        PublishCooperatorPinSet(m_cooperator);
    }
    PublishWatermark();
    COOP_PERF_INC(m_cooperator->GetPerfCounters(),
        perf::Counter::EpochPin);
    return true;
}

void Manager::AdvancePin(Epoch newer)
{
    assert(t_manager == this && "epoch::Manager not set for this cooperator; was bootstrap skipped?");
    AdvancePin(Self(), newer);
}

void Manager::AdvancePin(Context* ctx, Epoch newer)
{
    bool const admitted = AdvanceContextImpl(ctx, newer);
    assert(admitted && "AdvancePin target epoch is below active PinFloor; use TryAdvancePin()");
    (void)admitted;
}

bool Manager::TryAdvancePin(Epoch newer)
{
    assert(t_manager == this && "epoch::Manager not set for this cooperator; was bootstrap skipped?");
    return AdvanceContextImpl(Self(), newer);
}

bool Manager::TryAdvancePin(Context* ctx, Epoch newer)
{
    return AdvanceContextImpl(ctx, newer);
}

void Manager::Unpin()
{
    assert(t_manager == this && "epoch::Manager not set for this cooperator; was bootstrap skipped?");
    Unpin(Self());
}

void Manager::Unpin(Context* ctx)
{
    assert(ctx != nullptr && "epoch::Manager::Unpin requires a non-null context");
    Epoch const old = ctx->m_epochState.application;
    assert(!old.IsUnpinned()
           && "application epoch already unpinned; mismatched Unpin");

    m_cooperator->m_applicationPins.Remove(&ctx->m_epochState);
    bool needsRefill = false;
    bool changed = m_cooperator->m_distinctApplicationPins.Remove(old, &needsRefill);
    if (needsRefill) [[unlikely]]
    {
        RefillCooperatorDistinctPins(m_cooperator);
        changed = true;
    }

    if (changed || m_cooperator->m_publishedPinsStale)
    {
        PublishCooperatorPinSet(m_cooperator);
    }
    PublishWatermark();
    COOP_PERF_INC(m_cooperator->GetPerfCounters(),
        perf::Counter::EpochUnpin);
}

void Manager::TryUnpin()
{
    assert(t_manager == this && "epoch::Manager not set for this cooperator; was bootstrap skipped?");
    Context* ctx = Self();
    if (!ctx || ctx->m_epochState.application.IsUnpinned())
        return;
    Unpin(ctx);
}

bool Manager::PinManagedImpl(ManagedPin& pin, Epoch epoch, bool isDerived)
{
    assert(t_manager == this && "epoch::Manager not set for this cooperator; was bootstrap skipped?");
    assert(!epoch.IsUnpinned() && !epoch.IsAlive() && "pin epoch must be in (Unpinned, Alive)");
    if (epoch.IsUnpinned() || epoch.IsAlive()) [[unlikely]]
    {
        return false;
    }
    assert(pin.m_owner == nullptr && "managed application epoch already pinned");

    if (!isDerived && m_pinFloor != nullptr && epoch < m_pinFloor->Load()) [[unlikely]]
    {
        return false;
    }

    pin.m_owner = this;
    m_managedPins.Insert(&pin, epoch);
    bool const publishedChanged = m_cooperator->m_distinctApplicationPins.Insert(epoch);

    Epoch const safe = ComputeSafeWatermark();
    m_cooperator->m_epochExact = IsOwnManager() ? safe : Epoch::Unpinned();
    Store(safe);

    if (publishedChanged || m_cooperator->m_publishedPinsStale)
    {
        PublishCooperatorPinSet(m_cooperator);
    }

    if (isDerived) [[unlikely]]
    {
        detail::s_derivedHandoff.m_gen.fetch_add(1, std::memory_order_acq_rel);
    }

    std::atomic_thread_fence(std::memory_order_seq_cst);

    if (!isDerived && m_pinFloor != nullptr && epoch < m_pinFloor->Load()) [[unlikely]]
    {
        Unpin(pin);
        return false;
    }

    COOP_PERF_INC(Cooperator::thread_cooperator->GetPerfCounters(),
        perf::Counter::EpochPin);
    return true;
}

void Manager::Pin(ManagedPin& pin, Epoch epoch)
{
    bool const admitted = PinManagedImpl(pin, epoch, /*isDerived=*/false);
    assert(admitted
           && "fresh Pin(ManagedPin, epoch) is below active PinFloor; use TryPin() or PinDerived()");
    (void)admitted;
}

bool Manager::TryPin(ManagedPin& pin, Epoch epoch)
{
    return PinManagedImpl(pin, epoch, /*isDerived=*/false);
}

void Manager::PinDerived(ManagedPin& pin, PinToken parent, Epoch epoch)
{
    assert(parent.ParentStillHolds(epoch)
           && "PinDerived requires a live parent PinToken still holding the exact derived epoch");
    bool const admitted = PinManagedImpl(pin, epoch, /*isDerived=*/true);
    assert(admitted && "PinDerived epoch must be in (Unpinned, Alive)");
    (void)admitted;
}

bool Manager::AdvanceManagedImpl(ManagedPin& pin, Epoch newer)
{
    assert(t_manager == this && "epoch::Manager not set for this cooperator; was bootstrap skipped?");
    assert(pin.m_owner == this && "managed pin belongs to another manager or is unpinned");
    Epoch const old = pin.application;
    assert(!newer.IsAlive() && "cannot advance pin to Epoch::Alive()");
    assert(newer >= old && "AdvancePin requires newer >= current pinned epoch");
    if (pin.m_owner != this || old.IsUnpinned() || newer.IsAlive() || newer < old) [[unlikely]]
    {
        return false;
    }

    if (m_pinFloor == nullptr)
    {
        if (newer == old)
        {
            return true;
        }
        m_managedPins.IncreaseKey(&pin, newer);
        bool needsRefill = false;
        bool changed = m_cooperator->m_distinctApplicationPins.Remove(old, &needsRefill);
        if (needsRefill) [[unlikely]]
        {
            RefillCooperatorDistinctPins(m_cooperator);
            changed = true;
        }
        else if (m_cooperator->m_distinctApplicationPins.Insert(newer))
        {
            changed = true;
        }
        if (changed || m_cooperator->m_publishedPinsStale)
        {
            PublishCooperatorPinSet(m_cooperator);
        }
        PublishWatermark();
        COOP_PERF_INC(Cooperator::thread_cooperator->GetPerfCounters(),
            perf::Counter::EpochPin);
        return true;
    }

    if (newer < m_pinFloor->Load()) [[unlikely]]
    {
        return false;
    }
    if (newer == old)
    {
        return true;
    }

    bool const stageChanged = m_cooperator->m_distinctApplicationPins.Insert(newer);
    if (stageChanged || m_cooperator->m_publishedPinsStale)
    {
        PublishCooperatorPinSet(m_cooperator);
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);

    if (newer < m_pinFloor->Load()) [[unlikely]]
    {
        bool needsRefill = false;
        bool rbChanged = m_cooperator->m_distinctApplicationPins.Remove(newer, &needsRefill);
        if (needsRefill) [[unlikely]]
        {
            RefillCooperatorDistinctPins(m_cooperator);
            rbChanged = true;
        }
        if (rbChanged || m_cooperator->m_publishedPinsStale)
        {
            PublishCooperatorPinSet(m_cooperator);
        }
        return false;
    }

    m_managedPins.IncreaseKey(&pin, newer);
    bool needsRefill = false;
    bool commitChanged = m_cooperator->m_distinctApplicationPins.Remove(old, &needsRefill);
    if (needsRefill) [[unlikely]]
    {
        RefillCooperatorDistinctPins(m_cooperator);
        commitChanged = true;
    }
    if (commitChanged || m_cooperator->m_publishedPinsStale)
    {
        PublishCooperatorPinSet(m_cooperator);
    }
    PublishWatermark();
    COOP_PERF_INC(Cooperator::thread_cooperator->GetPerfCounters(),
        perf::Counter::EpochPin);
    return true;
}

void Manager::AdvancePin(ManagedPin& pin, Epoch newer)
{
    bool const admitted = AdvanceManagedImpl(pin, newer);
    assert(admitted && "AdvancePin(ManagedPin) target epoch is below active PinFloor; use TryAdvancePin()");
    (void)admitted;
}

bool Manager::TryAdvancePin(ManagedPin& pin, Epoch newer)
{
    return AdvanceManagedImpl(pin, newer);
}

void Manager::Unpin(ManagedPin& pin)
{
    assert(t_manager == this && "epoch::Manager not set for this cooperator; was bootstrap skipped?");
    assert(pin.m_owner == this && "managed pin belongs to another manager or is unpinned");
    Epoch const old = pin.application;

    m_managedPins.Remove(&pin);
    pin.m_owner = nullptr;

    bool needsRefill = false;
    bool changed = m_cooperator->m_distinctApplicationPins.Remove(old, &needsRefill);
    if (needsRefill) [[unlikely]]
    {
        RefillCooperatorDistinctPins(m_cooperator);
        changed = true;
    }

    if (changed || m_cooperator->m_publishedPinsStale)
    {
        PublishCooperatorPinSet(m_cooperator);
    }
    PublishWatermark();
    COOP_PERF_INC(Cooperator::thread_cooperator->GetPerfCounters(),
        perf::Counter::EpochUnpin);
}

void Manager::Retire(RetireEntry* entry)
{
    assert(t_manager == this && "epoch::Manager not set for this cooperator; was bootstrap skipped?");
    entry->m_retiredAt = m_current;
    entry->m_next = nullptr;

    if (m_retireTail)
    {
        m_retireTail->m_next = entry;
    }
    else
    {
        m_retireHead = entry;
    }
    m_retireTail = entry;
    m_retireCount++;

    if (m_retireObserver)
        m_retireObserver(m_retireObserverArg);
}

Manager::PinSnapshot Manager::SnapshotPins()
{
    PinSnapshot snap{};
    snap.traversalPins = m_cooperator->m_activeTraversalPins;
    snap.oldestTraversal = snap.traversalPins > 0 ? Epoch{1} : Epoch::Alive();
    snap.applicationPins = m_cooperator->m_applicationPins.Count() + m_managedPins.Count();

    Epoch const ctxMin = m_cooperator->m_applicationPins.MinEpoch();
    Epoch const mgdMin = m_managedPins.MinEpoch();
    snap.oldestApplication = ctxMin < mgdMin ? ctxMin : mgdMin;

    return snap;
}

Epoch Manager::SafeEpoch()
{
    return SafeEpoch(nullptr);
}

Epoch Manager::SafeEpoch(uint32_t* blockerSlotOut)
{
    std::atomic_thread_fence(std::memory_order_seq_cst);

    Epoch safe = detail::s_epochSlotTable.ScanMin(blockerSlotOut);

    if (m_cooperator->m_epochWatermarkSlotIdx == UINT32_MAX) [[unlikely]]
    {
        Epoch const local = m_cooperator->GetEpochWatermark();
        if (local < safe)
        {
            safe = local;
            if (blockerSlotOut)
            {
                *blockerSlotOut = UINT32_MAX;
            }
        }
    }

    return safe;
}

void Manager::SnapshotAllApplicationPins(PinSet& out)
{
    SnapshotAllApplicationPinsImpl(out, m_cooperator);
}

PinSet Manager::SnapshotAllApplicationPins()
{
    PinSet result;
    SnapshotAllApplicationPinsImpl(result, m_cooperator);
    return result;
}

size_t Manager::Reclaim()
{
    if (!m_retireHead)
    {
        return 0;
    }

    Epoch const oldest = m_retireHead->m_retiredAt;
    if (m_cooperator->m_epochWatermarkSlot.load(std::memory_order_relaxed)->load(
            std::memory_order_relaxed) <= oldest)
    {
        return 0;
    }
    if (m_lastBlockerSlot != UINT32_MAX &&
        detail::s_epochSlotTable.PeekWatermark(m_lastBlockerSlot) <= oldest)
    {
        return 0;
    }

    uint32_t blocker = UINT32_MAX;
    Epoch const safe = SafeEpoch(&blocker);
    m_lastBlockerSlot = blocker;
    return Reclaim(safe);
}

size_t Manager::Reclaim(Epoch boundary)
{
    auto* batch = m_retireHead;
    auto* remaining = batch;
    RetireEntry* last = nullptr;
    size_t reclaimed = 0;
    while (remaining && remaining->m_retiredAt < boundary)
    {
        last = remaining;
        remaining = remaining->m_next;
        ++reclaimed;
    }
    if (!last) return 0;

    m_retireHead = remaining;
    if (!remaining) m_retireTail = nullptr;
    last->m_next = nullptr;
    m_retireCount -= reclaimed;

    size_t uninvoked = reclaimed;
    while (batch)
    {
        auto* next = batch->m_next;
        --uninvoked;
        try
        {
            batch->reclaim(batch);
        }
        catch (...)
        {
            if (next)
            {
                last->m_next = m_retireHead;
                m_retireHead = next;
                if (!m_retireTail) m_retireTail = last;
                m_retireCount += uninvoked;
            }
            throw;
        }
        batch = next;
    }
    return reclaimed;
}

} // end namespace epoch
} // end namespace coop
