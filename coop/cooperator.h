#pragma once

#include <atomic>
#include <cassert>
#include <linux/time_types.h>
#include <mutex>
#include <semaphore>

#include "detail/asan_fiber.h"
#include "detail/doorbell.h"
#include "io/wake_ring.h"
#include "detail/embedded_list.h"
#include "detail/memory_order.h"
#include "context.h"
#include "continuation_pool.h"
#include "coordinator.h"
#include "epoch/epoch.h"
#include "cooperator_configuration.h"
#include "cooperator_var.h"
#include "spawn_configuration.h"
#include "detail/submission_entry.h"
#include "launchable.h"
#include "stack_pool.h"
#include "storage_allocator.h"
#include "perf/counters.h"
#include "prng.h"
#include "io/uring.h"
#include "time/now.h"
#include "time/timer_queue.h"
#include "topology.h"

extern "C" void CoopContextEntry(coop::Context* ctx);

namespace coop
{

enum class SchedulerJumpResult
{
    DEFAULT = 0,
    EXITED,
    YIELDED,
    BLOCKED,
    RESUMED,
};

struct Launchable;
struct CooperateHandle;
struct BurstScratchLease;
class CountdownLatch;
class CooperateSubmission;

namespace work { class Grid; struct Participation; }
namespace perf { class FlightRing; }
namespace detail
{
    bool EnterThunk() noexcept;
    void ExitThunk(bool prev) noexcept;
    bool InThunk() noexcept;
    void EnterNoYield(char const* site) noexcept;
    void ExitNoYield() noexcept;
    [[noreturn]] void FailNoYieldViolation(Cooperator const* co, char const* action) noexcept;
}
namespace rcu
{
    struct RetireEntry;
    void Retire(RetireEntry* entry) noexcept;
    void RetireBatch(RetireEntry* head, RetireEntry* tail, size_t count) noexcept;
    size_t PollReclaim() noexcept;
    size_t ReclaimCompleted() noexcept;
    namespace detail
    {
        alignas(64) extern std::atomic<uint64_t> g_rcuGlobalEpoch;
        inline uint64_t GlobalEpochRelaxed() noexcept
        {
            return g_rcuGlobalEpoch.load(std::memory_order_relaxed);
        }
    }
}

static constexpr int COOPERATOR_LIST_REGISTRY = 0;

// A Cooperator manages multiple contexts
//
struct Cooperator : EmbeddedListHookups<Cooperator, int, COOPERATOR_LIST_REGISTRY>
{
    using RegistryList = EmbeddedList<Cooperator, int, COOPERATOR_LIST_REGISTRY>;
    constinit thread_local static Cooperator* thread_cooperator;

    static constexpr size_t LOCAL_STORAGE_SIZE = 4096;

    Cooperator(CooperatorConfiguration const& config = s_defaultCooperatorConfiguration);
    ~Cooperator();

    Context* Scheduled() const noexcept
    {
        return m_scheduled;
    }

    // Run until shutdown has been requested and all contexts, continuations, counted IO and
    // registered completion waits have retired. If only unretirable blocked contexts remain,
    // invoke the shutdown-invariant handler instead of returning or parking indefinitely.
    //
    void Launch();

    // Observation only: useful for diagnostics, never a substitute for publishing a notification.
    detail::WakeTier WakeState() const { return detail::Doorbell::Tier(m_doorbell.Snapshot()); }
    detail::MonitorKind WakeMonitor() const { return m_wakeMonitor; }
    // Live runtime-owned wake contexts, read on the owner thread or after join.
    // Application drain/checkpoint censuses exclude these, independently of parentage.
    size_t WakeContextCount() const { return m_wakeContext ? 1 : 0; }
    bool IsWakeContext(Context const* context) const noexcept
    {
        return context && context == m_wakeContext;
    }
    bool InNotification() const noexcept { return m_inNotification; }
    bool CanPumpSubmissionsInline() const noexcept
    {
        return (m_scheduled == nullptr || IsWakeContext(m_scheduled) || m_inNotification) &&
               m_noYieldDepth == 0;
    }
    bool WakeUsesMsgRing() const { return m_wakeUsesMsgRing; }
    uint64_t WakeCount(detail::WakeTier tier) const { return m_wakeCounts[uint64_t(tier)].load(); }
    uint64_t EventfdWakeWrites() const
    {
        return m_eventfdWakeWrites.load(std::memory_order_acquire);
    }

    // Spawn is an in-context API that code running under a cooperator is allowed to invoke
    // on its own cooperator, as that physical thread has uncontended access to the internals
    //
    // Under the hood 'Submit' is actually channeled into 'Spawn' by the cooperator, so this is
    // actually the entry point for all contexts.
    //
    template<typename Fn>
    bool Spawn(Fn&& fn, Context::Handle* handle = nullptr);

    template<typename Fn>
    bool Spawn(
        SpawnConfiguration const& config,
        Fn&& fn,
        Context::Handle* handle = nullptr);

    // SpawnDeferred initializes a new context identically to Spawn, then queues it as YIELDED on
    // this cooperator without performing an immediate ContextSwitch. Safe inside ThunkScope (Erg,
    // Continuation, Notification).
    //
    template<typename Fn>
    bool SpawnDeferred(Fn&& fn, Context::Handle* handle = nullptr);

    template<typename Fn>
    bool SpawnDeferred(
        SpawnConfiguration const& config,
        Fn&& fn,
        Context::Handle* handle = nullptr);

    // Launch constructs a Launchable on a new context and enters it. Returns LaunchResult:
    // spawned is false only if the context was never created (parent killed, alloc fail).
    // object is non-null only while the Launchable is still running (it yielded).
    // `if (!Launch<T>(...))` means spawn failed — a connection that finishes handshake
    // and exits is spawned, not a failure, so the caller must not close the fd again.
    //
    // The Context* passed to the Launchable constructor is the new context, not Self().
    //
    template<typename T, typename... Args>
    LaunchResult<T> Launch(SpawnConfiguration const&, Context::Handle*, Args&&...);

    template<typename T, typename... Args>
    LaunchResult<T> Launch(SpawnConfiguration const& config, Args&&... args)
    {
        Context::Handle* h = nullptr;
        return Launch<T>(config, h, std::forward<Args&&>(args)...);
    }

