#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <type_traits>
#include <vector>

#include "coop/perf/counters.h"
#include "coop/work/detail/hw_ticks.h"

namespace coop
{

struct Context;
struct Cooperator;

namespace perf
{

enum class FlightEventKind : uint8_t
{
    ContextResume = 0,
    ContextYield,
    ContextBlock,
    ContextUnblock,
    ContextKill,
    UringSubmit,
    UringCqe,
    SubmissionDrain,
    GridSteal,
    StallDetected,
    UserMarker,
};

inline constexpr const char* FlightEventKindName(FlightEventKind kind) noexcept
{
    switch (kind)
    {
        case FlightEventKind::ContextResume:   return "ctx_resume";
        case FlightEventKind::ContextYield:    return "ctx_yield";
        case FlightEventKind::ContextBlock:    return "ctx_block";
        case FlightEventKind::ContextUnblock:  return "ctx_unblock";
        case FlightEventKind::ContextKill:     return "ctx_kill";
        case FlightEventKind::UringSubmit:     return "uring_submit";
        case FlightEventKind::UringCqe:        return "uring_cqe";
        case FlightEventKind::SubmissionDrain: return "submission_drain";
        case FlightEventKind::GridSteal:       return "grid_steal";
        case FlightEventKind::StallDetected:   return "stall_detected";
        case FlightEventKind::UserMarker:      return "user_marker";
        default:                               return "unknown";
    }
}

enum FlightEventFlags : uint8_t
{
    kFlightFlagNone           = 0,
    kFlightFlagAnomalyTrigger = 1u << 0,
    kFlightFlagDirectSwitch   = 1u << 1,
    kFlightFlagExternalThread = 1u << 2,
};

// Compact 32-byte flight-recorder trace event (two records per 64-byte cache line).
// Stores bare identity values rather than dereferenceable pointers so rings safely outlive
// retired contexts and torn-down cooperators.
//
struct FlightEvent
{
    uint64_t        tsc;          // hardware tick counter (rdtsc on x86-64 / cntvct_el0 on AArch64)
    uintptr_t       contextId;    // Context* identity token, or 0 when on scheduler stack
    uint64_t        arg0;         // event-specific primary payload (KillCause, count, peer, duration)
    uint32_t        arg1;         // event-specific secondary payload (flags, batch size, pending ops)
    uint16_t        cooperatorId; // dense per-cooperator slot index (UINT16_MAX if external thread)
    FlightEventKind kind;         // event classification (1 byte)
    uint8_t         flags;        // FlightEventFlags bitmask
};

static_assert(sizeof(FlightEvent) == 32, "FlightEvent must be exactly 32 bytes");
static_assert(alignof(FlightEvent) <= 32, "FlightEvent alignment must not exceed 32 bytes");
static_assert(std::is_trivially_copyable_v<FlightEvent>, "FlightEvent must be trivially copyable");

inline uint64_t FlightTicks() noexcept
{
    return ::coop::work::detail::HwTicks();
}

inline uint64_t FlightTickFreqHz() noexcept
{
    return ::coop::work::detail::HwTickFreqHz();
}

#if COOP_PERF_MODE > 0
namespace detail
{
// Cache-line-isolated read-mostly arm flag. In steady state when disarmed, every core keeps this
// line in Shared (S) L1d state and pays a single predicted-not-taken branch (~0 cycles) with zero
// cross-modifying code hazards across concurrent cooperators or W^X kernels.
//
alignas(64) extern std::atomic<bool> g_flightArmed;
} // end namespace detail
#endif

// Per-cooperator single-writer seqlock ring buffer (1024 entries = 32 KiB when allocated).
//
// Backing slot storage is lazily allocated on first arm/record so unarmed cooperators pay near-zero
// idle memory. The owning cooperator thread is the sole writer of m_writeSeq, making Record()
// completely atomic-RMW-free (plain relaxed load, odd mark + release fence, four 64-bit relaxed
// word stores, release even store). Cross-thread readers validate [2t + 2, 2(t + N) + 1) bounds
// before and after copying each slot so lapped or in-flight writes are skipped without locking or
// stalling the cooperator.
//
class FlightRing
{
  public:
    static constexpr size_t kCapacity = 1024;
    static constexpr size_t kMask = kCapacity - 1;
    static_assert((kCapacity & kMask) == 0, "FlightRing capacity must be a power of two");

    struct alignas(32) Slot
    {
        std::atomic<uint64_t> words[4];
    };
    static_assert(sizeof(Slot) == sizeof(FlightEvent));

    FlightRing() = default;
    ~FlightRing()
    {
        delete[] m_slots.load(std::memory_order_relaxed);
    }

