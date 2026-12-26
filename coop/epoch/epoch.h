#pragma once

#include <algorithm>
#include <atomic>
#include <cassert>
#include <compare>
#include <cstddef>
#include <cstdint>

#include "coop/epoch/state.h"

namespace coop
{

struct Context;
struct Cooperator;

namespace epoch
{

// Type-erased retire entry. Embed this in your own type for zero-allocation retirement.
//
// The reclaim callback receives the RetireEntry pointer; the implementation static_casts back
// to the concrete type and frees it however is appropriate (slab return, delete, etc.).
//
//   struct MyNode : epoch::RetireEntry {
//       Key key;
//       Value value;
//   };
//
//   node->reclaim = [](RetireEntry* e) { allocator.Free(static_cast<MyNode*>(e)); };
//   manager.Retire(node);
//
// Singly-linked: retire lists are strict FIFOs (append at tail, consume from head, never
// remove from middle). No need for doubly-linked overhead.
//
struct RetireEntry
{
    RetireEntry*    m_next{nullptr};
    Epoch           m_retiredAt{Epoch::Unpinned()};
    void            (*reclaim)(RetireEntry*);
};

struct Manager;

// Cache-line-isolated monotonic floor published by an interval-GC reclaimer before taking a
// cross-cooperator application-pin snapshot.
//
// Under the fresh-or-derived contract:
//   1. Reclaimer publishes floor F (Publish(F)), executes SnapshotAllApplicationPins() (which
//      issues a leading seq_cst fence), and unlinks only versions with death < F and no snapshot
//      pin in [birth, death).
//   2. Every subsequent application pin (or AdvancePin target) on a Manager bound to this
//      PinFloor must either be Fresh (validated >= F after publication + seq_cst fence via
//      TryPin / TryAdvancePin, or asserted in Pin / AdvancePin when minted on the floor owner)
//      or Derived (established via PinDerived from a still-held parent PinToken whose epoch was
//      already live across the snapshot).
//
struct alignas(64) PinFloor
{
    PinFloor() = default;
    explicit constexpr PinFloor(Epoch initial) noexcept : m_floor(initial) {}

    PinFloor(PinFloor const&) = delete;
    PinFloor& operator=(PinFloor const&) = delete;

    // Monotonically raise the published floor to at least `floor`.
    //
    void Publish(Epoch floor) noexcept
    {
        Epoch observed = m_floor.load(std::memory_order_relaxed);
        assert(floor >= observed
               && "PinFloor must advance monotonically; use ResetForTesting() only when quiescent");
        while (observed < floor &&
               !m_floor.compare_exchange_weak(
                   observed, floor,
                   std::memory_order_release,
                   std::memory_order_relaxed))
        {
        }
    }

    void ResetForTesting(Epoch floor = Epoch::Unpinned()) noexcept
    {
        m_floor.store(floor, std::memory_order_release);
    }

    Epoch Load() const noexcept
    {
        return m_floor.load(std::memory_order_acquire);
    }

private:
    std::atomic<Epoch> m_floor{Epoch::Unpinned()};
};

// Borrowed witness proving that an application pin at `PinnedEpoch()` is currently held on an
// owning Context or ManagedPin. Minted on the parent pin's owner thread and passed to
// Manager::PinDerived() when a worker re-pins an existing snapshot epoch that may lie below the
// reclaimer's active PinFloor.
//
// Lifetime contract: the parent pin and its underlying Context / ManagedPin storage MUST remain
// live and pinned at `PinnedEpoch()` across a synchronized handoff until every child's
// PinDerived() call has returned. Debug builds retain a pointer to the parent ApplicationPinNode
// and assert at PinDerived() time that it still holds the exact derived epoch.
//
struct PinToken
{
    PinToken() = default;

    bool Valid() const noexcept { return !m_epoch.IsUnpinned() && !m_epoch.IsAlive(); }
    Epoch PinnedEpoch() const noexcept { return m_epoch; }

private:
    friend struct Manager;
    friend struct ManagedPin;

    explicit PinToken(ApplicationPinNode const* source, Epoch epoch) noexcept
    : m_epoch(epoch)
#ifndef NDEBUG
    , m_source(source)
#endif
    {
        (void)source;
    }