    template<typename T, typename... Args>
    LaunchResult<T> Launch(Context::Handle* h, Args&&... args)
    {
        return Launch<T>(s_defaultConfiguration, h, std::forward<Args&&>(args)...);
    }

    template<typename T, typename... Args>
    LaunchResult<T> Launch(Args&&... args)
    {
        Context::Handle* h = nullptr;
        return Launch<T>(s_defaultConfiguration, h, std::forward<Args&&>(args)...);
    }

    // The callable overloads of Cooperate, Submit and SubmitSync borrow an optional
    // allocator for the queue node and its capture. Without one they use nothrow new.
    // Storage refusal returns false before moving the callable. Capture construction
    // can itself throw. Release runs on the target after child join, on the draining
    // thread for queued refusal, or on the submitter if admission closes during enqueue.
    // Target stacks use stackPool independently. Self-Cooperate needs no queue node.
    //
    // Cooperate dispatches work from a cooperative context onto this (possibly different)
    // cooperator. If a CooperateHandle is provided, the handle's signal fires once the target
    // cooperator has attempted to spawn the work — check handle->m_spawnOk for success.
    // The handle does NOT signal work completion; that is the caller's responsibility.
    //
    // For remote calls false means admission failed and the handle is untouched.
    // True means enqueued and the handle will be signaled, including on spawn failure.
    //
    // Must be called from a cooperative context (assert on thread_cooperator).
    // For external-thread dispatch, use Submit.
    //
    template<typename Fn>
    bool Cooperate(Fn&& fn, CooperateHandle* handle = nullptr,
                   SpawnConfiguration const& config = s_defaultConfiguration,
                   StorageAllocator const* storage = nullptr);

    // Caller-owned one-shot storage, queued from any thread. Wait or IsRetired joins
    // completion/cancellation. Refusal completes the slot; accepted work may finish before
    // return. A non-Idle slot is refused with false and left unchanged (it is not reusable).
    bool Cooperate(CooperateSubmission& submission);

    // Submit queues work from an external thread onto this cooperator. The cooperator wakes via
    // eventfd and spawns a context to execute the lambda. True means queued. A later
    // refusal to spawn destroys the callable without invoking it.
    //
    template<typename Fn>
    bool Submit(Fn&& fn, SpawnConfiguration const& config = s_defaultConfiguration,
                StorageAllocator const* storage = nullptr);

    // SubmitSync queues work and blocks the calling thread until the spawned context completes.
    // The caller's lambda lifetime is guaranteed (caller is blocked). Returns false if the
    // cooperator is shutting down before enqueue, or if queued work cannot be spawned and run.
    //
    template<typename Fn>
    bool SubmitSync(Fn&& fn, SpawnConfiguration const& config = s_defaultConfiguration,
                    StorageAllocator const* storage = nullptr);

    // Legacy Submit with pthread_create-style function pointer + void* arg. Wraps to the
    // template Submit internally.
    //
    bool Submit(
        void(*func)(Context*, void*),
        void* arg = nullptr,
        SpawnConfiguration const& config = s_defaultConfiguration);

    // Queue a caller-owned inline notification (entry->m_inline == true) onto this cooperator.
    // Unlike Submit or Cooperate, notifications execute directly on the target's submission drain
    // without heap allocation or spawning a context. Returns false without touching the entry if
    // admission is closed for shutdown; once accepted, either DrainSubmissions or final teardown
    // DrainRemainingSubmissions invokes it.
    //
    bool PostNotification(SubmissionEntry* entry);

    // Queue a caller-owned inline completion/wake notification (entry->m_inline == true) that
    // satisfies an already-admitted wait (such as GuardedPassage, WatchSubscriber, or
    // CountdownLatch). Remains admissible after Shutdown() has been requested so unconditional
    // waits and cleanup paths can complete; refused only after the submission queue is sealed.
    //
    bool PostCompletionNotification(SubmissionEntry* entry);

    void BeginCompletionWait();
    void EndCompletionWait();
    void DrainSubmissions();

    // The scheduler's single "which runnable context runs next" decision. Every site that takes a
    // context off the runnable list goes through here, so the selection policy lives in exactly one
    // place.
    //
    // The default path is the list pop it has always been: m_yielded is a FIFO, so popping the head
    // and pushing the suspending context onto the tail is strict round-robin. m_schedControlled is
    // false unless seeded scheduling was asked for, which makes this a single predictable
    // never-taken branch on an already-hot Cooperator field -- no allocation, no atomic, no syscall,
    // and the PRNG state is not even touched. See CooperatorConfiguration::schedulingMode.
    //
    Context* NextRunnable()
    {
        if (m_schedControlled) [[unlikely]]
        {
            return PickRunnable();
        }
        return m_yielded.Pop();
    }

    // Internal API for passing control to the given context
    //
    void Resume(Context* ctx);

    // The other half of `Yield()` which resumes into the cooperator's code
    //
    void YieldFrom(Context* ctx);

    // Caller-saved preserve_none fast yield path and standard-ABI fallback backing YieldFast().
    //
#if COOP_HAVE_PRESERVE_NONE
    COOP_PRESERVE_NONE bool YieldFastFrom(Context* ctx);
#endif
    bool YieldFastFallbackFrom(Context* ctx);

    // Inline hot-loop cooperative safepoint backing Context::Checkpoint() and coop::Checkpoint().
    // Checks runnable peers and locally queued SQEs immediately on every call while amortizing
    // kernel-mapped ring/submission/timer inspection across directYieldBudget steps.
    //
    bool Checkpoint(Context* ctx)
    {
#if !defined(NDEBUG) || defined(COOP_ENABLE_BURST_CHECKS)
        CheckpointAssertValid(ctx);
#endif
        if (m_yielded.IsEmpty() &&
            !m_uring.HasPendingSubmissions() &&
            m_directYieldsRemaining > 1) [[likely]]
        {
            --m_directYieldsRemaining;
            return false;
        }
        return CheckpointSlow(ctx);
    }

    void Block(Context* ctx);

    void Unblock(Context* ctx, const bool schedule);

