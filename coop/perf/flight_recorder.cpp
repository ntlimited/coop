#include "coop/perf/flight_recorder.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <new>
#include <thread>

#include "coop/context.h"
#include "coop/cooperator.h"
#include "coop/perf/seq_ring.h"
#include "coop/time/now.h"

namespace coop
{
namespace perf
{

FlightRing::Slot* FlightRing::EnsureAllocated() noexcept
{
    Slot* cur = m_slots.load(std::memory_order_acquire);
    if (cur)
    {
        return cur;
    }

    Slot* fresh = new (std::nothrow) Slot[kCapacity]();
    if (!fresh)
    {
        return nullptr;
    }

    Slot* expected = nullptr;
    if (m_slots.compare_exchange_strong(
            expected, fresh, std::memory_order_release, std::memory_order_acquire))
    {
        return fresh;
    }

    delete[] fresh;
    return expected;
}

size_t FlightRing::AppendSnapshot(std::vector<FlightEvent>& out) const
{
    const Slot* slots = m_slots.load(std::memory_order_acquire);
    if (!slots)
    {
        return 0;
    }

    const uint64_t seqSnapshot = m_writeSeq.load(std::memory_order_acquire);
    const uint64_t headTicket = seqSnapshot >> 1;
    const uint64_t baseTicket = m_baseTicket.load(std::memory_order_acquire);
    if (headTicket <= baseTicket)
    {
        return 0;
    }

    const uint64_t available =
        (headTicket - baseTicket < kCapacity) ? (headTicket - baseTicket) : kCapacity;
    const uint64_t startTicket = headTicket - available;

    size_t appended = 0;
    for (uint64_t t = startTicket; t < headTicket; ++t)
    {
        FlightEvent ev;
        if (TryReadTicket(t, ev))
        {
            out.push_back(ev);
            ++appended;
        }
    }
    return appended;
}

#if COOP_PERF_MODE > 0

namespace detail
{
// Keep g_flightArmed isolated on its own 64-byte cache line with trailing padding so adjacent
// control-plane atomics never cause false sharing on the read-mostly probe gate.
//
alignas(64) std::atomic<bool> g_flightArmed{false};
alignas(64) static char s_flightArmedGuardPad[64]{};
} // end namespace detail

alignas(64) std::atomic<bool>    FlightRecorder::s_autoTriggerEnabled{false};
std::atomic<FlightTriggerReason> FlightRecorder::s_lastTriggerReason{FlightTriggerReason::None};
std::atomic<uint64_t>            FlightRecorder::s_anomalyCount{0};

namespace
{

// ---------------------------------------------------------------------------
// Per-cooperator FlightRing slot table (64 inline slots + linked overflow)
// ---------------------------------------------------------------------------

constexpr size_t kSlotsPerChunk = 64;
constexpr size_t kMaxSlots = 65534; // reserve UINT16_MAX for external threads
constexpr size_t kAuxRingCapacity = 256;

struct FlightSlot
{
    FlightRing        ring;
    std::atomic<bool> claimed{false};
};

struct FlightSlotChunk
{
    FlightSlot                    slots[kSlotsPerChunk];
    std::atomic<FlightSlotChunk*> next{nullptr};
};

FlightSlotChunk       s_inlineSlotChunk{};
std::atomic<uint32_t> s_maxSlotBound{0};
std::atomic<uint32_t> s_slotCursor{0};

// Multi-writer seqlock auxiliary ring for off-cooperator-thread events (StallDetector watchdog,
// external TriggerNow / UserMarker calls) so per-cooperator FlightRings stay strictly single-writer.
//
SeqRing<FlightEvent, kAuxRingCapacity> s_auxRing;

FlightSlot* SlotAt(uint16_t index) noexcept
{
    (void)detail::s_flightArmedGuardPad[0];
    size_t idx = index;
    FlightSlotChunk* chunk = &s_inlineSlotChunk;
    while (idx >= kSlotsPerChunk)
    {
        chunk = chunk->next.load(std::memory_order_acquire);
        if (!chunk)
        {
            return nullptr;
        }
        idx -= kSlotsPerChunk;
    }
    return &chunk->slots[idx];
}

void PreallocateClaimedRings() noexcept
{
    const uint32_t bound = s_maxSlotBound.load(std::memory_order_acquire);
    FlightSlotChunk* chunk = &s_inlineSlotChunk;
    uint32_t scanned = 0;
    while (chunk && scanned < bound)
    {
        const uint32_t limit =
            (bound - scanned < kSlotsPerChunk) ? (bound - scanned) : static_cast<uint32_t>(kSlotsPerChunk);
        for (uint32_t i = 0; i < limit; ++i)
        {
            if (chunk->slots[i].claimed.load(std::memory_order_acquire))
            {
                chunk->slots[i].ring.EnsureAllocated();
            }
        }
        scanned += limit;
        chunk = chunk->next.load(std::memory_order_acquire);
    }
}

void ResetAllRings() noexcept
{
    const uint32_t bound = s_maxSlotBound.load(std::memory_order_acquire);
    FlightSlotChunk* chunk = &s_inlineSlotChunk;
    uint32_t scanned = 0;
    while (chunk && scanned < bound)
    {
        const uint32_t limit =
            (bound - scanned < kSlotsPerChunk) ? (bound - scanned) : static_cast<uint32_t>(kSlotsPerChunk);
        for (uint32_t i = 0; i < limit; ++i)
        {
            chunk->slots[i].ring.Reset();
        }
        scanned += limit;
        chunk = chunk->next.load(std::memory_order_acquire);
    }
    s_auxRing.Reset();
}

std::vector<FlightEvent> CollectSnapshotInternal(size_t maxEvents)
{
    const uint32_t bound = s_maxSlotBound.load(std::memory_order_acquire);
    std::vector<FlightEvent> merged;
    merged.reserve(static_cast<size_t>(bound) * 64 + 64);

    FlightSlotChunk* chunk = &s_inlineSlotChunk;
    uint32_t scanned = 0;
    while (chunk && scanned < bound)
    {
        const uint32_t limit =
            (bound - scanned < kSlotsPerChunk) ? (bound - scanned) : static_cast<uint32_t>(kSlotsPerChunk);
        for (uint32_t i = 0; i < limit; ++i)
        {
            chunk->slots[i].ring.AppendSnapshot(merged);
        }
        scanned += limit;
        chunk = chunk->next.load(std::memory_order_acquire);
    }

    // Heap-allocate temporary buffer for auxiliary ring so Snapshot() stays safe even when called
    // on a 16 KiB cooperative context stack.
    //
    if (s_auxRing.Total() > 0)
    {
        std::vector<FlightEvent> aux(kAuxRingCapacity);
        const size_t auxCount = s_auxRing.Read(aux.data(), aux.size());
        merged.insert(merged.end(), aux.begin(), aux.begin() + static_cast<ptrdiff_t>(auxCount));
    }

    std::stable_sort(merged.begin(), merged.end(),
                     [](const FlightEvent& a, const FlightEvent& b) { return a.tsc < b.tsc; });

    if (maxEvents > 0 && merged.size() > maxEvents)
    {
        merged.erase(merged.begin(),
                     merged.begin() + static_cast<ptrdiff_t>(merged.size() - maxEvents));
    }
    return merged;
}

// ---------------------------------------------------------------------------
// Autonomous Anomaly Trigger & Burst Capture State Machine
// ---------------------------------------------------------------------------

alignas(64) std::atomic<bool>     s_burstActive{false};
std::atomic<uint64_t>             s_burstEndTsc{0};
std::atomic<bool>                 s_burstHasEventBudget{false};
std::atomic<uint32_t>             s_burstEventsRemaining{0};
std::atomic<uint64_t>             s_activeBurstGen{0};

std::mutex                        s_anomalyMutex;
FlightTriggerConfig               s_triggerConfig{};
int64_t                           s_lastTriggerTimeUs{0};
uint64_t                          s_nextBurstGen{0};
std::vector<FlightEvent>          s_lastAnomalySnapshot;

bool CompleteBurstCapture(uint64_t expectedGen);

// Lazily-spawned burst timer thread: sleeps on a condition variable only when a timed
// BurstOnAnomaly capture is active so cooperators that go idle mid-window still self-disarm
// and publish LastAnomalySnapshot() right on schedule.
//
class BurstTimer
{
  public:
    ~BurstTimer()
    {
        Shutdown();
    }

