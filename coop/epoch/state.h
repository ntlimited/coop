#pragma once

#include <algorithm>
#include <cassert>
#include <compare>
#include <cstddef>
#include <cstdint>

namespace coop
{
namespace epoch
{

struct Manager;
struct RetireEntry;
struct ApplicationPinHeap;
struct PinToken;

// Epoch: strongly-typed monotonic counter value. Wraps uint64_t to prevent accidental
// mixing with unrelated integers and to give sentinels readable names.
//
// Sentinels:
//   Epoch::Unpinned() — zero, used in State slots to mean "not currently pinned"
//   Epoch::Alive()    — UINT64_MAX, used in Node::m_deathTxn to mean "not yet deleted"
//
struct Epoch
{
    static constexpr Epoch Unpinned() { return Epoch{0}; }
    static constexpr Epoch Alive()    { return Epoch{UINT64_MAX}; }

    Epoch() = default;
    constexpr explicit Epoch(uint64_t v) : m_value(v) {}

    bool IsUnpinned() const { return m_value == 0; }
    bool IsAlive()    const { return m_value == UINT64_MAX; }

    uint64_t Value() const { return m_value; }

    Epoch Next() const { return Epoch{m_value + 1}; }

    auto operator<=>(Epoch const&) const = default;

private:
    friend struct Manager;
    friend struct RetireEntry;
    friend struct PinToken;
    friend struct ApplicationPinNode;
    uint64_t m_value{0};
};

// Intrusive pairing-heap node shared by Context application pins (epoch::State) and
// context-independent ManagedPin instances. Mutated on the owning cooperator thread only;
// debug builds read `application` atomically when validating cross-cooperator PinToken witnesses.
//
struct ApplicationPinNode
{
    Epoch application{Epoch::Unpinned()};

    ApplicationPinNode() = default;
    ApplicationPinNode(ApplicationPinNode const&) = delete;
    ApplicationPinNode& operator=(ApplicationPinNode const&) = delete;

    ~ApplicationPinNode()
    {
#ifndef NDEBUG
        assert(!m_appLinked && "epoch::ApplicationPinNode destroyed while linked in ApplicationPinHeap");
#endif
        assert(application.IsUnpinned()
               && "epoch::ApplicationPinNode destroyed while linked in ApplicationPinHeap");
    }

    bool ApplicationLinked() const
    {
#ifndef NDEBUG
        assert(m_appLinked == !application.IsUnpinned());
#endif
        return !application.IsUnpinned();
    }

private:
    friend struct ApplicationPinHeap;
    friend struct PinToken;

    void StoreApplication(Epoch value) noexcept
    {
#ifdef NDEBUG
        application = value;
#else
        __atomic_store_n(&application.m_value, value.Value(), __ATOMIC_RELEASE);
#endif
    }

    Epoch LoadApplicationDebug() const noexcept
    {
#ifdef NDEBUG
        return application;
#else
        return Epoch{__atomic_load_n(&application.m_value, __ATOMIC_ACQUIRE)};
#endif
    }

#ifdef NDEBUG
    // Left uninitialized at Context spawn so unpinned contexts pay zero setup writes beyond the
    // Epoch slot above; ApplicationPinHeap::Insert initializes all three links before any read.
    //
    ApplicationPinNode* m_appChild;
    ApplicationPinNode* m_appNext;
    ApplicationPinNode* m_appPrev;
#else
    ApplicationPinNode* m_appChild{nullptr};
    ApplicationPinNode* m_appNext{nullptr};
    ApplicationPinNode* m_appPrev{nullptr};
    bool                m_appLinked{false};
#endif
};

// Per-context epoch participation. Two pin slots with clear ownership:
//
//   traversal:   held during data structure access. Short-lived, managed by coop internals
//                (Guard). Pinned on entry to a traversal, unpinned on exit. Prevents
//                reclamation of nodes that an active traversal might be walking through.
//
//   application: inherited from ApplicationPinNode; held for transaction lifetime or similar
//                app-layer concerns. Long-lived, managed entirely by the application in a
//                single caller-defined numeric domain across cooperators. Coop never touches
//                this slot. Prevents reclamation of versions that a snapshot can still see.
//
// Epoch::Unpinned() means "not pinned." Active traversal pins are counted on the owning
// Cooperator (every active traversal pins Epoch{1}), and active application pins link this
// State intrusively into the Cooperator's ApplicationPinHeap so watermark publication and
// pin snapshots never scan unpinned contexts.
//
struct State : ApplicationPinNode
{
    Epoch traversal{Epoch::Unpinned()};
};

// Intrusive pairing heap of live application pins (Context::m_epochState or ManagedPin), keyed by
// ApplicationPinNode::application. Single-threaded: mutated and read only on the owning cooperator
// thread, so there are no atomics and no locks in release builds.
//
// Embedding the pairing-heap triple directly in ApplicationPinNode keeps Pin, Unpin,
// PublishWatermark, and SnapshotPins independent of total parked contexts and O(1) in active
// ManagedPin count for Insert and MinEpoch (amortized O(log K) for Remove).
//
struct ApplicationPinHeap
{
    bool Empty() const { return m_root == nullptr; }