    // Shared wake dispatch for a Coordinated waiter, used by every site that wakes one
    // (Coordinator::Release, Signal::Notify): a continuation waiter is queued to fire from the
    // loop's drain (DrainContinuationsPaced); a context waiter is Unblock'd. Routing all wakes here is
    // what makes continuations work with any coordinator-backed primitive, not just one.
    //
    void WakeWaiter(Coordinated* waiter, const bool schedule);

    // Run *all* queued continuations to completion as function calls (no context switch), leaving
    // the pending list empty on return. Iterative, so a continuation that queues another is
    // flattened rather than recursing on the native stack.
    //
    // This is the unconditional contract a caller can rely on: once it returns, no queued
    // continuation survives to fire later. That matters because a detached continuation captures
    // state owned by its registrar (a coordinator, a counter, a stop flag); if the registrar tears
    // that state down believing the queue is drained, a continuation fired afterward reads freed
    // memory. The scheduler loop does NOT call this -- it paces its drain with
    // DrainContinuationsPaced so an always-ready synchronous chain cannot starve io_uring pickup --
    // but every other caller wants the whole queue gone, not a budget-sized prefix of it.
    //
    void DrainContinuations();

    // Scheduler-internal, latency-paced drain: fire at most m_drainBudget continuations, peeking
    // io_uring every m_drainPeekStride to break the instant real completions are pending. Whatever
    // is left rides the next loop iteration, which Polls first -- the bound that turns drain length
    // into bounded completion-pickup latency (see the m_drainBudget / m_drainPeekStride comments).
    //
    // Only the scheduler loop may leave the queue partially drained, because only the scheduler
    // guarantees it will come back and finish it before anything observes the gap. A general caller
    // must use DrainContinuations (full drain); a budget-truncated public drain silently strands
    // continuations, which is the bug this split exists to prevent.
    //
    void DrainContinuationsPaced();

    // Backing store for detached continuations (Coordinator::ContinueDetached). Allocated, fired,
    // and freed on this cooperator's thread, so the pool needs no synchronization. Routed through
    // DetachedContinuationImpl's operator new/delete.
    //
    void* AllocateContinuation(size_t n)
    {
        return m_continuationPool.Allocate(n);
    }

    void FreeContinuation(void* p, size_t n)
    {
        m_continuationPool.Free(p, n);
    }

    // Set (via detail::ThunkScope) while a Thunk -- a Continuation, an Erg, or a Dispatch thunk
    // -- runs on this cooperator so coop::CanYield() reports false in all builds and suspending
    // operations assert at the misuse site in debug builds. See thunk.h.
    //
    bool m_inThunk = false;

    // Opt-in work-sharing participation: null unless this cooperator has joined a work::Grid. Shed()
    // reads it -- with a Grid it sheds a balanced Erg, without one it falls back to Spawn (the
    // "shed = spawn" default). Set by work::Grid::Join; never touched on the scheduler hot path.
    //
    work::Participation* m_participation = nullptr;
    work::Grid* GetGrid() const noexcept;

    // Continuation-drain pacing. The drain otherwise runs the pending list strictly to empty before
    // the scheduler loop returns to its top -- and therefore to the next io_uring Poll. That is
    // ideal for the usual IO-paced chain (each stage waits on a CQE, so the list empties naturally)
    // and it buys bounded native stack depth and I-cache locality for free. The hazard is a chain
    // that re-arms and fires synchronously -- a pipeline stage whose next stage is always ready
    // (buffered data, an already-released coordinator) rather than waiting on a CQE. Such a chain
    // monopolizes the drain and delays the next Poll, inflating the completion-pickup tail latency
    // of unrelated IO on this cooperator: the in-cooperator analogue of reactor starvation.
    //
    // Two cooperating bounds tame it. m_drainPeekStride is the primary, precise control: every that
    // many fired continuations the drain peeks io_uring (a userspace ring read, no syscall) and
    // breaks the instant real completions are pending, so a CQE sitting behind the chain is picked
    // up within a stride rather than waiting out a fixed count. When no IO is pending the peek costs
    // nothing observable and the chain runs on -- a pure synchronous chain pays no spurious breaks.
    // m_drainBudget is the coarse backstop: a hard ceiling that bounds native stack depth and caps a
    // pathological chain that somehow never lets a completion land. The budget alone is a blunt proxy
    // for "is IO waiting?" -- too low wastes Polls on a quiet chain, too high lets a CQE languish; the
    // peek supplies the real signal and the budget just guarantees an upper bound.
    //
    // When the drain breaks with continuations still queued they are runnable now, so the loop's idle
    // branch loops back to Poll (harvesting whatever CQE arrived) and re-drains the remainder -- the
    // chain still makes full progress, interleaved with completion pickup. Stride 0 disables the peek
    // (budget-only); budget 0 disables the ceiling (peek-only); both 0 drains strictly to empty.
    // Single-cooperator state -- read and written only on this thread, no synchronization.
    //
    uint32_t m_drainPeekStride = kDefaultDrainPeekStride;
    uint32_t m_drainBudget = kDefaultDrainBudget;

    static constexpr uint32_t kDefaultDrainPeekStride = 16;
    static constexpr uint32_t kDefaultDrainBudget = 256;

    // Close submission admission and request cancellation of live contexts on the owner thread.
    // This does not satisfy unconditional waits: their producers must still complete them before
    // Launch can return, including waits used by cleanup and attached-child retirement.
    //
    void Shutdown();

    // Configure before Launch, or on this cooperator's owner thread. A null handler selects
    // the default: a best-effort diagnostic to stderr followed by abort. The handler runs on
    // the scheduler thread after shutdown drains every available completion source. It must
    // not block, throw or return; a returning handler falls back to the default. The diagnostic
    // is borrowed for this call and includes the stuck count and available context names.
    //
    using ShutdownInvariantHandler = void (*)(Cooperator&, char const*) noexcept;
    void SetShutdownInvariantHandler(ShutdownInvariantHandler handler) noexcept
    {
        m_shutdownInvariantHandler = handler;
    }

    static void ShutdownAll();

    // Reset the global shutdown state so that new cooperators can register again. All cooperators
    // must have fully exited before this is called. This exists for test harnesses that need to
    // exercise ShutdownAll() without poisoning the global state for subsequent tests.
    //
    static void ResetGlobalShutdown();

    bool IsShuttingDown() const
    {
        return m_shutdown.load(detail::kLoadFlag);
    }