    bool ParentStillHolds(Epoch expected) const noexcept
    {
        if (!Valid() || m_epoch != expected)
        {
            return false;
        }
#ifndef NDEBUG
        if (!m_source || m_source->LoadApplicationDebug() != expected)
        {
            return false;
        }
#endif
        return true;
    }

    Epoch m_epoch{Epoch::Unpinned()};
#ifndef NDEBUG
    ApplicationPinNode const* m_source{nullptr};
#endif
};

// Context-independent application pin. The object is intrusive so a Manager
// can publish long-lived application ownership without allocating and without
// tying the pin to the lifetime of whichever Context established it.
//
// ManagedPin links into its owning Manager's pairing heap (O(1) Insert and MinEpoch,
// amortized O(log M) Remove) rather than a linearly scanned list. It does not unpin itself:
// its owner must release it through the same Manager before either object is destroyed.
//
struct ManagedPin : private ApplicationPinNode
{
    ManagedPin() = default;
    ManagedPin(ManagedPin const&) = delete;
    ManagedPin& operator=(ManagedPin const&) = delete;
    ManagedPin(ManagedPin&&) = delete;
    ManagedPin& operator=(ManagedPin&&) = delete;
    ~ManagedPin() { assert(m_owner == nullptr && "destroying a live managed epoch pin"); }

    bool IsPinned() const { return m_owner != nullptr; }
    Epoch PinnedEpoch() const { return application; }

    // Mint a witness token on the owning thread for deriving worker pins at this snapshot epoch.
    //
    PinToken Token() const noexcept
    {
        assert(IsPinned() && "cannot take PinToken from an unpinned ManagedPin");
        return PinToken(this, application);
    }

    // Monotonically advance an active managed pin to a newer epoch through its owning Manager.
    //
    void Advance(Epoch newer);
    [[nodiscard]] bool TryAdvance(Epoch newer);

private:
    friend struct Manager;
    Manager* m_owner{nullptr};
};

// Sorted, deduplicated cross-cooperator snapshot of active application-pin epochs produced by
// SnapshotAllApplicationPins() for interval garbage collection.
//
// Traversal pins (Guard / Enter / Exit) are deliberately excluded: unlinked versions still pass
// through classic SafeEpoch() quarantine before memory reclamation, so short-lived pointer
// traversals continue to protect physical memory without blocking logical version unlinking.
//
// Carries inline storage for up to 64 distinct epochs (zero heap allocation in common deployments)
// and reuses any overflow buffer across repeated SnapshotAllApplicationPins(PinSet&) calls.
//
struct PinSet
{
    static constexpr size_t kInlineCapacity = 64;

    PinSet() noexcept : m_data(m_inline), m_capacity(kInlineCapacity) {}

    ~PinSet()
    {
        if (m_data != m_inline)
        {
            delete[] m_data;
        }
    }

    PinSet(PinSet const& other)
    : m_data(m_inline)
    , m_count(0)
    , m_capacity(kInlineCapacity)
    , m_truncatedFrom(other.m_truncatedFrom)
    {
        Reserve(other.m_count);
        for (size_t i = 0; i < other.m_count; ++i)
        {
            m_data[i] = other.m_data[i];
        }
        m_count = other.m_count;
    }

    PinSet& operator=(PinSet const& other)
    {
        if (this == &other)
        {
            return *this;
        }
        m_count = 0;
        Reserve(other.m_count);
        for (size_t i = 0; i < other.m_count; ++i)
        {
            m_data[i] = other.m_data[i];
        }
        m_count = other.m_count;
        m_truncatedFrom = other.m_truncatedFrom;
        return *this;
    }

    PinSet(PinSet&& other) noexcept
    : m_data(m_inline)
    , m_count(other.m_count)
    , m_capacity(kInlineCapacity)
    , m_truncatedFrom(other.m_truncatedFrom)
    {
        if (other.m_data != other.m_inline)
        {
            m_data = other.m_data;
            m_capacity = other.m_capacity;
            other.m_data = other.m_inline;
            other.m_capacity = kInlineCapacity;
        }
        else
        {
            for (size_t i = 0; i < m_count; ++i)
            {
                m_inline[i] = other.m_inline[i];
            }
        }
        other.m_count = 0;
        other.m_truncatedFrom = Epoch::Alive();
    }