    size_t Count() const { return m_count; }

    Epoch MinEpoch() const
    {
        return m_root ? m_root->application : Epoch::Alive();
    }

    void Insert(ApplicationPinNode* node, Epoch epoch)
    {
        assert(node != nullptr);
        assert(!node->ApplicationLinked());
        assert(!epoch.IsUnpinned());
        node->StoreApplication(epoch);
        node->m_appChild = nullptr;
        node->m_appNext = nullptr;
        node->m_appPrev = nullptr;
#ifndef NDEBUG
        node->m_appLinked = true;
#endif
        ++m_count;
        if (!m_root) [[likely]]
        {
            m_root = node;
            return;
        }
        m_root = Meld(m_root, node);
        m_root->m_appPrev = nullptr;
    }

    // Remove a node from the heap and reset node->application to Epoch::Unpinned().
    // Idempotent: a no-op if the node is not currently linked, so ~Context cleanup
    // paths remain unconditionally safe. Fast-paths the common sole-pin (K == 1) case inline.
    //
    void Remove(ApplicationPinNode* node)
    {
        if (!node || !node->ApplicationLinked()) [[unlikely]]
        {
            return;
        }
        if (node == m_root && !node->m_appChild) [[likely]]
        {
#ifndef NDEBUG
            node->m_appLinked = false;
            node->m_appNext = nullptr;
            node->m_appPrev = nullptr;
#endif
            node->StoreApplication(Epoch::Unpinned());
            m_root = nullptr;
            m_count = 0;
            return;
        }
        RemoveSlow(node);
    }

    // Monotonically raise an already-linked node's application pin key without unlinking on
    // the sole-pin or leaf fast path. Preserves min-heap order in O(1) when the node has no
    // children (parent <= old <= newer) and amortized O(log K) otherwise.
    //
    void IncreaseKey(ApplicationPinNode* node, Epoch newer)
    {
        assert(node != nullptr && node->ApplicationLinked());
        assert(newer >= node->application);
        if (!node->m_appChild) [[likely]]
        {
            node->StoreApplication(newer);
            return;
        }
        if (newer == node->application)
        {
            return;
        }
        IncreaseKeySlow(node, newer);
    }