    io::Uring* GetUring()
    {
        return &m_uring;
    }

    // Per-cooperator timer queue (docs/timer_wheel_001.md). A Sleeper registers its absolute
    // deadline and the coordinator to Release on expiry, instead of arming its own kernel timer; the
    // scheduler services the queue and keeps a single IORING_OP_TIMEOUT armed for the nearest
    // deadline. Both run on this cooperator's thread only — no synchronization.
    //
    void RegisterTimer(time::TimerNode* node, int64_t deadlineUs, Coordinator* coord)
    {
        m_timers.Insert(node, deadlineUs, coord);
    }

    void CancelTimer(time::TimerNode* node)
    {
        m_timers.Remove(node);
    }

    // Invoked from io::Handle::Callback when the single per-cooperator deadline timer's CQE arrives.
    // The expiry itself is serviced by the scheduler loop (ServiceExpiredTimers); this only clears
    // the armed flag so the loop re-arms for the next nearest deadline.
    //
    void OnTimerExpired() { m_timerArmed = false; }

    // Whether pure-timer deadlines on this cooperator use the userspace queue (one kernel timer for
    // the nearest deadline) or the default kernel-per-timer path. Selected by
    // CooperatorConfiguration::timerMode. Read by Sleeper to choose its backing.
    //
    bool UsesTimerQueue() const { return m_config.timerMode == TimerMode::UserspaceQueue; }

    // The cooperator clock, in monotonic microseconds. Real CLOCK_MONOTONIC normally; the
    // self-advanced virtual clock under CooperatorConfiguration::virtualTime. All
    // timer-relevant reads (sleep deadlines, timer service, context deadlines) go through
    // here so virtual time is a single seam. NowUsCeil rounds up (the sleep never-early
    // covenant); both are the real reader when virtual time is off.
    //
    int64_t NowUs() const
    {
        return VirtualTime() ? m_virtualNowUs : time::MonotonicMicros();
    }
    int64_t NowUsCeil() const
    {
        return VirtualTime() ? m_virtualNowUs : time::MonotonicMicrosCeil();
    }
    bool VirtualTime() const { return m_config.virtualTime; }
    int64_t VirtualNowUs() const { return m_virtualNowUs; }

    // The cooperator's deterministic PRNG and the seed it was constructed with. In a simulation
    // (CooperatorConfiguration::rngSeed set, alongside virtualTime) all randomness draws from here,
    // so a run is reproducible from Seed(). See prng.h.
    //
    Prng& Rng() { return m_prng; }
    uint64_t Seed() const { return m_seed; }

    // Stall-detection seam. A StallDetector arms this and watches m_stallState from a sibling
    // thread. The state packs a switch generation in the high bits with a running bit in bit 0:
    // every switch INTO a context bumps the generation and sets the bit; every return to the loop
    // (or idle) clears the bit. A context that runs without yielding freezes the value with the
    // bit set -- the watchdog sees an unchanged running state persist past the threshold and reports
    // the stall. Zero cost when unarmed: one predicted-not-taken branch per context switch, the same
    // shape as trackContextCycles. The whole seam compiles to nothing observable until a detector
    // attaches. See stall_detector.h.
    //
    uint64_t StallState() const { return m_stallState.load(std::memory_order_acquire); }
    void ArmStall(bool on) { m_stallArmed.store(on, std::memory_order_relaxed); }

    // Kernel thread id of the thread running Launch(). 0 until Launch() binds. A StallDetector
    // uses it to target the running thread with a capture signal.
    //
    int Tid() const { return m_tid.load(std::memory_order_acquire); }

    // Monotonic count of scheduler-loop iterations — a liveness heartbeat. Advances once per outer
    // loop pass (per work batch / wakeup), so polling it twice tells you the loop is progressing.
    // Unconditional but negligible: one increment per batch, dwarfed by the batch's own work.
    //
    uint64_t Loops() const { return m_loops; }

    void StallEnter()
    {
        if (m_stallArmed.load(std::memory_order_relaxed)) [[unlikely]]
        {
            m_stallState.store((++m_stallGen << 1) | 1u, std::memory_order_release);
        }
    }
    void StallLeave()
    {
        if (m_stallArmed.load(std::memory_order_relaxed)) [[unlikely]]
        {
            m_stallState.store(m_stallGen << 1, std::memory_order_release);
        }
    }

    int CpuId() const { return m_cpuId; }
    int NumaNode() const { return m_numaNode; }

    perf::Counters& GetPerfCounters() { return m_perf; }
    uint16_t FlightSlotId() const noexcept { return m_flightSlot; }
    perf::FlightRing* GetFlightRing() const noexcept { return m_flightRing; }

    epoch::Manager& GetEpochManager() { return m_epochMgr; }

    // Read the epoch watermark. Safe to call cross-thread (atomic load).
    //
    epoch::Epoch GetEpochWatermark() const
    {
        return m_epochWatermarkSlot.load(std::memory_order_acquire)->load(
            std::memory_order_acquire);
    }

    bool IsSeededScheduling() const noexcept { return m_schedControlled; }
    bool IsAdversarial() const noexcept { return m_schedAdversarial; }

    // Non-yielding burst depth and outermost lexical site (active in debug or when
    // COOP_ENABLE_BURST_CHECKS is defined).
    //
    uint32_t NoYieldDepth() const noexcept { return m_noYieldDepth; }
    char const* NoYieldSite() const noexcept { return m_noYieldSite; }

    // Exotic XSTATE dirtiness tracking (coop::reg). ScrubDirtyXState() executes right before
    // the OS thread parks in io_uring so dirty upper ZMM/opmask or AMX tile state never pays a
    // kernel XSAVES/XRSTORS tax across context switches.
    //
    void MarkDirtyXState(uint8_t flags) noexcept { m_dirtyXState |= flags; }
    uint8_t DirtyXState() const noexcept { return m_dirtyXState; }
    uint64_t ActiveTileCfgHash() const noexcept { return m_activeTileCfgHash; }
    void SetActiveTileCfgHash(uint64_t hash) noexcept { m_activeTileCfgHash = hash; }
    void ScrubDirtyXState() noexcept
    {
        if (m_dirtyXState != 0) [[unlikely]]
        {
            ScrubDirtyXStateSlow();
        }
    }