    PinSet& operator=(PinSet&& other) noexcept
    {
        if (this == &other)
        {
            return *this;
        }
        if (m_data != m_inline)
        {
            delete[] m_data;
        }
        m_count = other.m_count;
        m_truncatedFrom = other.m_truncatedFrom;
        if (other.m_data != other.m_inline)
        {
            m_data = other.m_data;
            m_capacity = other.m_capacity;
            other.m_data = other.m_inline;
            other.m_capacity = kInlineCapacity;
        }
        else
        {
            m_data = m_inline;
            m_capacity = kInlineCapacity;
            for (size_t i = 0; i < m_count; ++i)
            {
                m_inline[i] = other.m_inline[i];
            }
        }
        other.m_count = 0;
        other.m_truncatedFrom = Epoch::Alive();
        return *this;
    }

    void Clear() noexcept
    {
        m_count = 0;
        m_truncatedFrom = Epoch::Alive();
    }

    bool Empty() const noexcept
    {
        return m_count == 0 && m_truncatedFrom.IsAlive();
    }

    size_t Size() const noexcept { return m_count; }

    Epoch const* Data() const noexcept { return m_data; }

    // True when at least one cooperator held more than kPublishedPinCapacity distinct application
    // pins (or exhausted bounded seqlock / handoff retries), causing [TruncatedFrom(), inf) to be
    // conservatively treated as pinned.
    //
    bool Truncated() const noexcept { return !m_truncatedFrom.IsAlive(); }

    Epoch TruncatedFrom() const noexcept { return m_truncatedFrom; }

    // Minimum application pin across all cooperators in this snapshot, or Epoch::Alive() if none.
    //
    Epoch MinPin() const noexcept
    {
        Epoch const first = m_count > 0 ? m_data[0] : Epoch::Alive();
        return first < m_truncatedFrom ? first : m_truncatedFrom;
    }

    // Returns true iff any pinned snapshot epoch (or conservatively truncated tail) falls inside
    // the half-open version lifetime [birth, death).
    //
    bool AnyIn(Epoch birth, Epoch death) const noexcept
    {
        if (!(birth < death)) [[unlikely]]
        {
            return false;
        }
        if (m_truncatedFrom < death) [[unlikely]]
        {
            return true;
        }
        if (m_count == 0 || death <= m_data[0]) [[likely]]
        {
            return false;
        }
        if (birth > m_data[m_count - 1]) [[likely]]
        {
            return false;
        }
        Epoch const* const begin = m_data;
        Epoch const* const end = begin + m_count;
        Epoch const* const it = std::lower_bound(begin, end, birth);
        return it != end && *it < death;
    }

private:
    friend struct Manager;

    void Reserve(size_t needed)
    {
        if (needed <= m_capacity) [[likely]]
        {
            return;
        }
        size_t newCap = m_capacity * 2;
        if (newCap < needed)
        {
            newCap = needed;
        }
        auto* buf = new Epoch[newCap];
        for (size_t i = 0; i < m_count; ++i)
        {
            buf[i] = m_data[i];
        }
        if (m_data != m_inline)
        {
            delete[] m_data;
        }
        m_data = buf;
        m_capacity = newCap;
    }

    void PushRaw(Epoch e)
    {
        if (m_count == m_capacity) [[unlikely]]
        {
            Reserve(m_count + 1);
        }
        m_data[m_count++] = e;
    }

    void NoteTruncatedFrom(Epoch boundary) noexcept
    {
        if (boundary < m_truncatedFrom)
        {
            m_truncatedFrom = boundary;
        }
    }

    void FinalizeSortedUnique() noexcept
    {
        if (m_count > 1)
        {
            std::sort(m_data, m_data + m_count);
            Epoch* const uniqueEnd = std::unique(m_data, m_data + m_count);
            m_count = static_cast<size_t>(uniqueEnd - m_data);
        }
        if (!m_truncatedFrom.IsAlive() && m_count > 0 && m_data[m_count - 1] > m_truncatedFrom)
        {
            Epoch* const cut = std::upper_bound(m_data, m_data + m_count, m_truncatedFrom);
            m_count = static_cast<size_t>(cut - m_data);
        }
    }

