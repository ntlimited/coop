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

// ---- ApplicationPinHeap ----

State* ApplicationPinHeap::MergePairs(State* first)
{
    if (!first)
    {
        return nullptr;
    }

    // Pass 1: meld consecutive pairs left to right, pushing each merged subtree onto a
    // temporary stack threaded through m_appNext.
    //
    State* stack = nullptr;
    State* cur = first;
    while (cur)
    {
        State* a = cur;
        State* b = a->m_appNext;
        if (b)
        {
            cur = b->m_appNext;
            a->m_appNext = a->m_appPrev = nullptr;
            b->m_appNext = b->m_appPrev = nullptr;
            State* merged = Meld(a, b);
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

    // Pass 2: fold the stack right to left into a single tree.
    //
    State* result = nullptr;
    while (stack)
    {
        State* next = stack->m_appNext;
        stack->m_appNext = nullptr;
        stack->m_appPrev = nullptr;
        result = Meld(result, stack);
        stack = next;
    }
    return result;
}

void ApplicationPinHeap::RemoveSlow(State* node)
{
    assert(node != nullptr && node->ApplicationLinked());
#ifndef NDEBUG
    node->m_appLinked = false;
#endif
    node->application = Epoch::Unpinned();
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
        // Unlink the node from its parent's child list. m_appPrev is the parent when the node is
        // the leftmost child, otherwise a left sibling.
        //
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

        State* sub = MergePairs(node->m_appChild);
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
    State const* cur = m_root;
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

            State const* prev = cur;
            for (State const* c = cur->m_appChild; c; c = c->m_appNext)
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
                State const* prev = cur->m_appPrev;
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
    // Every live traversal pins Epoch{1}, the domain floor, so any active traversal fixes the
    // minimum at 1 immediately. Otherwise the cooperator's pairing-heap root gives the oldest
    // context application pin in O(1), refined by this Manager's context-independent pins.
    //
    Epoch safe = (m_cooperator->m_activeTraversalPins > 0)
        ? Epoch{1}
        : m_cooperator->m_applicationPins.MinEpoch();

    if (safe > Epoch{1})
    {
        for (ManagedPin* pin = m_managedPinHead; pin; pin = pin->m_next)
        {
            if (pin->m_epoch < safe)
            {
                safe = pin->m_epoch;
            }
        }
    }

    // This evaluation sees every context pin on the cooperator plus this Manager's managed pins.
    // For the cooperator's own Manager that is every pin there is, so the value is exact at this
    // moment and Exit may restore it later. Any other Manager omits the own Manager's managed
    // pins, so what it publishes is not known to be the cooperator-wide minimum and must not be
    // cached.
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
    // increments the active traversal counter and publishes the floor directly.
    // When another traversal is already open, m_epochExact is cleared so an
    // earlier Exit cannot restore a pre-traversal value while a peer remains
    // inside its traversal.
    //
    ctx->m_epochState.traversal = Epoch{1};
    if (++m_cooperator->m_activeTraversalPins > 1)
    {
        m_cooperator->m_epochExact = Epoch::Unpinned();
    }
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
    assert(m_cooperator->m_activeTraversalPins > 0);
    if (--m_cooperator->m_activeTraversalPins > 0)
    {
        m_cooperator->m_epochExact = IsOwnManager() ? Epoch{1} : Epoch::Unpinned();
        Store(Epoch{1});
        return;
    }

    // Above 1 (Unpinned() is 0), m_epochExact is the minimum over every pin that was present
    // before this traversal entered, and nothing has changed them since: each pin mutation on
    // the cooperator recomputes and overwrites m_epochExact (to 1 while this traversal was
    // open), and overlapping traversals, ~Manager, SetExternalWatermark, or a context dying
    // with a pin invalidates it. Restoring it directly keeps the single-traversal fast path on
    // the watermark's own cache line without dereferencing the pairing-heap root.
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
    m_cooperator->m_applicationPins.Insert(&ctx->m_epochState, epoch);
    PublishWatermark();
    std::atomic_thread_fence(std::memory_order_seq_cst);
    COOP_PERF_INC(m_cooperator->GetPerfCounters(),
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
    m_cooperator->m_applicationPins.Remove(&ctx->m_epochState);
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
    snap.traversalPins = m_cooperator->m_activeTraversalPins;
    snap.oldestTraversal = snap.traversalPins > 0 ? Epoch{1} : Epoch::Alive();
    snap.applicationPins = m_cooperator->m_applicationPins.Count();
    snap.oldestApplication = m_cooperator->m_applicationPins.MinEpoch();

    for (ManagedPin* pin = m_managedPinHead; pin; pin = pin->m_next)
    {
        snap.applicationPins++;
        if (pin->m_epoch < snap.oldestApplication)
        {
            snap.oldestApplication = pin->m_epoch;
        }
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