    // Lazily-allocated per-cooperator 64B-aligned L1 burst scratchpad (coop::BurstScratchLease).
    //
    uint8_t* EnsureBurstScratch() noexcept
    {
        if (m_burstScratchBase != nullptr) [[likely]]
        {
            return m_burstScratchBase;
        }
        return AllocateBurstScratchSlow();
    }
    uint8_t* BurstScratchBase() const noexcept { return m_burstScratchBase; }
    size_t BurstScratchCapacity() const noexcept { return m_burstScratchCapacity; }
    size_t BurstScratchOffset() const noexcept { return m_burstScratchOffset; }

    // Userspace QSBR / zero-instruction read-side RCU quiescent-state reporting (coop::rcu).
    // Steady-state cost when no writer has bumped g_rcuGlobalEpoch is one L1-shared load and a
    // predicted-not-taken branch (~0.25 ns, zero stores, zero fences).
    //
    void RcuQuiesce() noexcept
    {
        uint64_t const global = rcu::detail::GlobalEpochRelaxed();
        if (global != m_rcuLocalEpoch) [[unlikely]]
        {
            RcuQuiesceSlow(global);
        }
    }
    size_t RcuPendingCount() const noexcept { return m_rcuRetireCount; }
    int RcuSlotIndex() const noexcept { return m_rcuSlot; }

    const char* GetName() const { return m_name; }

    // Visit all registered cooperators under the registry lock. The callback receives each
    // cooperator pointer. Return false from the callback to stop iteration early.
    //
    template<typename Fn>
    static void VisitRegistry(Fn const& fn)
    {
        std::lock_guard<std::mutex> lock(s_registryMutex);
        s_registry.Visit(fn);
    }

    size_t ContextsCount() const
    {
        return m_contexts.Size();
    }

    // Live contexts excluding daemons (SpawnConfiguration::daemon) — the "real work"
    // count a drain waits to reach zero. Maintained in O(1) on the owning thread via
    // m_liveNonDaemonContexts so both local and cross-thread occupancy checks are O(1).
    //
    size_t NonDaemonContexts() const noexcept
    {
        size_t const live = m_liveNonDaemonContexts.load(std::memory_order_relaxed);
        assert(thread_cooperator != this ||
               (m_contexts.Size() >= m_daemonCount && live == m_contexts.Size() - m_daemonCount));
        return live;
    }

    // Approximate cross-thread read of live non-daemon user contexts on this cooperator.
    // Written exclusively by the owning cooperator thread on non-daemon Context construction and
    // destruction; safe to sample lock-free from any thread.
    //
    size_t LiveUserContextsApprox() const noexcept
    {
        return m_liveNonDaemonContexts.load(std::memory_order_relaxed);
    }

    // Cross-thread-safe check whether external submissions are queued in m_submissionStack.
    //
    bool HasQueuedSubmissionsApprox() const noexcept
    {
        SubmissionEntry* const head = m_submissionStack.load(std::memory_order_relaxed);
        return head != nullptr && head != ClosedSubmissions();
    }

    // True when no non-daemon user contexts exist and no inbound submissions are queued.
    // Safe to call cross-thread for advisory placement / admission decisions.
    //
    bool IsUnoccupiedApprox() const noexcept
    {
        return LiveUserContextsApprox() == 0 && !HasQueuedSubmissionsApprox() && !IsShuttingDown();
    }

    // True when the cooperator scheduler loop currently has zero runnable CPU fibers and is
    // parked inside its idle/IO wait (WaitTiered or WaitAndPoll) awaiting an io_uring CQE or
    // external wakeup. Written exclusively on the idle boundary (zero context-switch overhead) and
    // safe to sample lock-free cross-thread to distinguish IO-wait bubbles from active CPU spin.
    //
    bool IsSchedulerIdleApprox() const noexcept
    {
        return m_schedulerIdle.load(std::memory_order_relaxed) && !IsShuttingDown();
    }

    size_t YieldedCount() const
    {
        return m_yielded.Size();
    }

    // True when at least one other context or continuation is queued to run on this cooperator.
    // O(1) list-sentinel check, unlike YieldedCount() which walks the list. Consulted by
    // io::Handle::DeferSubmit() so an ordinary ring operation only trades its inline completion
    // check for batch-boundary submission when runnable peers exist to form a batch.
    //
    bool HasRunnablePeers() const
    {
        return !m_yielded.IsEmpty() || !m_pendingContinuations.IsEmpty();
    }

    // True when at least one non-wake context or pending continuation is ready to run.
    // Excludes the internal eventfd wake drainer so helper stealers distinguish real runnable
    // application fibers from a sole wake context.
    //
    bool HasRunnableApplicationPeers() const noexcept
    {
        if (!m_pendingContinuations.IsEmpty())
        {
            return true;
        }
        if (m_yielded.IsEmpty())
        {
            return false;
        }
        auto& yielded = const_cast<Context::ContextStateList&>(m_yielded);
        Context* const first = yielded.Peek();
        if (first == m_wakeContext && yielded.Next(first) == nullptr)
        {
            return false;
        }
        return true;
    }

    // True when queued continuations, cross-thread submissions, or pending io_uring SQEs / CQEs /
    // deferred task_work await service on this cooperator (~2-3ns userspace check, zero syscalls).
    //
    bool HasImmediateIoOrSubmissionPressure() const noexcept
    {
        return !m_pendingContinuations.IsEmpty() ||
               m_uring.NeedsPoll() ||
               HasSubmissions(std::memory_order_relaxed);
    }

    // True when runnable peer fibers or immediate IO/submission/continuation work await service.
    //
    bool HasServicePressure() const noexcept
    {
        return !m_yielded.IsEmpty() || HasImmediateIoOrSubmissionPressure();
    }

    size_t BlockedCount() const
    {
        return m_blockedCount;
    }

    template<typename Fn>
    void VisitContexts(Fn const& fn) { m_contexts.Visit(fn); }

    int64_t GetTicks() const { return m_ticks; }

    void SanityCheck();

    // Ideally this would be better protected
    //
    void BoundarySafeKill(Context::Handle*, const bool crossed = false,
                          KillCause cause = KillCause::Kill);

    void PrintContextTree(Context* ctx = nullptr, int indent = 0) ;