    Epoch* m_data;
    size_t m_count{0};
    size_t m_capacity{kInlineCapacity};
    Epoch  m_truncatedFrom{Epoch::Alive()};
    Epoch  m_inline[kInlineCapacity]{};
};

// Snapshot the sorted, deduplicated set of active application pins across all launched cooperators
// (plus the calling thread's unlaunched cooperator, if any). Executes the same leading seq_cst
// fence as Manager::SafeEpoch() so a reader publishing a pin before loading a pointer cannot be
// missed after the reclaimer publishes its floor or unlinks.
//
void SnapshotAllApplicationPins(PinSet& out);
PinSet SnapshotAllApplicationPins();

namespace detail
{

// 256-byte (4-cache-line) per-cooperator seqlock slot publishing up to 29 sorted distinct
// application-pin epochs. Cache line 0 holds the seqlock counter, count, truncation horizon, and
// the first 5 epochs — so cooperators with 0..5 distinct snapshot pins touch only a single 64-byte
// cache line on both Pin/Unpin and SnapshotAllApplicationPins().
//
struct alignas(64) PublishedPinSlot
{
    static constexpr uint32_t kCapacity = DistinctPinCache::kPublishCapacity; // 29

    std::atomic<uint64_t> m_seq{0};
    std::atomic<uint32_t> m_count{0};
    uint32_t              m_pad{0};
    std::atomic<Epoch>    m_truncatedFrom{Epoch::Alive()};
    std::atomic<Epoch>    m_epochs[kCapacity]{};
};

static_assert(sizeof(PublishedPinSlot) == 256);

// Internal cooperator-lifecycle hooks for the paired lock-free global watermark and pin-set tables
// scanned by Manager::SafeEpoch() and SnapshotAllApplicationPins(). Acquired on Cooperator::Launch()
// entry and released on exit.
//
void AcquireEpochSlots(
    Epoch initialWatermark,
    PublishedPinSlot const& initialPins,
    uint32_t* slotIndexOut,
    std::atomic<Epoch>** watermarkSlotOut,
    PublishedPinSlot** pinSlotOut);

void ReleaseEpochSlots(uint32_t slotIndex) noexcept;

void CopyPublishedPinSlotLocal(PublishedPinSlot& dst, PublishedPinSlot const& src) noexcept;

} // end namespace detail

// Per-cooperator epoch manager. One instance per cooperator thread, accessed via __thread
// pointer set during a bootstrap task.
//
// Each Manager owns a local counter (m_current) used to stamp its own Retire() queue. Traversal
// pins (Enter / Exit / Guard) always publish Epoch{1} as a domain-independent quiescence marker.
//
// Application pins (Pin / TryPin / PinDerived / AdvancePin / TryAdvancePin / Unpin) operate in a
// single caller-supplied numeric domain shared across all cooperators: their Epoch values are plain
// numbers compared directly across cooperators by SafeEpoch() and SnapshotAllApplicationPins(),
// independent of each Manager's local Current() counter. When Retire() is also gated by
// application pins via SafeEpoch(), the retiring Manager's Current() counter must advance in that
// same domain; otherwise callers must protect physical references with Guard traversal pins.
//
struct Manager
{
    static constexpr size_t kPublishedPinCapacity = DistinctPinCache::kPublishCapacity;

    // Default constructor: reads Cooperator::thread_cooperator. Must be called from a
    // cooperator thread (i.e. inside a running cooperator). Asserts on misuse.
    //
    Manager();

    // Cooperator-owned constructor: takes an explicit back-pointer. Used when Manager is
    // a member of Cooperator itself — thread_cooperator is not yet set at that point.
    //
    explicit Manager(Cooperator* co);

    Manager(Manager const&) = delete;
    Manager& operator=(Manager const&) = delete;
    Manager(Manager&&) = delete;
    Manager& operator=(Manager&&) = delete;

    ~Manager();

    // ---- Epoch counter ----

    // Current local retirement epoch for this manager.
    //
    Epoch Current() const { return m_current; }

    // True only while called on this manager's owning cooperator thread with
    // this manager installed as the thread-local epoch manager.
    //
    bool IsCurrentThreadManager() const;

    // Advance this manager's local retirement epoch. Returns the new value.
    //
    Epoch Advance();

