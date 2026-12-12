#include "epoch.h"
#include "coop/cooperator.h"
#include "coop/perf/probe.h"

namespace coop
{
namespace epoch
{

static __thread Manager* t_manager{nullptr};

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

// ---- Manager ----

Manager::Manager()
: m_cooperator(Cooperator::thread_cooperator)
{
    assert(m_cooperator != nullptr &&
        "epoch::Manager created outside a cooperator thread; call from a bootstrap task");
}

Manager::Manager(Cooperator* co)
: m_cooperator(co)
{
    assert(co != nullptr);
}

Manager::~Manager()
{
    assert(m_managedPinHead == nullptr &&
           "epoch::Manager destroyed with live managed application pins");
    // Reset both watermarks so SafeEpoch() doesn't block on a dead manager.
    //
    m_cooperator->m_epochWatermark.store(Epoch::Alive(), std::memory_order_release);

    // Alive() is not the minimum over the pins that other Managers or contexts still hold, so
    // the next traversal on this cooperator must not trust it.
    //
    m_cooperator->m_epochExact = Epoch::Unpinned();

    if (m_externalWatermark)
    {
        m_externalWatermark->store(Epoch::Alive(), std::memory_order_release);
    }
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

void Manager::PublishWatermark()
{
    // Scan all contexts on the local cooperator (same-thread, no atomic reads needed for State).
    // Store the result atomically so remote cooperators can read it via SafeEpoch().
    //
    Epoch safe = Epoch::Alive();

    m_cooperator->VisitContexts([&](Context* ctx) -> bool
    {
        epoch::State& state = ctx->m_epochState;
        if (!state.traversal.IsUnpinned() && state.traversal < safe)
        {
            safe = state.traversal;
        }
        if (!state.application.IsUnpinned() && state.application < safe)
        {
            safe = state.application;
        }
        return true;
    });

    for (ManagedPin* pin = m_managedPinHead; pin; pin = pin->m_next)
    {
        if (pin->m_epoch < safe)
            safe = pin->m_epoch;
    }

    // The scan sees every context slot on the cooperator but only this Manager's managed pins. For
    // the cooperator's own Manager that is every pin there is, so the value is exactly the minimum
    // at this moment and is what Exit may restore later. Any other Manager's scan omits the own
    // Manager's managed pins, so what it publishes is not known to be the minimum and must not be
    // restored.
    //
    m_cooperator->m_epochExact = IsOwnManager() ? safe : Epoch::Unpinned();
    Store(safe);
}

void Manager::Store(Epoch value)
{
    // Always write to m_epochWatermark so SafeEpoch() (which reads m_epochWatermark
    // via the cooperator registry) returns correct values even in mixed mode. Without
    // this, a no-arg Reclaim() on an externally managed cooperator would see Alive() for
    // all externally managed watermarks and reclaim everything — use-after-free.
    //
    m_cooperator->m_epochWatermark.store(value, std::memory_order_release);

    if (m_externalWatermark)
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
    // Traversal pins are domain-independent quiescence markers, not snapshot
    // versions. Managers on different cooperators advance independently, so
    // publishing m_current here would make their numeric values incomparable:
    // a reader at local epoch 100 could otherwise fail to protect a node
    // unlinked by a writer at local epoch 5. Epoch 1 is below every valid
    // retire/unlink epoch and therefore conservatively blocks reclamation
    // while any traversal is active, regardless of manager skew.
    //
    // Because the traversal pin is itself Epoch{1} and no pin of any other kind
    // can be lower (a pin is never Unpinned and every epoch is >= 1), the
    // minimum over any set of pins that contains this one is exactly 1. Entry
    // therefore publishes the floor directly instead of scanning every context
    // on the cooperator: the cost of a traversal no longer grows with the
    // number of idle contexts parked on the worker.
    //
    ctx->m_epochState.traversal = Epoch{1};

    // m_epochExact already holds the minimum before this traversal. It stays valid for this
    // traversal's Exit only while this is the sole open traversal; a published 1 means another
    // traversal (or a pin at 1, or a pin leaked by a destroyed context) is present, and
    // restoring the value at the other one's Exit would drop its pin.
    //
    if (m_cooperator->m_epochWatermark.load(std::memory_order_relaxed) == Epoch{1})
        m_cooperator->m_epochExact = Epoch::Unpinned();
    Store(Epoch{1});
    // EBR entry handshake: publish the pin before the caller can load a
    // structure pointer. SafeEpoch's matching post-unlink fence prevents the
    // reader and reclaimer from both missing each other's publication.
    //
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

    // Above 1 (Unpinned() is 0), m_epochExact is the minimum over every pin that was present
    // before this traversal entered, and nothing has changed them since: each change on the
    // cooperator, through any Manager, runs a scan that overwrites it with that scan's result
    // (1 while this traversal is open), and a second Enter, ~Manager or a context dying with a
    // pin invalidates it. This traversal's pin was the only one added, so the pins that remain
    // are the old ones minus any that vanished, and the saved value is at or below their
    // minimum. A published value at or below the true minimum can only delay reclamation.
    // The word is the own Manager's view (see PublishWatermark), so an Exit through any other
    // Manager, like anything else, takes the exact scan of its own view.
    //
    Epoch const exact = m_cooperator->m_epochExact;
    if (exact > Epoch{1} && IsOwnManager())
    {
        Store(exact);
        return;
    }
    PublishWatermark();
}

void Manager::Pin(Epoch epoch)
{
    assert(t_manager == this && "epoch::Manager not set for this cooperator; was bootstrap skipped?");
    Pin(Self(), epoch);
}

void Manager::Pin(Context* ctx, Epoch epoch)
{
    assert(ctx != nullptr && "epoch::Manager::Pin requires a non-null context");
    assert(!epoch.IsUnpinned() && "pin epoch must be non-zero");
    assert(epoch <= m_current && "cannot pin at a future epoch");
    assert(ctx->m_epochState.application.IsUnpinned()
           && "application epoch already pinned; missing Unpin before Pin");
    ctx->m_epochState.application = epoch;
    PublishWatermark();
    std::atomic_thread_fence(std::memory_order_seq_cst);
    COOP_PERF_INC(Cooperator::thread_cooperator->GetPerfCounters(),
        perf::Counter::EpochPin);
}

void Manager::Unpin()
{
    assert(t_manager == this && "epoch::Manager not set for this cooperator; was bootstrap skipped?");
    Unpin(Self());
}

void Manager::Unpin(Context* ctx)
{
    assert(ctx != nullptr && "epoch::Manager::Unpin requires a non-null context");
    assert(!ctx->m_epochState.application.IsUnpinned()
           && "application epoch already unpinned; mismatched Unpin");
    ctx->m_epochState.application = Epoch::Unpinned();
    PublishWatermark();
    COOP_PERF_INC(Cooperator::thread_cooperator->GetPerfCounters(),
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

void Manager::Pin(ManagedPin& pin, Epoch epoch)
{
    assert(t_manager == this && "epoch::Manager not set for this cooperator; was bootstrap skipped?");
    assert(!epoch.IsUnpinned() && "pin epoch must be non-zero");
    assert(epoch <= m_current && "cannot pin at a future epoch");
    assert(pin.m_owner == nullptr && "managed application epoch already pinned");

    pin.m_owner = this;
    pin.m_epoch = epoch;
    pin.m_prev = nullptr;
    pin.m_next = m_managedPinHead;
    if (m_managedPinHead)
        m_managedPinHead->m_prev = &pin;
    m_managedPinHead = &pin;

    PublishWatermark();
    std::atomic_thread_fence(std::memory_order_seq_cst);
    COOP_PERF_INC(Cooperator::thread_cooperator->GetPerfCounters(),
        perf::Counter::EpochPin);
}

void Manager::Unpin(ManagedPin& pin)
{
    assert(t_manager == this && "epoch::Manager not set for this cooperator; was bootstrap skipped?");
    assert(pin.m_owner == this && "managed pin belongs to another manager or is unpinned");

    if (pin.m_prev)
        pin.m_prev->m_next = pin.m_next;
    else
        m_managedPinHead = pin.m_next;
    if (pin.m_next)
        pin.m_next->m_prev = pin.m_prev;

    pin.m_next = nullptr;
    pin.m_prev = nullptr;
    pin.m_owner = nullptr;
    pin.m_epoch = Epoch::Unpinned();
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

    // The observer runs on this stack, before any other fiber can retire or
    // reclaim. It must not yield and must not call Retire.
    //
    if (m_retireObserver)
        m_retireObserver(m_retireObserverArg);
}

Manager::PinSnapshot Manager::SnapshotPins()
{
    PinSnapshot snap{};
    snap.oldestTraversal = Epoch::Alive();
    snap.oldestApplication = Epoch::Alive();

    m_cooperator->VisitContexts([&](Context* ctx) -> bool
    {
        epoch::State& state = ctx->m_epochState;
        if (!state.traversal.IsUnpinned())
        {
            snap.traversalPins++;
            if (state.traversal < snap.oldestTraversal)
                snap.oldestTraversal = state.traversal;
        }
        if (!state.application.IsUnpinned())
        {
            snap.applicationPins++;
            if (state.application < snap.oldestApplication)
                snap.oldestApplication = state.application;
        }
        return true;
    });

    for (ManagedPin* pin = m_managedPinHead; pin; pin = pin->m_next)
    {
        snap.applicationPins++;
        if (pin->m_epoch < snap.oldestApplication)
            snap.oldestApplication = pin->m_epoch;
    }

    return snap;
}

Epoch Manager::SafeEpoch()
{
    // EBR reclaim handshake: callers physically unlink with release stores
    // before scanning. Paired with the reader's post-pin fence, this forbids
    // the store-buffering outcome where the reader obtains the old pointer
    // while this scan misses its pin.
    //
    std::atomic_thread_fence(std::memory_order_seq_cst);

    // Read the published watermark from every cooperator in the registry. Each watermark is
    // the minimum pinned epoch across all contexts on that cooperator, or Alive() if none
    // are pinned. We take the global minimum — reclamation is blocked by the oldest reader
    // anywhere in the system.
    //
    Epoch safe = Epoch::Alive();

    Cooperator::VisitRegistry([&](Cooperator* co) -> bool
    {
        Epoch w = co->m_epochWatermark.load(std::memory_order_acquire);
        if (w < safe)
        {
            safe = w;
        }
        return true;
    });

    return safe;
}

size_t Manager::Reclaim()
{
    Epoch safe = SafeEpoch();
    return Reclaim(safe);
}

size_t Manager::Reclaim(Epoch boundary)
{
    // A callback may yield or reenter Reclaim. Admit the eligible prefix before
    // invoking any callback so the cached boundary cannot consume new retirements,
    // and a nested call cannot take entries already owned by this batch.
    //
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
        // The callback may free or retire this entry again.
        auto* next = batch->m_next;
        --uninvoked;
        try
        {
            batch->reclaim(batch);
        }
        catch (...)
        {
            // The throwing entry was consumed, just as in the ordinary queue
            // loop. Return only uninvoked entries, ahead of newer retirements
            // made while callbacks yielded or reentered the manager.
            //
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

} // end namespace coop::epoch
} // end namespace coop