    using SubmissionEntry = coop::SubmissionEntry;

  private:
    // Shared logic for entering a newly created context. Handles saving the spawning context's
    // state, setting up the new stack via ContextInit, and switching to it. Used by both Spawn
    // and Launch to eliminate duplication. DeferContext prepares the initial stack frame and
    // enqueues the context onto m_yielded without switching stacks.
    //
    void EnterContext(Context* ctx);
    void DeferContext(Context* ctx);
    void CheckpointAssertValid(Context* ctx);
    [[gnu::noinline, gnu::cold]] bool CheckpointSlow(Context* ctx);

    void HandleCooperatorResumption(const SchedulerJumpResult res);

    // Timer-queue servicing and the single kernel timer. ServiceExpiredTimers releases every sleep
    // whose deadline has passed; ArmNearestTimer keeps one IORING_OP_TIMEOUT armed (or rescheduled
    // via IORING_TIMEOUT_UPDATE) for the nearest deadline after servicing, before any wait. See
    // docs/timer_wheel_001.md.
    //
    void ServiceExpiredTimers();
    void ArmNearestTimer();
    void ArmTimerKernel(int64_t deadlineUs, bool update);

    int64_t rdtsc() const;

    int64_t m_lastRdtsc;
    int64_t m_ticks;

    int m_cpuId{-1};
    int m_numaNode{-1};
    CooperatorConfiguration m_config;
    int64_t m_virtualNowUs{0};

    uint64_t m_seed{0};
    Prng m_prng{};

    // Stall-detection state (see StallEnter/StallLeave). m_stallGen is cooperator-thread-only;
    // m_stallState is the atomic the watchdog reads. Armed only while a StallDetector is attached.
    //
    std::atomic<bool> m_stallArmed{false};
    uint64_t m_stallGen{0};
    std::atomic<uint64_t> m_stallState{0};
    std::atomic<int> m_tid{0};
    uint64_t m_loops{0};

    std::atomic<bool> m_shutdown;
    Context*        m_scheduled;

    // Remaining direct yields before the next one falls back through the cooperator loop to poll
    // io_uring (see CooperatorConfiguration::directYield). Reset to directYieldBudget each time the
    // loop resumes a context; decremented by each direct yield. Unused when directYield is off.
    //
    int m_directYieldsRemaining{0};

    // Seeded-scheduling state (CooperatorConfiguration::schedulingMode). Flattened out of m_config
    // into two bools so the hot-path guards are a single byte test rather than an enum compare
    // against a field the default path otherwise never reads.
    //
    // m_schedControlled gates the selection indirection in NextRunnable; m_schedAdversarial
    // additionally gates the wake-handoff suppression in Unblock. Both are false unless the mode was
    // explicitly requested, by configuration or by environment.
    //
    bool m_schedControlled{false};
    bool m_schedAdversarial{false};

    // splitmix64 state for the selection stream. Advanced exactly once per adversarial selection, so
    // the schedule is a pure function of the seed and the sequence of selections made so far.
    // Integer arithmetic only -- no atomics, no architecture-specific anything.
    //
    uint64_t m_schedState{0};