    // ---- Interval-GC floor binding ----

    // Bind (or clear with nullptr) the shared PinFloor governing fresh application pins on this
    // Manager. When non-null:
    //   - TryPin() and TryAdvancePin() validate `epoch >= floor->Load()` *after* publishing the
    //     candidate pin and executing a seq_cst store-load fence, rolling back cleanly and
    //     returning false if a concurrent reclaimer raised the floor past `epoch` before the pin
    //     became globally visible.
    //   - Pin() and AdvancePin() assert that post-fence admission succeeded (for callers running
    //     on the floor publisher's thread where `epoch >= floor` holds by construction).
    //   - AdvancePin() / TryAdvancePin() issue a seq_cst fence so newly entered [birth, death)
    //     intervals are ordered before subsequent loads (leaving unbound classic-EBR Managers
    //     completely fence-free on AdvancePin).
    //
    void SetPinFloor(PinFloor const* floor) noexcept { m_pinFloor = floor; }
    PinFloor const* GetPinFloor() const noexcept { return m_pinFloor; }

    // ---- Traversal pins (coop-managed, short-lived) ----

    Epoch Enter();
    Epoch Enter(Context* ctx);

    void Exit();
    void Exit(Context* ctx);

    // ---- Application pins (app-managed, long-lived, shared numeric domain) ----

    // Pin at a caller-supplied epoch known to satisfy any bound PinFloor (e.g. minted on the floor
    // authority). Asserts in debug builds if post-fence PinFloor admission fails; cross-thread
    // readers sampling an asynchronously advancing epoch should call TryPin() and retry on false.
    //
    void Pin(Epoch epoch);
    void Pin(Context* ctx, Epoch epoch);

    // Publish `epoch`, execute a seq_cst fence, and verify `epoch >= m_pinFloor->Load()` when a
    // PinFloor is bound. On floor rejection, unpins immediately and returns false so the caller
    // can re-sample a newer snapshot epoch without risking a post-snapshot use-after-unlink.
    //
    [[nodiscard]] bool TryPin(Epoch epoch);
    [[nodiscard]] bool TryPin(Context* ctx, Epoch epoch);

    // Mint a witness token on the owning thread for an active Context application pin so worker
    // cooperators can derive matching pins via PinDerived().
    //
    PinToken Token() const noexcept;
    PinToken Token(Context const* ctx) const noexcept;

    // Re-pin an epoch already covered by a still-held parent pin (on this or another cooperator).
    // Exempt from the PinFloor check because the parent pin was already live across any preceding
    // SnapshotAllApplicationPins() scan; debug builds assert that `parent` is still held at
    // `epoch`. The caller must keep the parent pin alive until PinDerived() returns.
    //
    void PinDerived(PinToken parent, Epoch epoch);
    void PinDerived(Context* ctx, PinToken parent, Epoch epoch);

    // Monotonically advance an active application pin to `newer >= old`. When a PinFloor is bound,
    // TryAdvancePin stages `newer`, fences, and verifies `newer >= floor->Load()` before retiring
    // `old` (leaving `old` continuously published and intact if admission returns false).
    //
    void AdvancePin(Epoch newer);
    void AdvancePin(Context* ctx, Epoch newer);
    [[nodiscard]] bool TryAdvancePin(Epoch newer);
    [[nodiscard]] bool TryAdvancePin(Context* ctx, Epoch newer);

    // Unpin the calling context's application slot.
    //
    void Unpin();
    void Unpin(Context* ctx);

    // Unpin the calling context's application slot if it is currently pinned.
    //
    void TryUnpin();

    // Pin application ownership independently of a Context. The caller owns
    // the intrusive ManagedPin storage and must keep it alive until Unpin().
    //
    void Pin(ManagedPin& pin, Epoch epoch);
    [[nodiscard]] bool TryPin(ManagedPin& pin, Epoch epoch);
    void PinDerived(ManagedPin& pin, PinToken parent, Epoch epoch);
    void AdvancePin(ManagedPin& pin, Epoch newer);
    [[nodiscard]] bool TryAdvancePin(ManagedPin& pin, Epoch newer);
    void Unpin(ManagedPin& pin);

    // ---- Retirement ----