    void Schedule(uint64_t gen, uint64_t windowUs)
    {
        std::lock_guard<std::mutex> lk(m_mu);
        if (!m_started)
        {
            m_stop = false;
            m_started = true;
            m_worker = std::thread([this] { Loop(); });
        }
        m_pendingGen = gen;
        m_deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(windowUs);
        m_hasPending = true;
        m_cv.notify_all();
    }

    void Cancel() noexcept
    {
        std::lock_guard<std::mutex> lk(m_mu);
        m_hasPending = false;
        m_cv.notify_all();
    }

    void Shutdown() noexcept
    {
        std::thread toJoin;
        {
            std::lock_guard<std::mutex> lk(m_mu);
            if (!m_started)
            {
                return;
            }
            m_stop = true;
            m_hasPending = false;
            toJoin = std::move(m_worker);
            m_started = false;
        }
        m_cv.notify_all();
        if (toJoin.joinable())
        {
            toJoin.join();
        }
    }

  private:
    void Loop()
    {
        std::unique_lock<std::mutex> lk(m_mu);
        while (!m_stop)
        {
            if (!m_hasPending)
            {
                m_cv.wait(lk, [this] { return m_stop || m_hasPending; });
                continue;
            }

            const auto deadline = m_deadline;
            const uint64_t gen = m_pendingGen;
            if (std::chrono::steady_clock::now() < deadline)
            {
                m_cv.wait_until(lk, deadline, [this, gen, deadline] {
                    return m_stop || !m_hasPending || m_pendingGen != gen || m_deadline != deadline;
                });
                continue;
            }

            m_hasPending = false;
            lk.unlock();
            CompleteBurstCapture(gen);
            lk.lock();
        }
    }