    FlightRing(const FlightRing&) = delete;
    FlightRing& operator=(const FlightRing&) = delete;

    Slot* EnsureAllocated() noexcept;

    bool IsAllocated() const noexcept
    {
        return m_slots.load(std::memory_order_acquire) != nullptr;
    }

    // Fast atomic-RMW-free write on the owning cooperator thread.
    //
    void Record(const FlightEvent& ev) noexcept
    {
        Slot* slots = m_slots.load(std::memory_order_acquire);
        if (!slots) [[unlikely]]
        {
            slots = EnsureAllocated();
            if (!slots)
            {
                return;
            }
        }

        uint64_t local[4];
        std::memcpy(local, &ev, sizeof(FlightEvent));

        const uint64_t seq = m_writeSeq.load(std::memory_order_relaxed);
        const size_t idx = static_cast<size_t>((seq >> 1) & kMask);

        m_writeSeq.store(seq + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);

        Slot& slot = slots[idx];
        slot.words[0].store(local[0], std::memory_order_relaxed);
        slot.words[1].store(local[1], std::memory_order_relaxed);
        slot.words[2].store(local[2], std::memory_order_relaxed);
        slot.words[3].store(local[3], std::memory_order_relaxed);

        m_writeSeq.store(seq + 2, std::memory_order_release);
    }

    // Decomposed single-writer seqlock steps for deterministic tear-rejection unit testing.
    //
    uint64_t BeginRecord() noexcept
    {
        EnsureAllocated();
        const uint64_t seq = m_writeSeq.load(std::memory_order_relaxed);
        m_writeSeq.store(seq + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        return seq >> 1;
    }

    void StoreRecordWords(uint64_t ticket, const FlightEvent& ev, size_t wordCount = 4) noexcept
    {
        Slot* slots = m_slots.load(std::memory_order_acquire);
        if (!slots)
        {
            return;
        }
        uint64_t local[4];
        std::memcpy(local, &ev, sizeof(FlightEvent));
        Slot& slot = slots[static_cast<size_t>(ticket & kMask)];
        for (size_t i = 0; i < wordCount && i < 4; ++i)
        {
            slot.words[i].store(local[i], std::memory_order_relaxed);
        }
    }

    void EndRecord(uint64_t ticket) noexcept
    {
        m_writeSeq.store((ticket << 1) + 2, std::memory_order_release);
    }

    bool TryReadTicket(uint64_t ticket, FlightEvent& out) const noexcept
    {
        const Slot* slots = m_slots.load(std::memory_order_acquire);
        if (!slots)
        {
            return false;
        }

        const uint64_t minValidSeq = (ticket << 1) + 2;
        const uint64_t overwriteSeq = ((ticket + kCapacity) << 1) + 1;
        const uint64_t s1 = m_writeSeq.load(std::memory_order_acquire);
        if (s1 < minValidSeq || s1 >= overwriteSeq)
        {
            return false;
        }

        const Slot& slot = slots[static_cast<size_t>(ticket & kMask)];
        uint64_t local[4];
        local[0] = slot.words[0].load(std::memory_order_relaxed);
        local[1] = slot.words[1].load(std::memory_order_relaxed);
        local[2] = slot.words[2].load(std::memory_order_relaxed);
        local[3] = slot.words[3].load(std::memory_order_relaxed);

        std::atomic_thread_fence(std::memory_order_acquire);
        const uint64_t s2 = m_writeSeq.load(std::memory_order_relaxed);
        if (s2 >= overwriteSeq)
        {
            return false;
        }

        std::memcpy(&out, local, sizeof(FlightEvent));
        return true;
    }

    size_t AppendSnapshot(std::vector<FlightEvent>& out) const;

    // Advance the session horizon without mutating m_writeSeq so Reset() is safe cross-thread.
    //
    void Reset() noexcept
    {
        const uint64_t cur = m_writeSeq.load(std::memory_order_acquire);
        m_baseTicket.store((cur + 1) >> 1, std::memory_order_release);
    }

    uint64_t TotalRecorded() const noexcept
    {
        const uint64_t completed = m_writeSeq.load(std::memory_order_acquire) >> 1;
        const uint64_t base = m_baseTicket.load(std::memory_order_acquire);
        return completed > base ? (completed - base) : 0;
    }

  private:
    alignas(64) std::atomic<uint64_t> m_writeSeq{0};
    std::atomic<Slot*>                m_slots{nullptr};
    alignas(64) std::atomic<uint64_t> m_baseTicket{0};
};

enum class FlightCaptureMode : uint8_t
{
    // Zero-Overhead Burst Capture Mode: probes remain disarmed (single predicted-not-taken branch
    // on an isolated L1-shared cache line) in steady state. When an anomaly trips, g_flightArmed
    // flips ON across all cooperators for captureWindowUs (and/or postTriggerEvents), snapshots the
    // merged tsc-ordered burst, and self-disarms back to false.
    //
    BurstOnAnomaly = 0,