    uint64_t NextSchedulingRandom()
    {
        uint64_t z = (m_schedState += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }

    // The context the policy picked last, used to keep the next pick away from it (anti-affinity).
    // Compared, never dereferenced: a context that has since exited leaves a stale address here,
    // which at worst makes one selection prefer a different context than it otherwise would.
    //
    Context* m_schedLastRan{nullptr};

    // Out-of-line body of NextRunnable's seeded branch, so the default path's inline cost stays the
    // pop plus one never-taken branch.
    //
    Context* PickRunnable();

    io::Uring       m_uring;

    // Deadline-ordered queue of in-flight sleeps and the bookkeeping for the one kernel timer that
    // backs them. m_timerArmed says whether an IORING_OP_TIMEOUT is in flight; m_timerDeadlineUs is
    // the absolute deadline it is set to; m_timerTs backs the in-flight SQE's timespec (the kernel
    // copies it at submit, so a single member suffices). All cooperator-thread-local.
    //
    time::TimerQueue m_timers;
    bool             m_timerArmed{false};
    int64_t          m_timerDeadlineUs{0};
    struct __kernel_timespec m_timerTs{};

    perf::Counters    m_perf;
    perf::FlightRing* m_flightRing{nullptr};
    uint16_t          m_flightSlot{UINT16_MAX};
    char              m_name[COOPERATOR_NAME_MAX];

    // Cache-line partitioning of the Cooperator's hottest fields. m_sp and the runnable/blocked
    // scheduler lists sit together on the owner-hot cache-line group so context switches, blocks,
    // and wakes stay localized within the first ~1.5 KiB of Cooperator rather than straddling past
    // large inline pools. The inbound submission line below is dirtied by external producer threads
    // on cross-thread submissions, and m_epochWatermark is read cross-thread by peers computing the
    // reclamation horizon. The alignas(64) markers isolate the distinct access groups onto their
    // own lines: owner-hot (m_sp + runnable state), cross-thread-inbound (lock-free submission
    // stack + eventfd wake state), producer-only lifetime guard (m_inFlightPushes), and
    // cross-thread-published (m_epochWatermark).
    //
    alignas(64) void*           m_sp{nullptr};

#if COOP_HAVE_ASAN
    // The bounds of the OS thread stack m_sp points into, resolved when the scheduler loop takes
    // ownership of the thread. AddressSanitizer has to be told the bounds of whichever stack a
    // switch is heading for, and half of every switch heads here — to a thread stack, which unlike
    // a Context has no Segment to read them from.
    //
    detail::StackRegion         m_asanThreadStack{};
#endif

#if COOP_HAVE_TSAN
    void*                       m_tsanThreadFiber{nullptr};
    void*                       m_retiringTsanFiber{nullptr};
#endif

    Context::AllContextsList    m_contexts;
    size_t                      m_daemonCount{0};
    Context::ContextStateList   m_yielded;
    size_t                      m_blockedCount{0};
    Coordinated::List           m_pendingContinuations;
    Context::ContextStateList   m_zombie;

    // Published only immediately before EXITED; no context can yield with this set.
    CooperateSubmission*        m_retiringSubmission{nullptr};

    // Public work must pass the shutdown gate. Completion notifications finish already-admitted
    // Cooperate calls and must still be queued while their caller is shutting down.
    //
    friend class CountdownLatch;
    friend class CooperateSubmission;
    friend struct CooperateSubmissionTestAccess;
    size_t m_completionWaits{0};
    Context* m_wakeContext{nullptr};
    bool m_shutdownKillDone{false};
    bool m_inNotification{false};
    bool m_inFinalSubmissionDrain{false};
    SubmissionEntry* m_drainingSubmissionsHead{nullptr};
    static SubmissionEntry* ClosedSubmissions() noexcept
    {
        return reinterpret_cast<SubmissionEntry*>(uintptr_t{1});
    }
    bool HasSubmissions(std::memory_order order = std::memory_order_acquire) const noexcept
    {
        if (m_drainingSubmissionsHead != nullptr)
        {
            return true;
        }
        SubmissionEntry* const head = m_submissionStack.load(order);
        return head != nullptr && head != ClosedSubmissions();
    }
    SubmissionEntry* PopAllSubmissions() noexcept;
    static SubmissionEntry* ReverseSubmissions(SubmissionEntry* lifo) noexcept;
    bool PushSubmission(SubmissionEntry* entry, bool completionNotification = false);
    void WakeCooperator(char const* site = "Cooperator::WakeCooperator",
                        bool preCountedEventfd = false);
    void InvokeNotification(SubmissionEntry* entry);
    void RefuseSubmission(SubmissionEntry* entry);
    void SpawnFromSubmission(SubmissionEntry* entry);
    void DrainRemainingSubmissions();
    void CloseAndDrainRemainingSubmissions();
    void WaitForInFlightPushes() noexcept;

    ShutdownInvariantHandler m_shutdownInvariantHandler{nullptr};
    void CheckShutdownInvariant(bool shutdownKillDone, Context::Handle const& drainer);
    [[noreturn]] void FailShutdownInvariant(size_t stuck, Context* wakeContext) noexcept;
    bool RetireSubmissionDrainer(bool shutdownKillDone, Context::Handle& drainer);
    void WaitTiered(bool shutdownKillDone, Context::Handle& submissionDrainer);
    detail::Doorbell m_doorbell;
    detail::MonitorKind m_wakeMonitor{detail::MonitorKind::Pause};
    io::WakeRing m_wakeRing;
    bool m_wakeUsesMsgRing{false};
    std::atomic<uint64_t> m_wakeCounts[3]{};
    std::atomic<uint64_t> m_eventfdWakeWrites{0};

    alignas(64) int                     m_submitFd;
    std::atomic<SubmissionEntry*>       m_submissionStack{nullptr};
    std::atomic<bool>                   m_eventfdParked{false};
    std::atomic<bool>                   m_eventfdNotified{false};

    // Tracks producers currently executing PushSubmission / Shutdown wake delivery so Launch()
    // teardown and ~Cooperator() never close m_wakeRing, m_uring, or m_submitFd underneath an
    // in-flight wake after the consumer pops and retires an entry. Isolated onto its own cache
    // line (never read by the consumer in steady state) so a producer's post-push scope exit
    // never invalidates m_submissionStack in the consumer's L1 cache.
    //
    alignas(64) std::atomic<uint32_t>   m_inFlightPushes{0};

    // Minimum pinned epoch across all contexts on this cooperator. Written by the cooperator
    // thread (via epoch::Manager::PublishWatermark) after each pin/unpin. Read cross-thread by
    // epoch::Manager::SafeEpoch() on other cooperators to compute the global reclamation horizon.
    // On its own line so peers' horizon reads do not ping-pong the submission quartet.
    //
    alignas(64) std::atomic<epoch::Epoch> m_epochWatermark{epoch::Epoch::Alive()};

    // The value of m_epochWatermark when it is known to equal the minimum over every pin this
    // cooperator's own Manager (m_epochMgr) can see, because the last writer of the watermark was
    // that Manager's evaluation (or an Exit that restored such a value); Unpinned() when it is not
    // known (any other Manager published, a Manager was destroyed, or a context died holding a
    // pin). Written and read only by m_epochMgr, plus the clears in ~Manager,
    // SetExternalWatermark and Context::~Context. Owner-thread only, on the watermark's line.
    // See coop/epoch/CLAUDE.md.
    //
    epoch::Epoch                        m_epochExact{epoch::Epoch::Alive()};

    // Active context pins on this cooperator, shared across any Manager bound to it. Every live
    // traversal pins Epoch{1}, so a counter suffices to hold the watermark at 1 while traversals
    // overlap; application pins carry arbitrary snapshot epochs and link Context::m_epochState
    // into m_applicationPins so watermark recomputation and SnapshotPins are O(1) in total
    // parked contexts. Kept on the watermark cache line alongside m_epochExact.
    //
    size_t                              m_activeTraversalPins{0};
    epoch::ApplicationPinHeap           m_applicationPins{};

    // Dedicated cache-line-isolated slots in epoch::detail::{WatermarkTable,PublishedPinTable}
    // held for the duration of Launch(). Updated alongside m_epochWatermark and m_localPublishedPins
    // so SafeEpoch() and SnapshotAllApplicationPins() scan contiguous lock-free tables rather than
    // acquiring s_registryMutex and chasing Cooperator addresses.
    //
    std::atomic<std::atomic<epoch::Epoch>*>          m_epochWatermarkSlot{&m_epochWatermark};
    uint32_t                                         m_epochWatermarkSlotIdx{UINT32_MAX};
    bool                                             m_publishedPinsStale{false};
    epoch::Manager*                                  m_epochManagersHead{nullptr};
    epoch::DistinctPinCache                          m_distinctApplicationPins{};
    epoch::detail::PublishedPinSlot                  m_localPublishedPins{};
    std::atomic<epoch::detail::PublishedPinSlot*>    m_publishedPinSlot{&m_localPublishedPins};
    std::atomic<size_t>                              m_liveNonDaemonContexts{0};
    std::atomic<bool>                                m_schedulerIdle{false};

    // Per-cooperator epoch manager. Constructed with this* so it can be a member even before
    // thread_cooperator is set. Declared after the watermark and pin-set fields so its constructor
    // and destructor run while all cooperator-owned epoch tracking structures are valid.
    //
    epoch::Manager                      m_epochMgr;

    // Burst execution, exotic register hygiene, L1 scratchpad, and RCU quiescent-state state.
    // All members below are strictly owner-thread-local; cross-thread RCU scans read the global
    // cache-line-isolated RCU slot table rather than touching Cooperator memory.
    //
    void ScrubDirtyXStateSlow() noexcept;
    uint8_t* AllocateBurstScratchSlow() noexcept;
    void FreeBurstScratch() noexcept;
    void RcuRegister() noexcept;
    void RcuUnregister() noexcept;
    void RcuQuiesceSlow(uint64_t observedHint) noexcept;
    void RcuOffline() noexcept;
    void RcuOnline() noexcept;
    void RcuReclaimCompleted() noexcept;
    void RcuTeardown() noexcept;

    uint8_t                             m_dirtyXState{0};
    uint32_t                            m_noYieldDepth{0};
    char const*                         m_noYieldSite{nullptr};
    uint64_t                            m_activeTileCfgHash{0};
    uint8_t*                            m_burstScratchBase{nullptr};
    size_t                              m_burstScratchCapacity{0};
    size_t                              m_burstScratchOffset{0};
    uint64_t                            m_rcuLocalEpoch{0};
    int                                 m_rcuSlot{-1};
    rcu::RetireEntry*                   m_rcuRetireHead{nullptr};
    rcu::RetireEntry*                   m_rcuRetireTail{nullptr};
    size_t                              m_rcuRetireCount{0};

    friend struct BurstScratchLease;
    friend void detail::EnterNoYield(char const* site) noexcept;
    friend void detail::ExitNoYield() noexcept;
    friend void rcu::Retire(rcu::RetireEntry* entry) noexcept;
    friend void rcu::RetireBatch(
        rcu::RetireEntry* head, rcu::RetireEntry* tail, size_t count) noexcept;
    friend size_t rcu::PollReclaim() noexcept;
    friend size_t rcu::ReclaimCompleted() noexcept;

    // TODO this is a super dirty thing where the context removes itself from the
    // contexts list when it destructs.
    //
    // I don't think this is actually necessary though because Spawn/Launch should always be the
    // place the destruction happens, strictly speaking, but the context-destructing gets
    // super complex as it is right now.
    //
    friend struct TieredWakeTestAccess;
    friend struct EpochWatermarkTestAccess;
    friend struct Context;
    friend class work::Grid;
    friend struct epoch::Manager;
    friend void ::CoopContextEntry(::coop::Context*);

    template<typename T>
    friend struct CooperatorVar;

    // Large owner-thread pools live in the cold tail ahead of m_localStorage so the scheduler's
    // hot control fields stay compact near the base of Cooperator.
    //
    StackPool                   m_stackPool{detail::EffectiveStackPoolConfig(m_config)};
    ContinuationPool            m_continuationPool;

    // Per-cooperator extensible storage for higher layers without
    // coupling the scheduler to those subsystems. Offsets are assigned at static init via
    // CooperatorVarRegistry; access is thread-local cooperator + constant offset.
    //
    alignas(kCooperatorVarAlignment) char m_localStorage[LOCAL_STORAGE_SIZE];

    static std::atomic<bool> s_registryShutdown;
    static std::mutex        s_registryMutex;
    static RegistryList      s_registry;
};

namespace detail
{

struct CompletionWaitGuard
{
    Cooperator* m_co;