    std::mutex                            m_mu;
    std::condition_variable               m_cv;
    std::thread                           m_worker;
    uint64_t                              m_pendingGen{0};
    std::chrono::steady_clock::time_point m_deadline{};
    bool                                  m_hasPending{false};
    bool                                  m_stop{false};
    bool                                  m_started{false};
};

BurstTimer s_burstTimer;

void WriteDirectEvent(const Cooperator* co,
                      const Context* ctx,
                      FlightEventKind kind,
                      uint64_t arg0,
                      uint32_t arg1,
                      uint8_t flags,
                      uint64_t* tscOut = nullptr) noexcept
{
    const uint64_t tsc = FlightTicks();
    if (tscOut)
    {
        *tscOut = tsc;
    }

    FlightEvent ev{};
    ev.tsc = tsc;
    ev.contextId = reinterpret_cast<uintptr_t>(ctx);
    ev.arg0 = arg0;
    ev.arg1 = arg1;
    ev.kind = kind;
    ev.flags = flags;

    if (co && co == Cooperator::thread_cooperator)
    {
        ev.cooperatorId = co->FlightSlotId();
        if (FlightRing* ring = co->GetFlightRing())
        {
            ring->Record(ev);
            return;
        }
    }

    ev.cooperatorId = co ? co->FlightSlotId() : FlightRecorder::kExternalCooperatorId;
    ev.flags = static_cast<uint8_t>(ev.flags | kFlightFlagExternalThread);
    s_auxRing.Write(ev);
}

bool CompleteBurstCapture(uint64_t expectedGen)
{
    std::function<void(std::vector<FlightEvent>&&)> cb;
    std::vector<FlightEvent> snap;

    {
        std::lock_guard<std::mutex> lk(s_anomalyMutex);
        if (!s_burstActive.load(std::memory_order_acquire) ||
            s_activeBurstGen.load(std::memory_order_relaxed) != expectedGen)
        {
            return false;
        }

        s_burstActive.store(false, std::memory_order_release);
        s_burstEndTsc.store(0, std::memory_order_relaxed);
        s_burstHasEventBudget.store(false, std::memory_order_relaxed);
        s_burstEventsRemaining.store(0, std::memory_order_relaxed);
        s_burstTimer.Cancel();
        detail::g_flightArmed.store(false, std::memory_order_release);

        snap = CollectSnapshotInternal(0);
        s_lastAnomalySnapshot = snap;
        cb = s_triggerConfig.onSnapshot;
    }

    if (cb)
    {
        cb(std::move(snap));
    }
    return true;
}

[[gnu::noinline]] void CheckBurstProgressSlow(uint64_t tsc) noexcept
{
    if (!s_burstActive.load(std::memory_order_acquire))
    {
        return;
    }

    const uint64_t gen = s_activeBurstGen.load(std::memory_order_acquire);
    const uint64_t endTsc = s_burstEndTsc.load(std::memory_order_relaxed);
    bool shouldComplete = (endTsc != 0 && tsc >= endTsc);

    if (s_burstHasEventBudget.load(std::memory_order_relaxed))
    {
        uint32_t cur = s_burstEventsRemaining.load(std::memory_order_relaxed);
        while (cur > 0)
        {
            if (s_burstEventsRemaining.compare_exchange_weak(
                    cur, cur - 1, std::memory_order_acq_rel, std::memory_order_relaxed))
            {
                if (cur == 1)
                {
                    shouldComplete = true;
                }
                break;
            }
        }
    }

    if (shouldComplete)
    {
        CompleteBurstCapture(gen);
    }
}

void HandleAnomalyTrigger(FlightTriggerReason reason,
                          bool requireAutoEnabled,
                          const Cooperator* co,
                          const Context* ctx,
                          FlightEventKind triggerKind,
                          uint64_t arg0,
                          uint32_t arg1,
                          bool alreadyRecordedIfArmed,
                          std::atomic<FlightTriggerReason>& lastReasonAtomic,
                          std::atomic<uint64_t>& anomalyCountAtomic) noexcept
{
    std::function<void(std::vector<FlightEvent>&&)> immediateCb;
    std::vector<FlightEvent> immediateSnap;
    bool fireImmediateCb = false;

    {
        std::lock_guard<std::mutex> lk(s_anomalyMutex);

        const bool autoEnabled = FlightRecorder::IsAutoTriggerEnabled();
        if (requireAutoEnabled)
        {
            if (!autoEnabled)
            {
                return;
            }
            if (reason == FlightTriggerReason::DeadlineExceeded &&
                !s_triggerConfig.triggerOnDeadline)
            {
                return;
            }
            if (reason == FlightTriggerReason::StallDetected &&
                !s_triggerConfig.triggerOnStall)
            {
                return;
            }
        }

        // Ignore overlapping triggers while a burst capture window is already recording.
        //
        if (s_burstActive.load(std::memory_order_acquire))
        {
            return;
        }

        const int64_t nowUs = time::MonotonicMicros();
        if (s_lastTriggerTimeUs != 0 && s_triggerConfig.cooldownUs > 0 &&
            (nowUs - s_lastTriggerTimeUs) < static_cast<int64_t>(s_triggerConfig.cooldownUs))
        {
            return;
        }

        const bool currentlyArmed = detail::g_flightArmed.load(std::memory_order_acquire);
        const FlightCaptureMode effectiveMode = autoEnabled
            ? s_triggerConfig.mode
            : (currentlyArmed ? FlightCaptureMode::RollingRingFreeze
                              : FlightCaptureMode::BurstOnAnomaly);

        s_lastTriggerTimeUs = nowUs;
        lastReasonAtomic.store(reason, std::memory_order_release);
        anomalyCountAtomic.fetch_add(1, std::memory_order_release);

        if (effectiveMode == FlightCaptureMode::RollingRingFreeze)
        {
            if (!currentlyArmed || !alreadyRecordedIfArmed)
            {
                WriteDirectEvent(co, ctx, triggerKind, arg0, arg1, kFlightFlagAnomalyTrigger);
            }

            if (autoEnabled && s_triggerConfig.freezeDisarms)
            {
                detail::g_flightArmed.store(false, std::memory_order_release);
            }

            immediateSnap = CollectSnapshotInternal(0);
            s_lastAnomalySnapshot = immediateSnap;
            immediateCb = s_triggerConfig.onSnapshot;
            fireImmediateCb = static_cast<bool>(immediateCb);
        }
        else
        {
            // Zero-Overhead Burst Capture Mode: advance ring horizons to isolate the anomaly burst,
            // flip g_flightArmed ON across all cooperators, record the triggering event first, and
            // arm the window self-disarm governor (TSC deadline + optional event budget + timer).
            //
            ResetAllRings();

            const uint64_t gen = ++s_nextBurstGen;
            const uint64_t windowUs = autoEnabled ? s_triggerConfig.captureWindowUs : 5000ULL;
            const uint32_t eventBudget = autoEnabled ? s_triggerConfig.postTriggerEvents : 0U;

            uint64_t endTsc = 0;
            if (windowUs > 0)
            {
                const uint64_t deltaTicks = ::coop::work::detail::HwTicksForInterval(
                    std::chrono::microseconds(windowUs));
                endTsc = FlightTicks() + deltaTicks;
            }

            s_activeBurstGen.store(gen, std::memory_order_release);
            s_burstEndTsc.store(endTsc, std::memory_order_relaxed);
            s_burstEventsRemaining.store(eventBudget, std::memory_order_relaxed);
            s_burstHasEventBudget.store(eventBudget > 0, std::memory_order_relaxed);

            PreallocateClaimedRings();
            detail::g_flightArmed.store(true, std::memory_order_release);

            // Record the causal trigger event before enabling burst countdown so postTriggerEvents
            // counts strictly post-trigger events.
            //
            if (!currentlyArmed || !alreadyRecordedIfArmed)
            {
                WriteDirectEvent(co, ctx, triggerKind, arg0, arg1, kFlightFlagAnomalyTrigger);
            }

            s_burstActive.store(true, std::memory_order_release);
            if (windowUs > 0)
            {
                s_burstTimer.Schedule(gen, windowUs);
            }
        }
    }

    if (fireImmediateCb)
    {
        immediateCb(std::move(immediateSnap));
    }
}

} // end anonymous namespace

// ---------------------------------------------------------------------------
// FlightRecorder Public API
// ---------------------------------------------------------------------------

void FlightRecorder::Arm()
{
    PreallocateClaimedRings();
    detail::g_flightArmed.store(true, std::memory_order_release);
}

void FlightRecorder::Disarm()
{
    if (s_burstActive.load(std::memory_order_acquire))
    {
        s_burstActive.store(false, std::memory_order_release);
        s_burstEndTsc.store(0, std::memory_order_relaxed);
        s_burstHasEventBudget.store(false, std::memory_order_relaxed);
        s_burstEventsRemaining.store(0, std::memory_order_relaxed);
        s_burstTimer.Cancel();
    }
    detail::g_flightArmed.store(false, std::memory_order_release);
}

void FlightRecorder::Record(FlightEventKind kind,
                            uint64_t arg0,
                            uint32_t arg1,
                            uint8_t flags) noexcept
{
    if (!detail::g_flightArmed.load(std::memory_order_relaxed)) [[unlikely]]
    {
        return;
    }

    Cooperator* co = Cooperator::thread_cooperator;
    uint64_t tsc = 0;
    WriteDirectEvent(co, co ? co->Scheduled() : nullptr, kind, arg0, arg1, flags, &tsc);

    if (s_burstActive.load(std::memory_order_relaxed)) [[unlikely]]
    {
        CheckBurstProgressSlow(tsc);
    }
}

void FlightRecorder::RecordForContext(const Context* ctx,
                                      FlightEventKind kind,
                                      uint64_t arg0,
                                      uint32_t arg1,
                                      uint8_t flags) noexcept
{
    if (!detail::g_flightArmed.load(std::memory_order_relaxed)) [[unlikely]]
    {
        return;
    }

    Cooperator* co = Cooperator::thread_cooperator;
    uint64_t tsc = 0;
    WriteDirectEvent(co, ctx, kind, arg0, arg1, flags, &tsc);

    if (s_burstActive.load(std::memory_order_relaxed)) [[unlikely]]
    {
        CheckBurstProgressSlow(tsc);
    }
}

std::vector<FlightEvent> FlightRecorder::Snapshot(size_t maxEvents)
{
    return CollectSnapshotInternal(maxEvents);
}

std::vector<FlightEvent> FlightRecorder::DisarmAndSnapshot(size_t maxEvents)
{
    if (s_burstActive.load(std::memory_order_acquire))
    {
        const uint64_t gen = s_activeBurstGen.load(std::memory_order_acquire);
        if (CompleteBurstCapture(gen))
        {
            std::vector<FlightEvent> snap = LastAnomalySnapshot();
            if (maxEvents > 0 && snap.size() > maxEvents)
            {
                snap.erase(snap.begin(),
                           snap.begin() + static_cast<ptrdiff_t>(snap.size() - maxEvents));
            }
            return snap;
        }
    }

    Disarm();
    return CollectSnapshotInternal(maxEvents);
}

void FlightRecorder::Reset()
{
    {
        std::lock_guard<std::mutex> lk(s_anomalyMutex);
        if (s_burstActive.load(std::memory_order_acquire))
        {
            s_burstActive.store(false, std::memory_order_release);
            s_burstEndTsc.store(0, std::memory_order_relaxed);
            s_burstHasEventBudget.store(false, std::memory_order_relaxed);
            s_burstEventsRemaining.store(0, std::memory_order_relaxed);
            s_burstTimer.Cancel();
            detail::g_flightArmed.store(false, std::memory_order_release);
        }
        ResetAllRings();
        s_lastAnomalySnapshot.clear();
        s_lastTriggerTimeUs = 0;
        s_lastTriggerReason.store(FlightTriggerReason::None, std::memory_order_release);
        s_anomalyCount.store(0, std::memory_order_release);
    }
}

uint64_t FlightRecorder::TotalRecorded() noexcept
{
    uint64_t total = s_auxRing.Total();
    const uint32_t bound = s_maxSlotBound.load(std::memory_order_acquire);
    FlightSlotChunk* chunk = &s_inlineSlotChunk;
    uint32_t scanned = 0;
    while (chunk && scanned < bound)
    {
        const uint32_t limit =
            (bound - scanned < kSlotsPerChunk) ? (bound - scanned) : static_cast<uint32_t>(kSlotsPerChunk);
        for (uint32_t i = 0; i < limit; ++i)
        {
            total += chunk->slots[i].ring.TotalRecorded();
        }
        scanned += limit;
        chunk = chunk->next.load(std::memory_order_acquire);
    }
    return total;
}

void FlightRecorder::EnableAutoTrigger(FlightTriggerConfig config)
{
    {
        std::lock_guard<std::mutex> lk(s_anomalyMutex);
        s_burstActive.store(false, std::memory_order_release);
        s_burstEndTsc.store(0, std::memory_order_relaxed);
        s_burstHasEventBudget.store(false, std::memory_order_relaxed);
        s_burstEventsRemaining.store(0, std::memory_order_relaxed);
        s_burstTimer.Cancel();

        s_triggerConfig = std::move(config);
        s_lastTriggerTimeUs = 0;
        s_autoTriggerEnabled.store(true, std::memory_order_release);

        PreallocateClaimedRings();
        if (s_triggerConfig.mode == FlightCaptureMode::RollingRingFreeze)
        {
            detail::g_flightArmed.store(true, std::memory_order_release);
        }
        else
        {
            detail::g_flightArmed.store(false, std::memory_order_release);
        }
    }
}

void FlightRecorder::DisableAutoTrigger()
{
    {
        std::lock_guard<std::mutex> lk(s_anomalyMutex);
        s_autoTriggerEnabled.store(false, std::memory_order_release);
        if (s_burstActive.load(std::memory_order_acquire))
        {
            s_burstActive.store(false, std::memory_order_release);
            s_burstEndTsc.store(0, std::memory_order_relaxed);
            s_burstHasEventBudget.store(false, std::memory_order_relaxed);
            s_burstEventsRemaining.store(0, std::memory_order_relaxed);
            detail::g_flightArmed.store(false, std::memory_order_release);
        }
        s_triggerConfig = FlightTriggerConfig{};
    }
    s_burstTimer.Shutdown();
}

void FlightRecorder::TriggerNow(FlightTriggerReason reason, uint64_t arg0, uint32_t arg1)
{
    Cooperator* co = Cooperator::thread_cooperator;
    Context* ctx = co ? co->Scheduled() : nullptr;
    HandleAnomalyTrigger(reason,
                         /*requireAutoEnabled=*/false,
                         co,
                         ctx,
                         FlightEventKind::UserMarker,
                         arg0,
                         arg1,
                         /*alreadyRecordedIfArmed=*/false,
                         s_lastTriggerReason,
                         s_anomalyCount);
}

std::vector<FlightEvent> FlightRecorder::LastAnomalySnapshot()
{
    std::lock_guard<std::mutex> lk(s_anomalyMutex);
    return s_lastAnomalySnapshot;
}

void FlightRecorder::OnDeadlineKill(const Context* ctx) noexcept
{
    if (!s_autoTriggerEnabled.load(std::memory_order_relaxed)) [[likely]]
    {
        return;
    }

    Cooperator* co = Cooperator::thread_cooperator;
    HandleAnomalyTrigger(FlightTriggerReason::DeadlineExceeded,
                         /*requireAutoEnabled=*/true,
                         co,
                         ctx,
                         FlightEventKind::ContextKill,
                         static_cast<uint64_t>(KillCause::Deadline),
                         0,
                         /*alreadyRecordedIfArmed=*/true,
                         s_lastTriggerReason,
                         s_anomalyCount);
}

void FlightRecorder::OnStallDetected(const Cooperator* co,
                                     const Context* stalledCtx,
                                     int64_t stalledForUs,
                                     int stackDepth) noexcept
{
    const uint64_t durUs = stalledForUs > 0 ? static_cast<uint64_t>(stalledForUs) : 0ULL;
    const uint32_t depth = stackDepth > 0 ? static_cast<uint32_t>(stackDepth) : 0U;

    const bool autoEnabled = s_autoTriggerEnabled.load(std::memory_order_acquire);
    const bool armed = detail::g_flightArmed.load(std::memory_order_acquire);
    if (!autoEnabled && !armed)
    {
        return;
    }

    if (armed)
    {
        WriteDirectEvent(co,
                         stalledCtx,
                         FlightEventKind::StallDetected,
                         durUs,
                         depth,
                         autoEnabled ? kFlightFlagAnomalyTrigger : kFlightFlagNone);
    }

    if (autoEnabled)
    {
        HandleAnomalyTrigger(FlightTriggerReason::StallDetected,
                             /*requireAutoEnabled=*/true,
                             co,
                             stalledCtx,
                             FlightEventKind::StallDetected,
                             durUs,
                             depth,
                             /*alreadyRecordedIfArmed=*/armed,
                             s_lastTriggerReason,
                             s_anomalyCount);
    }
}

uint16_t FlightRecorder::AcquireSlot(FlightRing** ringOut) noexcept
{
    FlightSlotChunk* chunk = &s_inlineSlotChunk;
    size_t baseIndex = 0;
    const size_t startOffset = s_slotCursor.fetch_add(1, std::memory_order_relaxed) % kSlotsPerChunk;

    while (baseIndex < kMaxSlots)
    {
        const size_t chunkOffset = (baseIndex == 0) ? startOffset : 0;
        for (size_t step = 0; step < kSlotsPerChunk; ++step)
        {
            const size_t i = (chunkOffset + step) % kSlotsPerChunk;
            if (baseIndex + i >= kMaxSlots)
            {
                continue;
            }
            FlightSlot& slot = chunk->slots[i];
            if (!slot.claimed.load(std::memory_order_relaxed) &&
                !slot.claimed.exchange(true, std::memory_order_acq_rel))
            {
                const uint32_t idx = static_cast<uint32_t>(baseIndex + i);
                uint32_t prevBound = s_maxSlotBound.load(std::memory_order_relaxed);
                while (idx + 1 > prevBound &&
                       !s_maxSlotBound.compare_exchange_weak(
                           prevBound, idx + 1,
                           std::memory_order_release,
                           std::memory_order_relaxed))
                {
                }

                if (detail::g_flightArmed.load(std::memory_order_relaxed) ||
                    s_autoTriggerEnabled.load(std::memory_order_relaxed))
                {
                    slot.ring.EnsureAllocated();
                }

                if (ringOut)
                {
                    *ringOut = &slot.ring;
                }
                return static_cast<uint16_t>(idx);
            }
        }

        FlightSlotChunk* next = chunk->next.load(std::memory_order_acquire);
        if (!next)
        {
            auto* allocated = new (std::nothrow) FlightSlotChunk();
            if (!allocated)
            {
                if (ringOut) *ringOut = nullptr;
                return kExternalCooperatorId;
            }
            FlightSlotChunk* expected = nullptr;
            if (chunk->next.compare_exchange_strong(
                    expected, allocated,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire))
            {
                next = allocated;
            }
            else
            {
                delete allocated;
                next = expected;
            }
        }
        chunk = next;
        baseIndex += kSlotsPerChunk;
    }

    if (ringOut)
    {
        *ringOut = nullptr;
    }
    return kExternalCooperatorId;
}

void FlightRecorder::ReleaseSlot(uint16_t slot) noexcept
{
    if (slot == kExternalCooperatorId)
    {
        return;
    }
    if (FlightSlot* s = SlotAt(slot))
    {
        s->claimed.store(false, std::memory_order_release);
    }
}

FlightRing* FlightRecorder::RingForSlot(uint16_t slot) noexcept
{
    if (slot == kExternalCooperatorId)
    {
        return nullptr;
    }
    FlightSlot* s = SlotAt(slot);
    return s ? &s->ring : nullptr;
}

#endif // COOP_PERF_MODE > 0

} // end namespace perf
} // end namespace coop