    // Always-Armed Rolling Ring Freeze Mode: probes stay armed (~2-3 ns seqlock ring write) and
    // immediately snapshot/freeze the pre-anomaly causal ring the instant an anomaly trips.
    //
    RollingRingFreeze = 1,
};

enum class FlightTriggerReason : uint8_t
{
    None = 0,
    Manual = 1,
    DeadlineExceeded = 2,
    StallDetected = 3,
};

struct FlightTriggerConfig
{
    FlightCaptureMode mode = FlightCaptureMode::BurstOnAnomaly;
    bool triggerOnDeadline = true;
    bool triggerOnStall = true;
    uint64_t captureWindowUs = 5000;
    uint32_t postTriggerEvents = 0;
    uint64_t cooldownUs = 0;
    bool freezeDisarms = false;
    std::function<void(std::vector<FlightEvent>&&)> onSnapshot{};
};

class FlightRecorder
{
  public:
    static constexpr uint16_t kExternalCooperatorId = UINT16_MAX;

#if COOP_PERF_MODE > 0

    // Arm flight-recorder probes across all cooperators.
    //
    static void Arm();

    // Disarm flight-recorder probes across all cooperators.
    //
    static void Disarm();

    static bool IsArmed() noexcept
    {
        return detail::g_flightArmed.load(std::memory_order_relaxed);
    }

    // Record an event using the calling cooperator's scheduled context (or 0 on scheduler stack).
    //
    static void Record(FlightEventKind kind,
                       uint64_t arg0 = 0,
                       uint32_t arg1 = 0,
                       uint8_t flags = kFlightFlagNone) noexcept;

    // Record an event attributed explicitly to `ctx` (or 0 when `ctx == nullptr`).
    //
    static void RecordForContext(const Context* ctx,
                                 FlightEventKind kind,
                                 uint64_t arg0 = 0,
                                 uint32_t arg1 = 0,
                                 uint8_t flags = kFlightFlagNone) noexcept;

    // Read a consistent merged tsc-ordered snapshot across all cooperator rings.
    // When maxEvents > 0, retains the most recent maxEvents records.
    //
    static std::vector<FlightEvent> Snapshot(size_t maxEvents = 0);

    // Disarm probes (completing any active burst capture) and return the merged tsc snapshot.
    //
    static std::vector<FlightEvent> DisarmAndSnapshot(size_t maxEvents = 0);

    // Advance all ring session horizons and clear retained anomaly state.
    //
    static void Reset();

    // Sum of events written across all rings since the last Reset().
    //
    static uint64_t TotalRecorded() noexcept;

    // Autonomous anomaly trigger control (KillCause::Deadline, StallDetector, TriggerNow).
    //
    static void EnableAutoTrigger(FlightTriggerConfig config = {});
    static void DisableAutoTrigger();
    static bool IsAutoTriggerEnabled() noexcept
    {
        return s_autoTriggerEnabled.load(std::memory_order_acquire);
    }

    static void TriggerNow(FlightTriggerReason reason = FlightTriggerReason::Manual,
                           uint64_t arg0 = 0,
                           uint32_t arg1 = 0);

    static std::vector<FlightEvent> LastAnomalySnapshot();
    static FlightTriggerReason LastTriggerReason() noexcept
    {
        return s_lastTriggerReason.load(std::memory_order_acquire);
    }
    static uint64_t AnomalyCount() noexcept
    {
        return s_anomalyCount.load(std::memory_order_acquire);
    }

    // Runtime anomaly hooks invoked by Context::Kill(Deadline) and StallDetector::Watch().
    //
    static void OnDeadlineKill(const Context* ctx) noexcept;
    static void OnStallDetected(const Cooperator* co,
                                const Context* stalledCtx,
                                int64_t stalledForUs,
                                int stackDepth) noexcept;

    // Per-cooperator slot management.
    //
    static uint16_t AcquireSlot(FlightRing** ringOut = nullptr) noexcept;
    static void ReleaseSlot(uint16_t slot) noexcept;
    static FlightRing* RingForSlot(uint16_t slot) noexcept;

  private:
    static std::atomic<bool>                s_autoTriggerEnabled;
    static std::atomic<FlightTriggerReason> s_lastTriggerReason;
    static std::atomic<uint64_t>            s_anomalyCount;

#else

