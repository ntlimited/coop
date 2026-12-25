#include "epoch.h"
#include "coop/cooperator.h"
#include "coop/perf/probe.h"

namespace coop
{
namespace epoch
{

static __thread Manager* t_manager{nullptr};

namespace detail
{
namespace
{

// Each running cooperator claims one dedicated 64-byte cache line for the duration of Launch()
// so frequent pin/unpin stores on independent cores never false-share, while SafeEpoch() streams
// sequentially across contiguous slots without acquiring s_registryMutex or chasing Cooperator
// pointers across scattered thread stacks.
//
// Unoccupied slots always hold Epoch::Alive() (the identity element for min), so readers scan
// 0 .. m_activeBound - 1 with a single acquire load per slot and never branch on occupancy.
// Overflow chunks allocate lazily if more than 64 cooperators run concurrently and remain linked
// for the lifetime of the process so scans are wait-free with no reclamation or ABA hazard.
//
struct alignas(64) WatermarkSlot
{
    std::atomic<Epoch> m_watermark{Epoch::Alive()};
    std::atomic<bool>  m_occupied{false};
};

static_assert(std::atomic<Epoch>::is_always_lock_free);
static_assert(sizeof(WatermarkSlot) == 64);

struct WatermarkTable
{
    static constexpr uint32_t kChunkSlots = 64;

    struct Chunk
    {
        WatermarkSlot       m_slots[kChunkSlots]{};
        std::atomic<Chunk*> m_next{nullptr};
    };

    Chunk                 m_root{};
    std::atomic<uint32_t> m_activeBound{0};

