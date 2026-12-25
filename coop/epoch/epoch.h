#pragma once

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

// Context-independent application pin. The object is intrusive so a Manager
// can publish long-lived application ownership without allocating and without
// tying the pin to the lifetime of whichever Context established it.
//
// ManagedPin does not unpin itself: its owner must release it through the same
// Manager before either object is destroyed.
//
struct ManagedPin
{
    ManagedPin() = default;
    ManagedPin(ManagedPin const&) = delete;
    ManagedPin& operator=(ManagedPin const&) = delete;
    ManagedPin(ManagedPin&&) = delete;
    ManagedPin& operator=(ManagedPin&&) = delete;
    ~ManagedPin() { assert(m_owner == nullptr && "destroying a live managed epoch pin"); }

    bool IsPinned() const { return m_owner != nullptr; }
    Epoch PinnedEpoch() const { return m_epoch; }

    // Monotonically advance an active managed pin to a newer epoch through its owning Manager.
    //
    void Advance(Epoch newer);

private:
    friend struct Manager;
    ManagedPin* m_next{nullptr};
    ManagedPin* m_prev{nullptr};
    Manager*    m_owner{nullptr};
    Epoch       m_epoch{Epoch::Unpinned()};
};

// Per-cooperator epoch manager. One instance per cooperator thread, accessed via __thread
// pointer set during a bootstrap task.
//
// The epoch is a single monotonically increasing counter. All operations are cooperator-local
// (no cross-thread synchronization). Cross-cooperator aggregation, if ever needed, is done
// externally via the cooperator registry with appropriate locking.
//
// The manager does not spawn its own GC task — that is a policy decision for the consumer.
// It provides the mechanism: Retire to enqueue, SafeEpoch to compute the reclamation horizon,
// Reclaim to free everything below it.
//
struct Manager
{
    // Default constructor: reads Cooperator::thread_cooperator. Must be called from a
    // cooperator thread (i.e. inside a running cooperator). Asserts on misuse.
    //
    Manager();

    // Cooperator-owned constructor: takes an explicit back-pointer. Used when Manager is
    // a member of Cooperator itself — thread_cooperator is not yet set at that point.
    //
    explicit Manager(Cooperator* co);

    ~Manager();

    // ---- Epoch counter ----

    // Current global epoch for this cooperator.
    //
    Epoch Current() const { return m_current; }

    // True only while called on this manager's owning cooperator thread with
    // this manager installed as the thread-local epoch manager.
    //
    bool IsCurrentThreadManager() const;

    // Advance the global epoch. Returns the new value. Typically called once per scheduler
    // loop iteration or once per transaction commit — the right cadence depends on the consumer.
    //
    Epoch Advance();

    // ---- Traversal pins (coop-managed, short-lived) ----

    // Publish a domain-independent traversal pin. Traversal pins use the
    // minimum valid epoch (1), rather than this manager's local Current(), so
    // independently advancing cooperators remain comparable for reclamation.
    // Returns the pinned epoch value. Use Guard for RAII.
    //
    Epoch Enter();
    Epoch Enter(Context* ctx);

    // Unpin the calling context's traversal slot.
    //
    void Exit();
    void Exit(Context* ctx);

    // ---- Application pins (app-managed, long-lived) ----

    // Pin the calling context's application slot at the given epoch. The epoch value is
    // supplied by the caller (typically the current epoch at transaction begin).
    //
    void Pin(Epoch epoch);
    void Pin(Context* ctx, Epoch epoch);

    // Monotonically advance an active application pin to a newer epoch (>= current pin,
    // <= Current()) without transiently unpinning or issuing a store-load seq_cst fence.
    // Because both the old and new watermark values are <= newer, any concurrent reclaimer
    // observes a watermark <= newer before and after the release store, keeping epochs >= newer
    // protected while ordering prior reads of [old, newer) data before the raised horizon.
    //
    void AdvancePin(Epoch newer);
    void AdvancePin(Context* ctx, Epoch newer);

    // Unpin the calling context's application slot.
    //
    void Unpin();
    void Unpin(Context* ctx);

    // Unpin the calling context's application slot if it is currently pinned.
    // No-op if the slot is already unpinned (e.g. in multi-context dispatch where
    // Begin and Commit run on different cooperator contexts).
    //
    void TryUnpin();

    // Pin application ownership independently of a Context. The caller owns
    // the intrusive ManagedPin storage and must keep it alive until Unpin().
    //
    void Pin(ManagedPin& pin, Epoch epoch);
    void AdvancePin(ManagedPin& pin, Epoch newer);
    void Unpin(ManagedPin& pin);

    // ---- Retirement ----

    // Retire an entry for later reclamation. Sets retiredAt to the current epoch and
    // appends to the retire queue. The entry's reclaim callback will be invoked by
    // Reclaim() once the safe epoch advances past retiredAt.
    //
    void Retire(RetireEntry* entry);

    // ---- Reclamation ----

    // Compute the minimum epoch across all context and manager-owned pins on
    // this cooperator. Returns Epoch::Alive() if nothing is pinned.
    //
    Epoch SafeEpoch();

    // Reclaim the queued prefix with retiredAt < SafeEpoch() at admission. The prefix
    // is detached before callbacks run; entries retired by yielding or reentrant callbacks
    // stay on the live queue for another call. Returns the number of entries reclaimed.
    // This is O(reclaimed): the retire list is ordered by epoch.
    //
    size_t Reclaim();

