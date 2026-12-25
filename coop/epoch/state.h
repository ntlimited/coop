#pragma once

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
    uint64_t m_value{0};
};

// Per-context epoch participation. Two pin slots with clear ownership:
//
//   traversal:   held during data structure access. Short-lived, managed by coop internals
//                (Guard). Pinned on entry to a traversal, unpinned on exit. Prevents
//                reclamation of nodes that an active traversal might be walking through.
//
//   application: held for transaction lifetime or similar app-layer concerns. Long-lived,
//                managed entirely by the application. Coop never touches this slot. Prevents
//                reclamation of versions that a transaction's snapshot can still see.
//
// Epoch::Unpinned() means "not pinned." Active traversal pins are counted on the owning
// Cooperator (every active traversal pins Epoch{1}), and active application pins link this
// State intrusively into the Cooperator's ApplicationPinHeap so watermark publication and
// pin snapshots never scan unpinned contexts.
//
struct State
{
    Epoch traversal{Epoch::Unpinned()};
    Epoch application{Epoch::Unpinned()};

    State() = default;
    State(State const&) = delete;
    State& operator=(State const&) = delete;

    ~State()
    {
#ifndef NDEBUG
        assert(!m_appLinked && "epoch::State destroyed while linked in ApplicationPinHeap");
#endif
        assert(application.IsUnpinned()
               && "epoch::State destroyed while linked in ApplicationPinHeap");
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

#ifdef NDEBUG
    // Left uninitialized at Context spawn so unpinned contexts pay zero setup writes beyond the
    // two 8-byte Epoch slots above; ApplicationPinHeap::Insert initializes all three links before
    // any read.
    //
    State* m_appChild;
    State* m_appNext;
    State* m_appPrev;
#else
    State* m_appChild{nullptr};
    State* m_appNext{nullptr};
    State* m_appPrev{nullptr};
    bool   m_appLinked{false};
#endif
};

// Per-cooperator intrusive pairing heap of live Context application pins, keyed by
// State::application. Single-threaded: mutated and read only on the owning cooperator
// thread, so there are no atomics and no locks.
//
// Embedding the pairing-heap triple directly in State keeps Pin, Unpin, PublishWatermark,
// and SnapshotPins independent of total parked contexts on the cooperator without
// allocating: Insert and MinEpoch are O(1), and Remove is amortized O(log K) in the number
// of actively pinned contexts K (O(1) for the common K <= 2 case).
//
struct ApplicationPinHeap
{
    bool Empty() const { return m_root == nullptr; }

    size_t Count() const { return m_count; }

    Epoch MinEpoch() const
    {
        return m_root ? m_root->application : Epoch::Alive();
    }

    void Insert(State* node, Epoch epoch)
    {
        assert(node != nullptr);
        assert(!node->ApplicationLinked());
        assert(!epoch.IsUnpinned());
        node->application = epoch;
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
    void Remove(State* node)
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
            node->application = Epoch::Unpinned();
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
    void IncreaseKey(State* node, Epoch newer)
    {
        assert(node != nullptr && node->ApplicationLinked());
        assert(newer >= node->application);
        if (!node->m_appChild) [[likely]]
        {
            node->application = newer;
            return;
        }
        if (newer == node->application)
        {
            return;
        }
        IncreaseKeySlow(node, newer);
    }

    // Heap-order, back-link, and count check. A test/debug helper, not used on any hot path.
    //
    bool Validate() const;

private:
    void RemoveSlow(State* node);
    void IncreaseKeySlow(State* node, Epoch newer);
    static State* Meld(State* a, State* b)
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

    static void AddChild(State* parent, State* child)
    {
        child->m_appPrev = parent;
        child->m_appNext = parent->m_appChild;
        if (parent->m_appChild)
        {
            parent->m_appChild->m_appPrev = child;
        }
        parent->m_appChild = child;
    }

    static State* MergePairs(State* first);

    State* m_root{nullptr};
    size_t m_count{0};
};

} // end namespace coop::epoch
} // end namespace coop