    explicit CompletionWaitGuard(Cooperator* co) noexcept : m_co(co)
    {
        assert(m_co != nullptr);
        m_co->BeginCompletionWait();
    }

    ~CompletionWaitGuard()
    {
        m_co->EndCompletionWait();
    }

    CompletionWaitGuard(CompletionWaitGuard const&) = delete;
    CompletionWaitGuard& operator=(CompletionWaitGuard const&) = delete;
};

template<bool Active>
struct ConditionalCompletionWaitGuard
{
    explicit constexpr ConditionalCompletionWaitGuard(Cooperator*) noexcept {}
};

template<>
struct ConditionalCompletionWaitGuard<true> : CompletionWaitGuard
{
    using CompletionWaitGuard::CompletionWaitGuard;
};

} // end namespace detail

inline Context* Self()
{
    return Cooperator::thread_cooperator->Scheduled();
}

inline bool CanYield() noexcept
{
    Cooperator const* co = Cooperator::thread_cooperator;
    return co != nullptr && co->Scheduled() != nullptr &&
           !co->IsWakeContext(co->Scheduled()) &&
           !co->InNotification() &&
           !detail::InThunk() && co->NoYieldDepth() == 0;
}

inline bool Yield()
{
#if !defined(NDEBUG) || defined(COOP_ENABLE_BURST_CHECKS)
    if (Cooperator::thread_cooperator->NoYieldDepth() != 0) [[unlikely]]
    {
        detail::FailNoYieldViolation(Cooperator::thread_cooperator, "Yield");
    }
#endif
    return Self()->Yield();
}

__attribute__((always_inline)) inline bool YieldFast(bool force)
{
#if !defined(NDEBUG) || defined(COOP_ENABLE_BURST_CHECKS)
    if (Cooperator::thread_cooperator->NoYieldDepth() != 0) [[unlikely]]
    {
        detail::FailNoYieldViolation(Cooperator::thread_cooperator, "YieldFast");
    }
#endif
    return Self()->YieldFast(force);
}

__attribute__((always_inline)) inline bool Checkpoint()
{
    Cooperator* const co = Cooperator::thread_cooperator;
#if !defined(NDEBUG) || defined(COOP_ENABLE_BURST_CHECKS)
    if (co->NoYieldDepth() != 0) [[unlikely]]
    {
        detail::FailNoYieldViolation(co, "Checkpoint");
    }
#endif
    return co->Checkpoint(co->Scheduled());
}

inline bool IsKilled()
{
    return Self()->IsKilled();
}

inline bool IsShuttingDown()
{
    return Cooperator::thread_cooperator->IsShuttingDown();
}

inline Cooperator* GetCooperator()
{
    return Cooperator::thread_cooperator;
}

inline io::Uring* GetUring()
{
    return Cooperator::thread_cooperator->GetUring();
}

} // end namespace coop

#include "cooperator.hpp"