    // Reclaim the queued prefix with retiredAt < boundary at admission, with the same
    // frozen-batch contract as Reclaim(). Used when the boundary is computed externally
    // rather than via SafeEpoch(). A nested call sees only the live queue. If a callback
    // throws, its entry stays consumed and the uninvoked suffix returns to the live queue
    // ahead of newer retirements before the exception propagates.
    //
    size_t Reclaim(Epoch boundary);

    // Number of entries on the live retire queue. Excludes detached batches, including
    // entries whose callbacks have not run yet.
    //
    size_t PendingCount() const { return m_retireCount; }

    // Runs on this cooperator, after an entry is linked, before Retire returns.
    // The observer must not yield and must not call Retire. A null observer
    // clears it. A parked drain fiber uses this to hear retirements that would
    // otherwise leave it asleep with PendingCount already non-zero.
    //
    using RetireObserver = void (*)(void*);
    void SetRetireObserver(RetireObserver observer, void* arg)
    {
        m_retireObserver = observer;
        m_retireObserverArg = arg;
    }

    // ---- Observability ----

    // Snapshot of pin state across all contexts and manager-owned application
    // pins on this cooperator. Read-only observation.
    //
    struct PinSnapshot
    {
        size_t traversalPins;       // contexts with active traversal pin
        size_t applicationPins;     // contexts with active application pin
        Epoch  oldestTraversal;     // minimum traversal epoch (Alive if none)
        Epoch  oldestApplication;   // minimum application epoch (Alive if none)
    };

    PinSnapshot SnapshotPins();

private:
    // Recompute the minimum pinned epoch from m_cooperator's active traversal count,
    // application-pin pairing heap, and this Manager's managed pins, then publish it to
    // m_cooperator->m_epochWatermark (and m_externalWatermark when attached).
    //
    void PublishWatermark();

    // True for the Manager the cooperator itself holds (Cooperator::m_epochMgr). Only that
    // Manager sees both the cooperator's context pins and its own managed-pin list, so only it
    // may write or restore Cooperator::m_epochExact.
    //
    bool IsOwnManager() const;

    // Publish a watermark value that the caller has already established, to
    // the same destinations as PublishWatermark (release stores).
    //
    void Store(Epoch value);

    // Full seq_cst fence + lock-free watermark-table scan, recording the slot index that
    // achieved the global minimum when non-null.
    //
    Epoch SafeEpoch(uint32_t* blockerSlotOut);

    Epoch m_current{Epoch{1}};  // starts at 1; Epoch::Unpinned() (0) means "not pinned"

    // Back-pointer to the owning cooperator. Set in the Manager constructor from
    // Cooperator::thread_cooperator. Used to access active-pin state and publish the watermark.
    //
    Cooperator* m_cooperator;

    // External watermark target. When non-null, PublishWatermark writes here instead of
    // m_cooperator->m_epochWatermark. Set by the embedding application at cooperator creation time via
    // SetExternalWatermark(). Null means standalone mode (existing behavior).
    //
    std::atomic<Epoch>* m_externalWatermark{nullptr};

    // Context-independent application pins owned by longer-lived consumers.
    // Mutated only on this manager's cooperator thread.
    //
    ManagedPin* m_managedPinHead{nullptr};

public:
    // Set the external watermark publication target. Called by the embedding application before the
    // cooperator's run loop starts. Pass nullptr to revert to standalone mode.
    //
    void SetExternalWatermark(std::atomic<Epoch>* wm);

private:

    // FIFO retire queue: append at tail, consume from head. Entries are naturally
    // ordered by epoch since retirement always stamps the current epoch.
    //
    RetireEntry*    m_retireHead{nullptr};
    RetireEntry*    m_retireTail{nullptr};
    size_t          m_retireCount{0};
    RetireObserver  m_retireObserver{nullptr};
    void*           m_retireObserverArg{nullptr};

    // Slot index in the global watermark table that most recently held SafeEpoch() at or below
    // the oldest queued retirement, or UINT32_MAX when none is cached. Allows Reclaim() to probe
    // that single witness slot before paying a seq_cst fence and full table scan.
    //
    uint32_t        m_lastBlockerSlot{UINT32_MAX};
};

inline void ManagedPin::Advance(Epoch newer)
{
    assert(m_owner != nullptr && "cannot advance an unpinned ManagedPin");
    m_owner->AdvancePin(*this, newer);
}

namespace detail
{

// Internal cooperator-lifecycle hooks for the lock-free global watermark table scanned by
// Manager::SafeEpoch(). Acquired on Cooperator::Launch() entry and released on exit.
//
std::atomic<Epoch>* AcquireWatermarkSlot(Epoch initial, uint32_t* slotIndexOut);
void ReleaseWatermarkSlot(uint32_t slotIndex) noexcept;

} // end namespace detail

// ---- Thread-local manager access ----

// Set by bootstrap task during cooperator startup. All epoch operations on a cooperator
// thread go through this pointer.
//
Manager* GetManager();
void SetManager(Manager* mgr);

} // end namespace coop::epoch
} // end namespace coop

#include "coop/self.h"

namespace coop
{
namespace epoch
{

// RAII traversal guard. Pins the current context's traversal slot at the
// domain-independent floor on construction, unpins on destruction.
//
//   {
//       epoch::Guard guard(manager);
//       // safe to traverse epoch-protected data structures
//   }
//   // traversal unpinned — reclamation can proceed
//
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

} // end namespace coop::epoch
} // end namespace coop