    static void Arm() {}
    static void Disarm() {}
    static constexpr bool IsArmed() noexcept { return false; }
    static void Record(FlightEventKind, uint64_t = 0, uint32_t = 0, uint8_t = 0) noexcept {}
    static void RecordForContext(
        const Context*, FlightEventKind, uint64_t = 0, uint32_t = 0, uint8_t = 0) noexcept {}
    static std::vector<FlightEvent> Snapshot(size_t = 0) { return {}; }
    static std::vector<FlightEvent> DisarmAndSnapshot(size_t = 0) { return {}; }
    static void Reset() {}
    static constexpr uint64_t TotalRecorded() noexcept { return 0; }
    static void EnableAutoTrigger(FlightTriggerConfig = {}) {}
    static void DisableAutoTrigger() {}
    static constexpr bool IsAutoTriggerEnabled() noexcept { return false; }
    static void TriggerNow(FlightTriggerReason = FlightTriggerReason::Manual,
                           uint64_t = 0,
                           uint32_t = 0) {}
    static std::vector<FlightEvent> LastAnomalySnapshot() { return {}; }
    static constexpr FlightTriggerReason LastTriggerReason() noexcept
    {
        return FlightTriggerReason::None;
    }
    static constexpr uint64_t AnomalyCount() noexcept { return 0; }
    static void OnDeadlineKill(const Context*) noexcept {}
    static void OnStallDetected(const Cooperator*, const Context*, int64_t, int) noexcept {}
    static constexpr uint16_t AcquireSlot(FlightRing** ringOut = nullptr) noexcept
    {
        if (ringOut) *ringOut = nullptr;
        return kExternalCooperatorId;
    }
    static void ReleaseSlot(uint16_t) noexcept {}
    static constexpr FlightRing* RingForSlot(uint16_t) noexcept { return nullptr; }

#endif
};

} // end namespace perf
} // end namespace coop

// ---------------------------------------------------------------------------
// COOP_FLIGHT_RECORD / COOP_FLIGHT_RECORD_CTX / COOP_FLIGHT_RECORD_CTX_FLAGS
// ---------------------------------------------------------------------------
//
// Mode 0 (DISABLED):   Zero instructions, zero bytes; operands stay unevaluated.
// Mode 1 & 2:          Predicted-not-taken relaxed atomic load on cache-line-isolated
//                      g_flightArmed. Safe for live multi-cooperator auto-triggering and W^X
//                      hosts without cross-modifying code hazards or mprotect syscalls.
//

#if COOP_PERF_MODE == 0

#define COOP_FLIGHT_RECORD(kind, arg0, arg1) \
    do { (void)sizeof(kind); (void)sizeof(arg0); (void)sizeof(arg1); } while (0)

#define COOP_FLIGHT_RECORD_CTX(ctx, kind, arg0, arg1) \
    do { (void)sizeof(ctx); (void)sizeof(kind); (void)sizeof(arg0); (void)sizeof(arg1); } while (0)

#define COOP_FLIGHT_RECORD_CTX_FLAGS(ctx, kind, arg0, arg1, flags) \
    do { (void)sizeof(ctx); (void)sizeof(kind); (void)sizeof(arg0); (void)sizeof(arg1); (void)sizeof(flags); } while (0)

#elif COOP_PERF_MODE == 1 || COOP_PERF_MODE == 2

#define COOP_FLIGHT_RECORD(kind, arg0, arg1) do {                                           \
    if (::coop::perf::detail::g_flightArmed.load(std::memory_order_relaxed)) [[unlikely]]   \
    {                                                                                       \
        ::coop::perf::FlightRecorder::Record(                                               \
            (kind), static_cast<uint64_t>(arg0), static_cast<uint32_t>(arg1));              \
    }                                                                                       \
} while (0)

#define COOP_FLIGHT_RECORD_CTX(ctx, kind, arg0, arg1) do {                                  \
    if (::coop::perf::detail::g_flightArmed.load(std::memory_order_relaxed)) [[unlikely]]   \
    {                                                                                       \
        ::coop::perf::FlightRecorder::RecordForContext(                                     \
            (ctx), (kind), static_cast<uint64_t>(arg0), static_cast<uint32_t>(arg1));       \
    }                                                                                       \
} while (0)

#define COOP_FLIGHT_RECORD_CTX_FLAGS(ctx, kind, arg0, arg1, flags) do {                     \
    if (::coop::perf::detail::g_flightArmed.load(std::memory_order_relaxed)) [[unlikely]]   \
    {                                                                                       \
        ::coop::perf::FlightRecorder::RecordForContext(                                     \
            (ctx), (kind), static_cast<uint64_t>(arg0), static_cast<uint32_t>(arg1),        \
            static_cast<uint8_t>(flags));                                                   \
    }                                                                                       \
} while (0)

#else
#error "COOP_PERF_MODE must be 0, 1, or 2"
#endif