    std::atomic<Epoch>* Acquire(Epoch initial, uint32_t* slotIndexOut)
    {
        Chunk* chunk = &m_root;
        uint32_t base = 0;

        while (true)
        {
            for (uint32_t i = 0; i < kChunkSlots; ++i)
            {
                WatermarkSlot& slot = chunk->m_slots[i];
                if (slot.m_occupied.load(std::memory_order_relaxed))
                {
                    continue;
                }
                bool expected = false;
                if (slot.m_occupied.compare_exchange_strong(
                        expected, true,
                        std::memory_order_acq_rel,
                        std::memory_order_relaxed))
                {
                    uint32_t const globalIdx = base + i;
                    slot.m_watermark.store(initial, std::memory_order_release);

                    uint32_t bound = m_activeBound.load(std::memory_order_acquire);
                    while (bound <= globalIdx &&
                           !m_activeBound.compare_exchange_weak(
                               bound, globalIdx + 1,
                               std::memory_order_release,
                               std::memory_order_acquire))
                    {
                    }

                    // Order slot activation and any pre-existing watermark before context
                    // execution or external observation of Launch() registration.
                    //
                    std::atomic_thread_fence(std::memory_order_seq_cst);
                    *slotIndexOut = globalIdx;
                    return &slot.m_watermark;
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

    WatermarkSlot& Locate(uint32_t slotIndex) noexcept
    {
        Chunk* chunk = &m_root;
        uint32_t rem = slotIndex;
        while (rem >= kChunkSlots)
        {
            chunk = chunk->m_next.load(std::memory_order_acquire);
            assert(chunk != nullptr);
            rem -= kChunkSlots;
        }
        return chunk->m_slots[rem];
    }

    void Release(uint32_t slotIndex) noexcept
    {
        WatermarkSlot& slot = Locate(slotIndex);
        assert(slot.m_occupied.load(std::memory_order_relaxed));
        // Restore Alive() before clearing m_occupied so concurrent SafeEpoch() scans and any
        // subsequent occupier never observe a retired cooperator's stale pin.
        //
        slot.m_watermark.store(Epoch::Alive(), std::memory_order_release);
        slot.m_occupied.store(false, std::memory_order_release);
    }

    Epoch Peek(uint32_t slotIndex) noexcept
    {
        if (slotIndex < kChunkSlots) [[likely]]
        {
            return m_root.m_slots[slotIndex].m_watermark.load(std::memory_order_relaxed);
        }
        return Locate(slotIndex).m_watermark.load(std::memory_order_relaxed);
    }

    Epoch ScanMin(uint32_t* blockerSlotOut) noexcept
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
                Epoch const w = chunk->m_slots[i].m_watermark.load(std::memory_order_acquire);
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
};

WatermarkTable s_watermarkTable;

} // end anonymous namespace

std::atomic<Epoch>* AcquireWatermarkSlot(Epoch initial, uint32_t* slotIndexOut)
{
    return s_watermarkTable.Acquire(initial, slotIndexOut);
}

void ReleaseWatermarkSlot(uint32_t slotIndex) noexcept
{
    s_watermarkTable.Release(slotIndex);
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

void ApplicationPinHeap::IncreaseKeySlow(State* node, Epoch newer)
{
    assert(node != nullptr && node->ApplicationLinked());
    assert(node->m_appChild != nullptr);
    assert(newer > node->application);

    State* children = node->m_appChild;
    node->m_appChild = nullptr;

    if (node == m_root)
    {
        node->application = newer;
        State* sub = MergePairs(children);
        sub->m_appPrev = nullptr;
        m_root = Meld(node, sub);
        m_root->m_appPrev = nullptr;
        return;
    }

    // Unlink node from its parent or left sibling; parent <= old < newer already held, while
    // node's detached children may contain keys < newer and are re-merged with node below.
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

    node->m_appNext = nullptr;
    node->m_appPrev = nullptr;
    node->application = newer;

    State* sub = MergePairs(children);
    sub->m_appPrev = nullptr;
    State* combined = Meld(node, sub);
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
    // Alive() is not the minimum over the pins that other Managers or contexts still hold, so
    // the next traversal on this cooperator must not trust it.
    //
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
    // Publish with a single release store directly into the active watermark slot (which points to
    // the cooperator's contiguous global-table line while launched, or to m_epochWatermark before
    // Launch / after teardown), keeping Enter/Exit/Pin/Unpin down to one STLR on AArch64 and one
    // MOV on x86-64.
    //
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

void Manager::AdvancePin(Epoch newer)
{
    assert(t_manager == this && "epoch::Manager not set for this cooperator; was bootstrap skipped?");
    AdvancePin(Self(), newer);
}

// Unlike Pin() from Unpinned() (where the pre-store watermark can be Alive() > newer, requiring
// a seq_cst store-load fence so subsequent pointer loads cannot speculate ahead of the pin),
// AdvancePin transitions monotonically from old <= newer < Alive() to newer. Both the pre-store
// watermark (<= old <= newer) and the post-store watermark (<= newer) block reclamation of every
// epoch >= newer, while PublishWatermark()'s release store orders all prior reads of [old, newer)
// objects before any reclaimer's acquire load can observe the raised horizon.
//
void Manager::AdvancePin(Context* ctx, Epoch newer)
{
    assert(ctx != nullptr && "epoch::Manager::AdvancePin requires a non-null context");
    Epoch const old = ctx->m_epochState.application;
    assert(!old.IsUnpinned()
           && "application epoch is not pinned; call Pin before AdvancePin");
    assert(newer >= old && "AdvancePin requires newer >= current pinned epoch");
    assert(newer <= m_current && "cannot advance pin to a future epoch");
    if (newer == old)
    {
        return;
    }
    m_cooperator->m_applicationPins.IncreaseKey(&ctx->m_epochState, newer);
    PublishWatermark();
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

void Manager::AdvancePin(ManagedPin& pin, Epoch newer)
{
    assert(t_manager == this && "epoch::Manager not set for this cooperator; was bootstrap skipped?");
    assert(pin.m_owner == this && "managed pin belongs to another manager or is unpinned");
    assert(newer >= pin.m_epoch && "AdvancePin requires newer >= current pinned epoch");
    assert(newer <= m_current && "cannot advance pin to a future epoch");
    if (newer == pin.m_epoch)
    {
        return;
    }

    pin.m_epoch = newer;
    PublishWatermark();
    COOP_PERF_INC(m_cooperator->GetPerfCounters(),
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
    return SafeEpoch(nullptr);
}

Epoch Manager::SafeEpoch(uint32_t* blockerSlotOut)
{
    // EBR reclaim handshake: callers physically unlink with release stores
    // before scanning. Paired with the reader's post-pin fence, this forbids
    // the store-buffering outcome where the reader obtains the old pointer
    // while this scan misses its pin.
    //
    std::atomic_thread_fence(std::memory_order_seq_cst);

    // Scan the contiguous lock-free watermark table across all launched cooperators. Each slot
    // carries the minimum pinned epoch on its cooperator, or Alive() when unpinned or vacant.
    //
    Epoch safe = detail::s_watermarkTable.ScanMin(blockerSlotOut);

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

size_t Manager::Reclaim()
{
    if (!m_retireHead)
    {
        return 0;
    }

    // The retire FIFO is monotonically ordered by m_retiredAt, so m_retireHead holds the oldest
    // queued retirement. Any active watermark <= oldest forces SafeEpoch() <= oldest and leaves
    // zero entries eligible. Probing the local cooperator's watermark and the last observed
    // blocker slot first skips the seq_cst fence and cross-core scan during futile polls while
    // preserving the full SafeEpoch() handshake whenever reclamation can proceed.
    //
    Epoch const oldest = m_retireHead->m_retiredAt;
    if (m_cooperator->m_epochWatermarkSlot.load(std::memory_order_relaxed)->load(
            std::memory_order_relaxed) <= oldest)
    {
        return 0;
    }
    if (m_lastBlockerSlot != UINT32_MAX &&
        detail::s_watermarkTable.Peek(m_lastBlockerSlot) <= oldest)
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