    // Iterative, zero-allocation traversal of every linked node's epoch. Used only when refilling
    // DistinctPinCache after >64 distinct active epochs shrink back below the publish capacity.
    //
    template<typename Fn>
    void ForEachEpoch(Fn&& fn) const
    {
        if (!m_root)
        {
            return;
        }
        ApplicationPinNode const* cur = m_root;
        bool descending = true;
        while (true)
        {
            if (descending)
            {
                fn(cur->application);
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
    }

    // Heap-order, back-link, and count check. A test/debug helper, not used on any hot path.
    //
    bool Validate() const;

private:
    void RemoveSlow(ApplicationPinNode* node);
    void IncreaseKeySlow(ApplicationPinNode* node, Epoch newer);
    static ApplicationPinNode* Meld(ApplicationPinNode* a, ApplicationPinNode* b)
    {
        if (!a) return b;
        if (!b) return a;
        if (a->application <= b->application)
        {
            AddChild(a, b);
            return a;
        }
        AddChild(b, a);
        return b;
    }

    static void AddChild(ApplicationPinNode* parent, ApplicationPinNode* child)
    {
        child->m_appPrev = parent;
        child->m_appNext = parent->m_appChild;
        if (parent->m_appChild)
        {
            parent->m_appChild->m_appPrev = child;
        }
        parent->m_appChild = child;
    }

    static ApplicationPinNode* MergePairs(ApplicationPinNode* first);

    ApplicationPinNode* m_root{nullptr};
    size_t              m_count{0};
};

// Owner-thread-local deduplicated cache of the smallest distinct application-pin epochs held on a
// Cooperator (across Context pins and every Manager's ManagedPin heap). Never allocates:
//
//   - m_entries[0 .. m_count - 1] stores strictly ascending (Epoch, refcount) pairs for every
//     active application pin on the cooperator with epoch < m_ceiling.
//   - m_uncachedPins counts active application pins with epoch >= m_ceiling (m_ceiling is
//     Epoch::Alive() whenever m_uncachedPins == 0).
//
// Up to kCapacity (64) distinct epochs are tracked exactly inline without ever walking the heaps.
// Duplicate pins at an already-active snapshot epoch increment refcount in place and report
// publishedChanged == false so the cross-core seqlock slot stays untouched in Shared cache state.
// If >64 distinct epochs are held simultaneously and unpins later drop m_count below
// kPublishCapacity (29) while m_uncachedPins > 0, the caller refills from the intrusive pairing
// heaps with zero heap allocation.
//
struct DistinctPinCache
{
    static constexpr uint32_t kPublishCapacity = 29;
    static constexpr uint32_t kCapacity = 64;

    struct Entry
    {
        Epoch    epoch{Epoch::Unpinned()};
        uint32_t refcount{0};
    };

    uint32_t DistinctKnownCount() const noexcept { return m_count; }
    size_t   UncachedPinCount() const noexcept   { return m_uncachedPins; }
    Epoch    Ceiling() const noexcept            { return m_ceiling; }

    uint32_t PublishedCount() const noexcept
    {
        return m_count < kPublishCapacity ? m_count : kPublishCapacity;
    }

    // When > kPublishCapacity distinct epochs exist on this cooperator, m_entries[0..28] holds the
    // 29 smallest distinct epochs (refill maintains m_count >= kPublishCapacity whenever
    // m_uncachedPins > 0). Covering [m_entries[28].epoch, inf) therefore conservatively protects
    // m_entries[28] and every omitted larger pin while leaving (e_0, e_1) .. (e_27, e_28) open.
    //
    Epoch TruncatedFrom() const noexcept
    {
        if (m_count > kPublishCapacity || m_uncachedPins > 0) [[unlikely]]
        {
            assert(m_count >= kPublishCapacity);
            return m_entries[kPublishCapacity - 1].epoch;
        }
        return Epoch::Alive();
    }

    Entry const* Entries() const noexcept { return m_entries; }

    // Insert one pin at `epoch`. Returns true iff the published projection
    // (m_entries[0 .. PublishedCount()-1] or TruncatedFrom()) changed.
    //
    bool Insert(Epoch epoch) noexcept
    {
        assert(!epoch.IsUnpinned() && !epoch.IsAlive());

        if (m_count == 0 && m_uncachedPins == 0) [[likely]]
        {
            m_entries[0] = Entry{epoch, 1};
            m_count = 1;
            return true;
        }

        if (epoch >= m_ceiling) [[unlikely]]
        {
            bool const wasTruncated = (m_count > kPublishCapacity || m_uncachedPins > 0);
            ++m_uncachedPins;
            return !wasTruncated;
        }

        // Fast path for the common case where new transactions pin at or above the newest active
        // snapshot epoch on this cooperator.
        //
        if (m_count > 0) [[likely]]
        {
            Entry& back = m_entries[m_count - 1];
            if (epoch == back.epoch) [[likely]]
            {
                ++back.refcount;
                return false;
            }
            if (epoch > back.epoch) [[likely]]
            {
                if (m_count < kCapacity) [[likely]]
                {
                    uint32_t const idx = m_count++;
                    m_entries[idx] = Entry{epoch, 1};
                    // Appending at idx < 29 changes the published array; appending at idx == 29
                    // transitions TruncatedFrom() from Alive() to m_entries[28] only when
                    // m_uncachedPins == 0 (otherwise TruncatedFrom() was already m_entries[28]).
                    //
                    return idx < kPublishCapacity ||
                           (idx == kPublishCapacity && m_uncachedPins == 0);
                }
                // m_count == kCapacity and back.epoch < epoch < m_ceiling: lower m_ceiling to
                // `epoch` (the smallest uncached epoch seen so far) and count it in the uncached
                // tail without disturbing the 64 smallest distinct entries.
                //
                m_ceiling = epoch;
                ++m_uncachedPins;
                return false;
            }
        }

        return InsertInterior(epoch);
    }

    // Remove one pin at `epoch`. Sets *needsRefillOut = true when m_count drops below
    // kPublishCapacity while uncached pins >= m_ceiling remain. Returns true iff the published
    // projection changed (before any refill).
    //
    bool Remove(Epoch epoch, bool* needsRefillOut) noexcept
    {
        *needsRefillOut = false;
        assert(!epoch.IsUnpinned() && !epoch.IsAlive());

        if (m_count == 1 && m_uncachedPins == 0 && m_entries[0].epoch == epoch) [[likely]]
        {
            if (--m_entries[0].refcount == 0) [[likely]]
            {
                m_count = 0;
                return true;
            }
            return false;
        }

        if (epoch >= m_ceiling) [[unlikely]]
        {
            assert(m_uncachedPins > 0);
            --m_uncachedPins;
            if (m_uncachedPins == 0)
            {
                m_ceiling = Epoch::Alive();
                return m_count == kPublishCapacity;
            }
            return false;
        }

        return RemoveInterior(epoch, needsRefillOut);
    }

    void Clear() noexcept
    {
        m_count = 0;
        m_uncachedPins = 0;
        m_ceiling = Epoch::Alive();
    }

private:
    bool InsertInterior(Epoch epoch) noexcept;
    bool RemoveInterior(Epoch epoch, bool* needsRefillOut) noexcept;

    // Header metadata precedes m_entries so m_count, m_ceiling, m_uncachedPins, and m_entries[0..1]
    // share the first 64-byte cache line on the common 1-2 distinct-pin fast path.
    //
    uint32_t m_count{0};
    Epoch    m_ceiling{Epoch::Alive()};
    size_t   m_uncachedPins{0};
    Entry    m_entries[kCapacity]{};
};

} // end namespace epoch
} // end namespace coop