    void Retire(RetireEntry* entry);

    // ---- Reclamation ----

    Epoch SafeEpoch();

    void SnapshotAllApplicationPins(PinSet& out);
    PinSet SnapshotAllApplicationPins();

    size_t Reclaim();
    size_t Reclaim(Epoch boundary);

    size_t PendingCount() const { return m_retireCount; }

    using RetireObserver = void (*)(void*);
    void SetRetireObserver(RetireObserver observer, void* arg)
    {
        m_retireObserver = observer;
        m_retireObserverArg = arg;
    }

    // ---- Observability ----

    struct PinSnapshot
    {
        size_t traversalPins;       // contexts with active traversal pin
        size_t applicationPins;     // active application pins (context + managed)
        Epoch  oldestTraversal;     // minimum traversal epoch (Alive if none)
        Epoch  oldestApplication;   // minimum application epoch (Alive if none)
    };

    PinSnapshot SnapshotPins();

private:
    friend struct ::coop::Cooperator;
    friend struct ::coop::Context;
    friend void SnapshotAllApplicationPins(PinSet& out);

    Epoch ComputeSafeWatermark() const noexcept;
    void PublishWatermark();
    bool IsOwnManager() const;
    void Store(Epoch value);

    bool PinContextImpl(Context* ctx, Epoch epoch, bool isDerived);
    bool PinManagedImpl(ManagedPin& pin, Epoch epoch, bool isDerived);
    bool AdvanceContextImpl(Context* ctx, Epoch newer);
    bool AdvanceManagedImpl(ManagedPin& pin, Epoch newer);
    void LinkToCooperator() noexcept;
    void UnlinkFromCooperator() noexcept;
    static void RefillCooperatorDistinctPins(Cooperator* co) noexcept;
    static void PublishCooperatorPinSet(Cooperator* co) noexcept;
    static void SnapshotAllApplicationPinsImpl(PinSet& out, Cooperator const* explicitCoop);

    Epoch SafeEpoch(uint32_t* blockerSlotOut);

    Epoch m_current{Epoch{1}};  // starts at 1; Epoch::Unpinned() (0) means "not pinned"

    Cooperator* m_cooperator;
    Manager* m_prevManager{nullptr};
    Manager* m_nextManager{nullptr};
    PinFloor const* m_pinFloor{nullptr};
    std::atomic<Epoch>* m_externalWatermark{nullptr};
    ApplicationPinHeap m_managedPins{};

public:
    void SetExternalWatermark(std::atomic<Epoch>* wm);

private:
    RetireEntry*    m_retireHead{nullptr};
    RetireEntry*    m_retireTail{nullptr};
    size_t          m_retireCount{0};
    RetireObserver  m_retireObserver{nullptr};
    void*           m_retireObserverArg{nullptr};
    uint32_t        m_lastBlockerSlot{UINT32_MAX};
};

inline void ManagedPin::Advance(Epoch newer)
{
    assert(m_owner != nullptr && "cannot advance an unpinned ManagedPin");
    m_owner->AdvancePin(*this, newer);
}

inline bool ManagedPin::TryAdvance(Epoch newer)
{
    assert(m_owner != nullptr && "cannot advance an unpinned ManagedPin");
    return m_owner->TryAdvancePin(*this, newer);
}

// ---- Thread-local manager access ----

Manager* GetManager();
void SetManager(Manager* mgr);

} // end namespace epoch
} // end namespace coop

#include "coop/self.h"

namespace coop
{
namespace epoch
{

struct Guard
{
    Guard(Manager& mgr)
    : m_mgr(mgr)
    , m_ctx(Self())
    , m_epoch(mgr.Enter(m_ctx))
    {
    }

    Guard(Manager& mgr, Context* ctx)
    : m_mgr(mgr)
    , m_ctx(ctx)
    , m_epoch(mgr.Enter(ctx))
    {
    }

    ~Guard()
    {
        m_mgr.Exit(m_ctx);
    }

    Guard(Guard const&) = delete;
    Guard(Guard&&) = delete;

    Epoch PinnedEpoch() const { return m_epoch; }

private:
    Manager&    m_mgr;
    Context*    m_ctx;
    Epoch       m_epoch;
};

} // end namespace epoch
} // end namespace coop
