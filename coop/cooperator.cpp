#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <liburing.h>
#include <mutex>
#include <new>
#include <pthread.h>
#include <random>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <sys/syscall.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <spdlog/spdlog.h>

#include "burst.h"
#include "cooperator.h"
#include "rcu.h"
#include "cooperate.h"
#include "cooperate_submission.h"
#include "context_var.h"
#include "detail/context_switch.h"
#include "detail/exception.h"
#include "detail/memory_order.h"
#include "io/descriptor.h"
#include "io/read.h"
#include "launchable.h"
#include "perf/flight_recorder.h"
#include "perf/patch.h"
#include "perf/probe.h"
#include "perf/sampler.h"
#include "signal_stack.h"
#include "detail/timer_tag.h"
#include "time/now.h"
#include "work/grid.h"

namespace coop
{

namespace detail
{
// The current cooperator's "running inside a Thunk" flag (see thunk.h). Single-threaded within a
// cooperator, so a plain bool needs no synchronization; null-safe so RunErg etc. are callable from
// a raw (non-cooperator) thread without tracking.
//
bool EnterThunk() noexcept
{
    auto* co = Cooperator::thread_cooperator;
    if (!co) return false;
    const bool prev = co->m_inThunk;
    co->m_inThunk = true;
    return prev;
}
void ExitThunk(bool prev) noexcept
{
    if (auto* co = Cooperator::thread_cooperator) co->m_inThunk = prev;
}
bool InThunk() noexcept
{
    auto* co = Cooperator::thread_cooperator;
    return co && co->m_inThunk;
}
} // namespace detail

std::atomic<bool>        Cooperator::s_registryShutdown{false};
std::mutex               Cooperator::s_registryMutex;
Cooperator::RegistryList Cooperator::s_registry;

namespace
{

struct InFlightPushGuard
{
    std::atomic<uint32_t>& m_counter;

    explicit InFlightPushGuard(std::atomic<uint32_t>& counter) noexcept
    : m_counter(counter)
    {
        m_counter.fetch_add(1, std::memory_order_seq_cst);
    }

    ~InFlightPushGuard()
    {
        m_counter.fetch_sub(1, std::memory_order_acq_rel);
    }

    InFlightPushGuard(InFlightPushGuard const&) = delete;
    InFlightPushGuard& operator=(InFlightPushGuard const&) = delete;
};

// Spawn destroys its stored callable after the entry body and its exception handler return.
// Keep the guard there so joining children neither holds a body frame nor suspends an exception.
struct SubmittedBodyCleanup
{
    SubmissionEntry* entry;
    bool entered = false;
    bool completed = false;

    ~SubmittedBodyCleanup()
    {
        // Unentered copies belong to the spawn attempt; its refusal path owns their reply.
        if (!entered) return;

        Cooperator::thread_cooperator->Scheduled()->JoinChildren(KillCause::Kill);
        bool const cooperate = (reinterpret_cast<uintptr_t>(entry->m_completion) & 1) != 0;
        auto* completion = cooperate ? nullptr : entry->m_completion;
        auto* completionOk = cooperate ? nullptr : entry->m_completionOk;
        entry->m_destroy(entry);
        if (completionOk) *completionOk = completed;
        if (completion) completion->release();
    }
};

template<typename Fn>
bool SpawnSubmission(Cooperator& owner, SpawnConfiguration const& config, Fn&& fn)
{
    try
    {
        return owner.Spawn(config, std::forward<Fn>(fn));
    }
    catch (...)
    {
        // Construction is synchronous and rolls back its unentered context. An accepted
        // submission still owes its caller the ordinary spawn-failure notification.
        detail::ReportUnhandledException("submission construction");
        return false;
    }
}

bool CooperatorUringLedgerEnabled()
{
    static bool enabled = []() -> bool
    {
        char const* env = getenv("COOP_URING_LEDGER");
        return env && env[0] != '\0' && !(env[0] == '0' && env[1] == '\0');
    }();
    return enabled;
}

void CooperatorUringLedgerPrintf(char const* fmt, ...)
{
    if (!CooperatorUringLedgerEnabled())
    {
        return;
    }

    char buf[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    spdlog::info("{}", buf);
}

void CooperatorLedgerWakeWrite(char const* site, Cooperator const* co, int fd, ssize_t ret)
{
    int err = ret < 0 ? errno : 0;
    CooperatorUringLedgerPrintf(
        "COOP_URING_LEDGER event=WAKE_WRITE site=%s cooperator=%p fd=%d ret=%lld errno=%d",
        site,
        static_cast<void const*>(co),
        fd,
        static_cast<long long>(ret),
        err);
}

void CooperatorLedgerKillCheck(char const* site, Context const* ctx, bool killed)
{
    CooperatorUringLedgerPrintf(
        "COOP_URING_LEDGER event=KILL_CHECK site=%s ctx=%p killed=%d",
        site,
        static_cast<void const*>(ctx),
        killed ? 1 : 0);
}

// Environment resolution for seeded scheduling. A failure found by an adversarial schedule is only
// useful if it can be replayed, and the run that found it is usually not the run someone is sitting
// in front of -- it is a suite run on a build host. So the mode is drivable entirely from the
// environment of an already-built binary, and whenever it is on the resolved seed is reported once
// with the exact environment that reproduces it.
//
//   COOP_SCHED_SEED=<n>            seeded scheduling with that seed
//   COOP_SCHED_SEED=random         seeded scheduling with a derived seed
//   COOP_SCHED_POLICY=adversarial  adversarial selection (implies seeded)
//   COOP_SCHED_POLICY=fifo         round-robin selection, mode otherwise live
//
// Resolution runs once per process, on the first Cooperator construction, and its result is applied
// to every cooperator afterwards. Nothing here executes at all when neither variable is set beyond
// the two getenv calls behind the function-local static.
//
struct SchedulingEnv
{
    bool           present = false;
    SchedulingMode mode = SchedulingMode::Default;
    YieldPolicy    policy = YieldPolicy::Fifo;
    uint64_t       seed = 0;
};

SchedulingEnv const& ResolvedSchedulingEnv()
{
    static SchedulingEnv resolved = []() -> SchedulingEnv
    {
        SchedulingEnv env;

        char const* seedVar = getenv("COOP_SCHED_SEED");
        char const* policyVar = getenv("COOP_SCHED_POLICY");

        if (policyVar && strcmp(policyVar, "adversarial") == 0)
        {
            env.present = true;
            env.mode = SchedulingMode::Seeded;
            env.policy = YieldPolicy::Adversarial;
        }
        else if (policyVar && strcmp(policyVar, "fifo") == 0)
        {
            env.present = true;
            env.mode = SchedulingMode::Seeded;
            env.policy = YieldPolicy::Fifo;
        }

        bool seedGiven = false;
        if (seedVar && seedVar[0] != '\0')
        {
            env.present = true;
            env.mode = SchedulingMode::Seeded;

            if (strcmp(seedVar, "random") != 0)
            {
                env.seed = strtoull(seedVar, nullptr, 0);
                seedGiven = true;
            }
        }

        if (!env.present)
        {
            return env;
        }

        if (!seedGiven)
        {
            // No seed was named, so one is invented -- and immediately reported, because a seed
            // nobody can read is the same as no seeded mode at all.
            //
            std::random_device rd;
            env.seed = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
        }

        char const* policyName = env.policy == YieldPolicy::Adversarial ? "adversarial" : "fifo";
        fprintf(stderr,
                "[coop] seeded scheduling active: policy=%s seed=%llu"
                " (replay: COOP_SCHED_SEED=%llu COOP_SCHED_POLICY=%s)\n",
                policyName,
                static_cast<unsigned long long>(env.seed),
                static_cast<unsigned long long>(env.seed),
                policyName);
        fflush(stderr);

        return env;
    }();

    return resolved;
}

} // end anonymous namespace

Cooperator::Cooperator(CooperatorConfiguration const& config)
: m_lastRdtsc(0)
, m_ticks(0)
, m_config(config)
, m_shutdown(false)
, m_scheduled(nullptr)
, m_uring(config.uring)
, m_name{}
, m_submitFd(-1)
, m_epochMgr(this)
{
    if (config.tieredWake)
    {
        m_wakeUsesMsgRing = m_wakeRing.Prepare();
        m_wakeMonitor = detail::DetectMonitor();
    }
    if (!m_wakeUsesMsgRing)
    {
        m_submitFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        assert(m_submitFd >= 0);
    }
    memcpy(m_name, config.name, sizeof(m_name));

    // Virtual time cannot use kernel timers; force the userspace queue and seed the clock
    // at a fixed non-zero base (a year of microseconds) so deadlines are plausible values.
    //
    m_virtualTime = config.virtualTime;
    if (m_virtualTime)
    {
        m_config.timerMode = TimerMode::UserspaceQueue;
        m_virtualNowUs = 1000000LL * 60 * 60 * 24 * 365;
    }

    // Deterministic PRNG. A non-zero configured seed is used verbatim (reproducible); zero draws a
    // real seed from the OS so production gets a good, distinct stream. Either way Seed() reports
    // the seed actually in effect, so a failing simulation can be replayed from it.
    //
    m_seed = config.rngSeed;
    if (m_seed == 0)
    {
        std::random_device rd;
        m_seed = (static_cast<uint64_t>(rd()) << 32) ^ rd();
        if (m_seed == 0) m_seed = 0x9e3779b97f4a7c15ULL;   // never leave it zero
    }
    m_prng = Prng::Seeded(m_seed);

    // Seeded scheduling: environment overrides configuration, so a suite can be driven without
    // rebuilding. Flattening the decision into two bools here is what keeps the scheduler's
    // selection sites down to a single never-taken branch when the mode is off.
    //
    if (auto const& env = ResolvedSchedulingEnv(); env.present)
    {
        m_config.schedulingMode = env.mode;
        m_config.yieldPolicy = env.policy;
        m_config.schedulingSeed = env.seed;
    }

    m_schedControlled = m_config.schedulingMode == SchedulingMode::Seeded;
    m_schedAdversarial = m_schedControlled && m_config.yieldPolicy == YieldPolicy::Adversarial;
    m_schedState = m_config.schedulingSeed;

    auto& registry = detail::CooperatorVarRegistry::Instance();
    assert(registry.TotalSize() <= LOCAL_STORAGE_SIZE
           && "CooperatorVar registrations exceed LOCAL_STORAGE_SIZE");
    registry.ConstructAll(m_localStorage);

#if COOP_PERF_MODE > 0
    m_flightSlot = perf::FlightRecorder::AcquireSlot(&m_flightRing);
#endif
}

Cooperator::~Cooperator()
{
    // A cooperator may own queued work without ever having entered Launch. Seal admission,
    // return those submissions while completion and local-storage infrastructure is live, and
    // wait for any concurrent producers finishing WakeCooperator before closing descriptors.
    //
    m_shutdown.store(true, std::memory_order_seq_cst);
    if (m_participation)
    {
        m_participation->stealerActive.store(false, std::memory_order_release);
        m_participation->targetCoop.store(nullptr, std::memory_order_release);
        m_participation->owner.store(nullptr, std::memory_order_release);
        m_participation = nullptr;
    }
    CloseAndDrainRemainingSubmissions();
    WaitForInFlightPushes();

    // Destruct cooperator-vars before cooperator's own members. This ensures var destructors
    // can safely reference cooperator infrastructure (epoch manager, uring, etc.).
    //
    detail::CooperatorVarRegistry::Instance().DestructAll(m_localStorage);

    RcuTeardown();
    FreeBurstScratch();

    if (m_submitFd >= 0)
    {
        close(m_submitFd);
    }

    if (m_epochWatermarkSlotIdx != UINT32_MAX)
    {
        auto* slot = m_epochWatermarkSlot.load(std::memory_order_relaxed);
        m_epochWatermark.store(slot->load(std::memory_order_relaxed), std::memory_order_release);
        m_epochWatermarkSlot.store(&m_epochWatermark, std::memory_order_release);

        auto* pinSlot = m_publishedPinSlot.load(std::memory_order_relaxed);
        epoch::detail::CopyPublishedPinSlotLocal(m_localPublishedPins, *pinSlot);
        m_publishedPinSlot.store(&m_localPublishedPins, std::memory_order_release);

        epoch::detail::ReleaseEpochSlots(m_epochWatermarkSlotIdx);
        m_epochWatermarkSlotIdx = UINT32_MAX;
    }

    // The run loop already removed us on exit (the common path); a cooperator destroyed without
    // running never registered. Disconnected() is debug-only now, so check membership by walking the
    // registry -- O(n) in the (small) cooperator count, paid once at teardown.
    //
    std::lock_guard<std::mutex> lock(s_registryMutex);
    if (s_registry.Contains(this))
    {
        s_registry.Remove(this);
    }

#if COOP_PERF_MODE > 0
    if (m_flightSlot != perf::FlightRecorder::kExternalCooperatorId)
    {
        perf::FlightRecorder::ReleaseSlot(m_flightSlot);
        m_flightSlot = perf::FlightRecorder::kExternalCooperatorId;
        m_flightRing = nullptr;
    }
#endif
}

void Cooperator::Shutdown()
{
    InFlightPushGuard inFlight(m_inFlightPushes);
    m_shutdown.store(true, std::memory_order_seq_cst);
    if (m_submissionStack.load(std::memory_order_seq_cst) == ClosedSubmissions())
    {
        return;
    }
    WakeCooperator("Cooperator::Shutdown");
}

void Cooperator::ShutdownAll()
{
    // Close the gate so no new cooperators can register, then take the lock. Any Launch() that
    // beat us to the lock will have registered and be visible in the list; any Launch() that
    // follows will see the flag under the lock and shut itself down.
    //
    s_registryShutdown.store(true, detail::kStoreFlag);

    std::lock_guard<std::mutex> lock(s_registryMutex);
    s_registry.Visit([](Cooperator* co) -> bool
    {
        co->Shutdown();
        return true;
    });
}

void Cooperator::ResetGlobalShutdown()
{
    std::lock_guard<std::mutex> lock(s_registryMutex);
    assert(s_registry.IsEmpty());
    s_registryShutdown.store(false, detail::kStoreFlag);
}

bool Cooperator::Submit(
    void(*func)(Context*, void*),
    void* arg,
    SpawnConfiguration const& config /* = s_defaultConfiguration */)
{
    return Submit([func, arg](Context* ctx) { func(ctx, arg); }, config);
}

bool Cooperator::PostNotification(SubmissionEntry* entry)
{
    assert(entry && entry->m_inline && entry->m_invoke && entry->m_destroy);
    return PushSubmission(entry, false);
}

bool Cooperator::PostCompletionNotification(SubmissionEntry* entry)
{
    assert(entry && entry->m_inline && entry->m_invoke && entry->m_destroy);
    return PushSubmission(entry, true);
}

Cooperator::SubmissionEntry* Cooperator::PopAllSubmissions() noexcept
{
    // PopAllSubmissions and CloseAndDrainRemainingSubmissions are single-consumer owner operations;
    // no producer ever writes ClosedSubmissions(). Guarding against nullptr and ClosedSubmissions()
    // first lets us detach the entire batch wait-free with a single atomic exchange so a flood of
    // concurrent producers can never starve the consumer's CAS loop.
    //
    SubmissionEntry* const current = m_submissionStack.load(std::memory_order_seq_cst);
    if (current == nullptr || current == ClosedSubmissions())
    {
        return nullptr;
    }
    SubmissionEntry* const head =
        m_submissionStack.exchange(nullptr, std::memory_order_seq_cst);
    assert(head != ClosedSubmissions());
    return head;
}

Cooperator::SubmissionEntry* Cooperator::ReverseSubmissions(SubmissionEntry* lifo) noexcept
{
    if (lifo == nullptr || lifo->m_next == nullptr)
    {
        return lifo;
    }
    SubmissionEntry* fifo = nullptr;
    while (lifo != nullptr)
    {
        SubmissionEntry* const next = lifo->m_next;
        lifo->m_next = fifo;
        fifo = lifo;
        lifo = next;
    }
    return fifo;
}

bool Cooperator::PushSubmission(SubmissionEntry* entry, bool completionNotification)
{
    if (!completionNotification && m_shutdown.load(std::memory_order_acquire))
    {
        return false;
    }

    InFlightPushGuard inFlight(m_inFlightPushes);

    // Cache entry metadata before publishing onto m_submissionStack: the instant the CAS succeeds,
    // the consumer thread may pop, invoke, and destroy entry (and even initiate Cooperator
    // shutdown/destruction, kept safe here by InFlightPushGuard). Never dereference entry after
    // the CAS succeeds.
    //
    bool const isInline = entry->m_inline;
    SubmissionEntry* head = m_submissionStack.load(std::memory_order_relaxed);
    for (;;)
    {
        if (head == ClosedSubmissions())
        {
            return false;
        }
        if (!completionNotification && m_shutdown.load(std::memory_order_acquire))
        {
            return false;
        }
        entry->m_next = head;
        if (m_submissionStack.compare_exchange_weak(
                head, entry, std::memory_order_seq_cst, std::memory_order_relaxed))
        {
            break;
        }
    }

    bool shouldWake = true;
    bool preCountedEventfd = false;
    if (!m_config.tieredWake)
    {
        // Dekker store-buffer handshake with the idle WaitAndPoll boundary in Launch():
        // entry was published onto m_submissionStack with seq_cst before reading m_eventfdParked
        // with seq_cst so an active cooperator cannot enter WaitAndPoll without draining entry,
        // while an unparked cooperator pays zero eventfd write syscalls. When parked,
        // m_eventfdNotified coalesces concurrent wakes of the same undrained batch down to a
        // single eventfd write.
        //
        bool const shuttingDown = m_shutdown.load(std::memory_order_acquire);
        if (!shuttingDown && !m_eventfdParked.load(std::memory_order_seq_cst))
        {
            shouldWake = false;
        }
        else if (!shuttingDown && m_eventfdNotified.exchange(true, std::memory_order_seq_cst))
        {
            shouldWake = false;
        }
        else
        {
            if (shuttingDown)
            {
                m_eventfdNotified.store(true, std::memory_order_seq_cst);
            }
            m_eventfdWakeWrites.fetch_add(1, std::memory_order_release);
            preCountedEventfd = true;
        }
    }

    if (shouldWake)
    {
        char const* const site = completionNotification
            ? "Cooperator::PushSubmission.completion"
            : (isInline ? "Cooperator::PushSubmission.inline" : "Cooperator::PushSubmission");
        WakeCooperator(site, preCountedEventfd);
    }
    return true;
}

void Cooperator::WakeCooperator(char const* site, bool preCountedEventfd)
{
    if (m_config.tieredWake)
    {
        auto tier = m_doorbell.Notify();
        if (m_config.wakeDiagnostics)
            m_wakeCounts[uint64_t(tier)].fetch_add(1);
        if (tier != detail::WakeTier::Cold)
            return;
        if (m_wakeUsesMsgRing)
        {
            Cooperator* const sender = Cooperator::thread_cooperator;
            if (sender != nullptr && sender != this && m_wakeRing.TrySendFrom(sender->m_uring))
            {
                return;
            }
            m_wakeRing.Send();
            return;
        }
    }
    if (!preCountedEventfd)
    {
        m_eventfdWakeWrites.fetch_add(1, std::memory_order_release);
    }
    uint64_t val = 1;
    ssize_t ret;
    do
    {
        ret = write(m_submitFd, &val, sizeof(val));
    } while (ret < 0 && errno == EINTR);
    assert(ret == sizeof(val) || (ret < 0 && errno == EAGAIN));
    CooperatorLedgerWakeWrite(site, this, m_submitFd, ret);
}

bool Cooperator::RetireSubmissionDrainer(bool shutdownKillDone, Context::Handle& drainer)
{
    // Live contexts may still be completing unconditional waits or cleanup. Retain the wake
    // source until the drainer is the only context and only its own read remains.
    //
    if (!shutdownKillDone || !drainer || m_completionWaits != 0 || !m_yielded.IsEmpty() ||
        !m_pendingContinuations.IsEmpty() || m_uring.PendingOps() != 1 ||
        m_contexts.Peek() != drainer.m_context || m_contexts.Next(drainer.m_context) != nullptr ||
        drainer.m_context->IsKilled())
        return false;

    // Scheduler-owned cleanup cannot depend on another stack allocation.
    drainer.m_context->KillSelf(KillCause::Kill);
    return true;
}

// A wake service can receive more shutdown writes, but cannot complete an application wait.
// Exclude only its actual blocked read. All other completion sources must drain first; timers
// are separate because their kernel wake is deliberately not counted by PendingOps().
//
void Cooperator::CheckShutdownInvariant(bool shutdownKillDone, Context::Handle const& drainer)
{
    if (!shutdownKillDone || !m_yielded.IsEmpty() || !m_pendingContinuations.IsEmpty() ||
        HasSubmissions(std::memory_order_acquire) || m_completionWaits != 0 ||
        !m_timers.Empty())
        return;

    Context* wakeContext = drainer.m_context;
    bool const wakeBlocked = wakeContext && wakeContext->m_state == SchedulerState::BLOCKED;
    size_t const stuck = m_blockedCount - size_t(wakeBlocked);
    if (stuck && m_uring.PendingOps() <= int(wakeBlocked))
        FailShutdownInvariant(stuck, wakeContext);
}

[[noreturn]] void Cooperator::FailShutdownInvariant(size_t stuck, Context* wakeContext) noexcept
{
    // This frame is allocated only on failure, on the native scheduler stack. Keep the message
    // bounded without allocating or borrowing any context after the handler is invoked.
    //
    char diagnostic[2048];
    size_t used = snprintf(diagnostic, sizeof(diagnostic),
                           "coop: shutdown invariant: %s: %zu stuck context(s)",
                           m_name[0] ? m_name : "[unnamed]", stuck);
    m_contexts.Visit([&](Context* ctx) -> bool
    {
        if (ctx != wakeContext && ctx->m_state == SchedulerState::BLOCKED)
        {
            int written = snprintf(diagnostic + used, sizeof(diagnostic) - used,
                                   "; %s", ctx->GetName());
            if (written > 0)
                used += std::min(size_t(written), sizeof(diagnostic) - used - 1);
        }
        return used < sizeof(diagnostic) - 1;
    });

    // Applications can select an immediate process exit without touching a diagnostic sink.
    // A returning handler cannot authorize abandoning the blocked contexts.
    //
    if (m_shutdownInvariantHandler)
        m_shutdownInvariantHandler(*this, diagnostic);

    // A fatal diagnostic cannot wait on stdio locks, pipe capacity or a remote file system.
    // Pin the descriptor identity before inspecting it. Socket sends have a per-call nonblocking
    // flag; pipes and pseudo-terminals can be reopened with a private nonblocking file description.
    // Skip other sinks rather than risk delaying termination, and never change a shared OFD's flags.
    //
    diagnostic[used++] = '\n';
    int const sink = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 0);
    if (sink >= 0 && send(sink, diagnostic, used, MSG_DONTWAIT | MSG_NOSIGNAL) < 0 &&
        errno == ENOTSOCK)
    {
        char descriptorPath[64], target[64];
        snprintf(descriptorPath, sizeof(descriptorPath), "/proc/self/fd/%d", sink);
        ssize_t const length = readlink(descriptorPath, target, sizeof(target) - 1);
        if (length >= 0)
        {
            target[length] = '\0';
            if (strncmp(target, "pipe:[", 6) == 0 || strncmp(target, "/dev/pts/", 9) == 0)
            {
                int const output = open(descriptorPath, O_WRONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
                sigset_t signals;
                sigemptyset(&signals);
                sigaddset(&signals, SIGPIPE);
                if (output >= 0 && pthread_sigmask(SIG_BLOCK, &signals, nullptr) == 0)
                    (void)write(output, diagnostic, used);
            }
        }
    }
    abort();
}

// Only the final idle boundary uses the tiered protocol. Poll flushes pending native IO
// before user waiting, and each iteration services completions and timer readiness.
void Cooperator::WaitTiered(bool shutdownKillDone, Context::Handle& submissionDrainer)
{
    using detail::WakeTier;
    struct SchedulerIdleScope
    {
        std::atomic<bool>& flag;
        explicit SchedulerIdleScope(std::atomic<bool>& f) noexcept : flag(f)
        {
            flag.store(true, std::memory_order_relaxed);
        }
        ~SchedulerIdleScope() noexcept
        {
            flag.store(false, std::memory_order_relaxed);
        }
    } idleScope(m_schedulerIdle);
    ScrubDirtyXState();
    auto ready = [this, shutdownKillDone, &submissionDrainer]
    {
        RcuQuiesce();
        m_uring.Poll();
        ServiceExpiredTimers();
        if (RetireSubmissionDrainer(shutdownKillDone, submissionDrainer))
            return true;
        CheckShutdownInvariant(shutdownKillDone, submissionDrainer);
        return (shutdownKillDone && m_blockedCount == 0 && m_completionWaits == 0 &&
                m_uring.PendingOps() == 0) ||
               (m_shutdown.load(detail::kLoadFlag) && !shutdownKillDone) ||
               HasSubmissions(std::memory_order_seq_cst) || !m_yielded.IsEmpty() ||
               !m_pendingContinuations.IsEmpty();
    };
    auto waitUntil = [&](uint32_t budgetUs, WakeTier tier)
    {
        auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::microseconds(std::min(budgetUs, uint32_t(100)));
        while (std::chrono::steady_clock::now() < deadline)
        {
            uint64_t expected = m_doorbell.Snapshot();
            if (ready())
                return true;
            if (!m_doorbell.Enter(expected, tier))
                return true;
            if (tier == WakeTier::SemiCold)
                detail::MonitorWait(m_doorbell, (expected & ~uint64_t(3)) | uint64_t(tier),
                                    m_wakeMonitor);
            else
                detail::WakePause();
            m_doorbell.Hot();
        }
        return false;
    };
    if (waitUntil(m_config.wakeHotUs, WakeTier::Hot) ||
        waitUntil(m_config.wakeSemiColdUs, WakeTier::SemiCold))
        return;

    uint64_t expected = m_doorbell.Snapshot();
    if (ready())
        return;
    if (!m_doorbell.Enter(expected, WakeTier::Cold))
        return;
    ScrubDirtyXState();
    RcuOffline();
    m_uring.WaitAndPoll();
    RcuOnline();
    m_doorbell.Hot();
}
void Cooperator::BeginCompletionWait()
{
    assert(thread_cooperator == this);
    ++m_completionWaits;
}

void Cooperator::EndCompletionWait()
{
    assert(thread_cooperator == this && m_completionWaits);
    --m_completionWaits;
}

void Cooperator::InvokeNotification(SubmissionEntry* entry)
{
    struct NotificationScope
    {
        bool& m_flag;
        bool  m_prev;
        explicit NotificationScope(bool& flag) noexcept : m_flag(flag), m_prev(flag)
        {
            m_flag = true;
        }
        ~NotificationScope() { m_flag = m_prev; }
    } scope(m_inNotification);

    Context* const caller = IsWakeContext(m_scheduled) ? nullptr : m_scheduled;
    auto destroy = entry->m_destroy;
    entry->m_invoke(entry, caller);
    // The notification may publish retirement on another cooperator.
    destroy(entry);
}

void Cooperator::DrainSubmissions()
{
    if (m_inFinalSubmissionDrain)
    {
        DrainRemainingSubmissions();
        return;
    }

    if (m_drainingSubmissionsHead == nullptr &&
        !HasSubmissions(std::memory_order_acquire) &&
        !m_eventfdNotified.load(std::memory_order_acquire))
    {
        return;
    }

    // Clear m_eventfdNotified with seq_cst strictly before the seq_cst pop of m_submissionStack:
    // any parked producer pushing after PopAllSubmissions() observes m_eventfdNotified == false
    // and issues a fresh eventfd write, while any producer that coalesced onto an earlier true
    // either pushed before PopAllSubmissions() (and is drained right here) or relies on an
    // in-flight eventfd write that has not yet been consumed.
    //
    if (HasSubmissions(std::memory_order_acquire) ||
        m_eventfdNotified.load(std::memory_order_acquire))
    {
        m_eventfdNotified.store(false, std::memory_order_seq_cst);
        if (SubmissionEntry* fresh = ReverseSubmissions(PopAllSubmissions()))
        {
            auto countSubmissions = [](SubmissionEntry const* p) noexcept -> uint64_t
            {
                uint64_t n = 0;
                for (; p != nullptr; p = p->m_next) ++n;
                return n;
            };
            COOP_FLIGHT_RECORD(perf::FlightEventKind::SubmissionDrain, countSubmissions(fresh), 0);
            if (m_drainingSubmissionsHead == nullptr)
            {
                m_drainingSubmissionsHead = fresh;
            }
            else
            {
                SubmissionEntry* tail = m_drainingSubmissionsHead;
                while (tail->m_next != nullptr)
                {
                    tail = tail->m_next;
                }
                tail->m_next = fresh;
            }
        }
    }

    // Advance m_drainingSubmissionsHead before each callback so an inline notification destructor
    // (such as ~GuardedPassage or ~WatchSubscriber) waiting on a sibling wake later in the same
    // detached batch can pump DrainSubmissions() re-entrantly without deadlocking.
    //
    while (m_drainingSubmissionsHead != nullptr)
    {
        auto* entry = m_drainingSubmissionsHead;
        m_drainingSubmissionsHead = entry->m_next;
        entry->m_next = nullptr;
        if (entry->m_inline)
        {
            InvokeNotification(entry);
            continue;
        }
        SpawnFromSubmission(entry);
    }
}

void Cooperator::RefuseSubmission(SubmissionEntry* entry)
{
    assert(!entry->m_inline);

    if (entry->m_callerOwned)
    {
        static_cast<CooperateSubmission*>(entry)->Finish(CooperateSubmission::Status::Refused);
        return;
    }

    bool const isCooperate = (reinterpret_cast<uintptr_t>(entry->m_completion) & 1) != 0;
    if (isCooperate)
    {
        auto* handle = reinterpret_cast<CooperateHandle*>(
            reinterpret_cast<uintptr_t>(entry->m_completion) & ~uintptr_t(1));

        entry->m_destroy(entry);
        if (handle)
        {
            handle->m_spawnOk = false;
            handle->m_completion.Arrive();
        }
        return;
    }

    // The caller may release its borrowed state as soon as completion is published.
    // Cache the reply pointers and retire callable storage before allowing that handoff.
    auto* completion = entry->m_completion;
    auto* completionOk = entry->m_completionOk;
    entry->m_destroy(entry);
    if (completionOk)
    {
        *completionOk = false;
    }
    if (completion)
    {
        completion->release();
    }
}

void Cooperator::SpawnFromSubmission(SubmissionEntry* entry)
{
    struct ClearNotificationScope
    {
        bool& m_flag;
        bool  m_prev;
        explicit ClearNotificationScope(bool& flag) noexcept : m_flag(flag), m_prev(flag)
        {
            m_flag = false;
        }
        ~ClearNotificationScope() { m_flag = m_prev; }
    } clearScope(m_inNotification);

    if (m_shutdownKillDone)
    {
        RefuseSubmission(entry);
        return;
    }

    if (entry->m_callerOwned)
    {
        auto* submission = static_cast<CooperateSubmission*>(entry);
        bool cancelled;
        {
            std::lock_guard<std::mutex> lock(submission->m_lock);
            cancelled = submission->m_cancelled;
        }
        if (cancelled || m_shutdown.load(detail::kLoadFlag))
        {
            submission->Finish(CooperateSubmission::Status::Refused);
            return;
        }
        bool spawned = SpawnSubmission(*this, entry->m_config, [submission](Context* ctx)
        { submission->Run(ctx); });
        if (!spawned)
            submission->Finish(CooperateSubmission::Status::Refused);
        return;
    }

    bool isCooperate = (reinterpret_cast<uintptr_t>(entry->m_completion) & 1) != 0;

    if (isCooperate)
    {
        auto* handle = reinterpret_cast<CooperateHandle*>(
            reinterpret_cast<uintptr_t>(entry->m_completion) & ~uintptr_t(1));

        bool spawned = SpawnSubmission(*this, entry->m_config,
            [cleanup = SubmittedBodyCleanup{entry}](Context* ctx) mutable
        {
            cleanup.entered = true;
            cleanup.entry->m_invoke(cleanup.entry, ctx);
            cleanup.completed = true;
        });
        if (!spawned)
            entry->m_destroy(entry);

        if (handle)
        {
            handle->m_spawnOk = spawned;
            handle->m_completion.Arrive();
        }
        return;
    }

    auto* completion = entry->m_completion;
    auto* completionOk = entry->m_completionOk;
    bool spawned = SpawnSubmission(*this, entry->m_config,
        [cleanup = SubmittedBodyCleanup{entry}](Context* ctx) mutable
        {
            cleanup.entered = true;
            cleanup.entry->m_invoke(cleanup.entry, ctx);
            cleanup.completed = true;
        });

    if (!spawned)
    {
        // A spawn refusal or throwing constructor still owes its caller completion. Destroy
        // callable storage before publishing failure so the caller can release borrowed state.
        entry->m_destroy(entry);
        if (completionOk)
        {
            *completionOk = false;
        }
        if (completion)
        {
            completion->release();
        }
    }
}

void Cooperator::DrainRemainingSubmissions()
{
    bool const prevFinal = m_inFinalSubmissionDrain;
    m_inFinalSubmissionDrain = true;

    m_eventfdNotified.store(false, std::memory_order_seq_cst);
    if (SubmissionEntry* fresh = ReverseSubmissions(PopAllSubmissions()))
    {
        auto countSubmissions = [](SubmissionEntry const* p) noexcept -> uint64_t
        {
            uint64_t n = 0;
            for (; p != nullptr; p = p->m_next) ++n;
            return n;
        };
        COOP_FLIGHT_RECORD(perf::FlightEventKind::SubmissionDrain, countSubmissions(fresh), 0);
        if (m_drainingSubmissionsHead == nullptr)
        {
            m_drainingSubmissionsHead = fresh;
        }
        else
        {
            SubmissionEntry* tail = m_drainingSubmissionsHead;
            while (tail->m_next != nullptr)
            {
                tail = tail->m_next;
            }
            tail->m_next = fresh;
        }
    }

    while (m_drainingSubmissionsHead != nullptr)
    {
        auto* entry = m_drainingSubmissionsHead;
        m_drainingSubmissionsHead = entry->m_next;
        entry->m_next = nullptr;

        if (entry->m_inline)
        {
            InvokeNotification(entry);
            continue;
        }

        RefuseSubmission(entry);
    }

    m_inFinalSubmissionDrain = prevFinal;
}

void Cooperator::CloseAndDrainRemainingSubmissions()
{
    for (;;)
    {
        DrainRemainingSubmissions();
        SubmissionEntry* expected = nullptr;
        if (m_submissionStack.compare_exchange_strong(
                expected,
                ClosedSubmissions(),
                std::memory_order_seq_cst,
                std::memory_order_acquire))
        {
            return;
        }
        if (expected == ClosedSubmissions())
        {
            return;
        }
    }
}

void Cooperator::WaitForInFlightPushes() noexcept
{
    while (m_inFlightPushes.load(std::memory_order_seq_cst) != 0)
    {
        detail::WakePause();
    }
}

void Cooperator::HandleCooperatorResumption(const SchedulerJumpResult res)
{
    // Charge elapsed time to the context that was running, then mark the cooperator's timestamp
    // for its own accounting. This single rdtsc serves both purposes. It is gated behind
    // trackContextCycles because the rdtsc is the dominant per-resume cost and the ticks it feeds
    // are observability only (see CooperatorConfiguration::trackContextCycles).
    //
    if (m_config.trackContextCycles)
    {
        auto now = rdtsc();
        m_scheduled->m_statistics.ticks += now - m_scheduled->m_lastRdtsc;
        m_lastRdtsc = now;
    }

    switch (res)
    {
        // The point is that this gets called in the other cases
        //
        case SchedulerJumpResult::DEFAULT:
        // This is never used to jump back into the cooperator
        //
        case SchedulerJumpResult::RESUMED:
        {
            assert(false);
        }
        case SchedulerJumpResult::EXITED:
        {
            COOP_PERF_INC(m_perf, perf::Counter::ContextExit);
            Context* exited = m_scheduled;
            if (exited == m_wakeContext)
                m_wakeContext = nullptr;
            size_t stackSize = exited->m_segment.Size();
            // Signal-based diagnostics may interrupt Free(), including after it unmaps the
            // segment. Withdraw the scheduled pointer before its storage stops being readable.
            //
            m_scheduled = nullptr;
            std::atomic_signal_fence(std::memory_order_release);
#if COOP_HAVE_TSAN
            if (m_retiringTsanFiber != nullptr)
            {
                detail::TsanDestroyFiber(m_retiringTsanFiber);
                m_retiringTsanFiber = nullptr;
            }
#endif
            m_stackPool.Free(exited, stackSize);
            auto* submission = m_retiringSubmission;
            m_retiringSubmission = nullptr;
            if (submission)
                submission->Retired();
            break;
        }
        case SchedulerJumpResult::YIELDED:
        {
            COOP_PERF_INC(m_perf, perf::Counter::ContextYield);
            m_scheduled->m_state = SchedulerState::YIELDED;
            m_yielded.Push(m_scheduled);
            break;
        }
        case SchedulerJumpResult::BLOCKED:
        {
            COOP_PERF_INC(m_perf, perf::Counter::ContextBlock);
            m_scheduled->m_state = SchedulerState::BLOCKED;
            m_blockedCount++;
            break;
        }
    }
    m_scheduled = nullptr;
    detail::AssertYieldAllowed(this, "HandleCooperatorResumption");
    assert(m_burstScratchOffset == 0 && "context returned to scheduler with live BurstScratchLease");
    RcuQuiesce();
    StallLeave();
}

void Cooperator::Launch()
{
    bool refused;
    {
        std::lock_guard<std::mutex> lock(s_registryMutex);
        refused = s_registryShutdown.load(detail::kLoadFlag);
        if (refused)
        {
            Shutdown();
        }
        else
        {
            std::atomic<epoch::Epoch>* watermarkSlot = nullptr;
            epoch::detail::PublishedPinSlot* pinSlot = nullptr;
            epoch::detail::AcquireEpochSlots(
                m_epochWatermark.load(std::memory_order_relaxed),
                m_localPublishedPins,
                &m_epochWatermarkSlotIdx,
                &watermarkSlot,
                &pinSlot);
            m_epochWatermarkSlot.store(watermarkSlot, std::memory_order_release);
            m_publishedPinSlot.store(pinSlot, std::memory_order_release);
            s_registry.Push(this);
        }
    }
    if (refused)
    {
        // Work can be admitted before the run thread registers. Refusal still owes completion
        // and destruction, outside the registry lock so callable cleanup can inspect the registry.
        //
        CloseAndDrainRemainingSubmissions();
        WaitForInFlightPushes();
        return;
    }

    // The thread-cooperator binding is valid only for Launch's dynamic extent and is cleared on
    // exit. A stale binding is not a benign leak: thread-identity checks (BoundarySafeKill's
    // boundary detection) compare cooperator addresses against it, and a dead cooperator's
    // address can be reused by a later stack-allocated cooperator on another thread — making a
    // foreign thread misidentify itself as the cooperator's own and race the live scheduler.
    //
    assert(Cooperator::thread_cooperator == nullptr);
    Cooperator::thread_cooperator = this;
    m_tid.store(static_cast<int>(syscall(SYS_gettid)), std::memory_order_release);
    epoch::SetManager(&m_epochMgr);
    RcuRegister();

#if COOP_HAVE_ASAN
    m_asanThreadStack = detail::CurrentThreadStack();
#endif
#if COOP_HAVE_TSAN
    m_tsanThreadFiber = detail::TsanCurrentFiber();
#endif

    // From here on this thread runs context stacks, which are the wrong place for a signal frame to
    // land — they are small, and a handler arriving on a deep one runs off the end into the guard
    // page. Give the thread somewhere else to put those frames for as long as the loop owns it.
    // Handlers still have to be registered with SA_ONSTACK to use it; coop's are (see
    // RegisterOnAltStack), and any the host process installs itself are its own responsibility.
    //
    SignalStack signalStack;

    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, nullptr);

    // Pin this thread to a CPU core. If the config specifies a core, use it; otherwise
    // auto-assign using COOP_CPU_POLICY. COOP_NO_PIN=1 disables pinning.
    //
    if (!PinningDisabled())
    {
        // Capture the inherited affinity before an explicit assignment narrows it.
        //
        auto const& topology = GetTopology();
        int cpu = m_config.cpuAffinity;
        if (cpu < 0)
        {
            cpu = NextRoundRobinCpu();
        }
        if (cpu >= 0 && PinThread(cpu) == 0)
        {
            m_cpuId = cpu;
            m_numaNode = topology.NumaNodeForCpu(cpu);
        }
    }

    m_lastRdtsc = rdtsc();

    m_uring.Init();
    struct UringTeardownGuard
    {
        io::Uring& ring;
        io::WakeRing& wakeRing;
        ~UringTeardownGuard()
        {
            wakeRing.Close();
            ring.Teardown();
        }
    } uringGuard{m_uring, m_wakeRing};

    if (m_wakeUsesMsgRing)
        m_wakeRing.Init(m_uring.RingFd());

    // The eventfd submission service is a runtime daemon, not application work. Submitted
    // children retain their own configuration and remain visible to application drain counts.
    // The eventfd is just another fd with a normal io_uring read — no special-case CQE handling
    // in Poll(). This keeps a CQE-producing wake source in flight even when no user contexts are
    // runnable, so WaitAndPoll() can sleep on submissions instead of spinning.
    //
    Context::Handle submissionDrainer;
    bool const wakeReady =
        m_wakeUsesMsgRing ||
        Spawn(
            {.priority = 0, .stackSize = COOP_DEFAULT_STACK_SIZE, .daemon = true},
            [this](Context* ctx)
            {
                m_wakeContext = ctx;
                ctx->SetName("SubmissionDrainer");

                io::Descriptor desc(io::borrowed, m_submitFd);

                while (true)
                {
                    bool killed = ctx->IsKilled();
                    CooperatorLedgerKillCheck("SubmissionDrainer.while", ctx, killed);
                    if (killed)
                    {
                        break;
                    }

                    uint64_t val;
                    int ret = io::ReadKill(desc, &val, sizeof(val));
                    if (ret == -ECANCELED || ctx->IsKilled())
                    {
                        break;
                    }
                    DrainSubmissions();
                }
            },
            &submissionDrainer);

    // Without its wake reader this backend cannot service accepted submissions.
    // Close admission before draining them as failed, rather than entering an
    // unwakeable scheduler or waiting for a context that never existed.
    if (!wakeReady)
    {
        fprintf(stderr, "coop: submission drainer startup failed\n");
        Shutdown();
    }

    // Check COOP_PERF=1 env var to enable dynamic perf probes at startup (mode 2 only).
    // Static local ensures this runs once even with multiple cooperators.
    //
    static bool envChecked = []{
        const char* perfEnv = getenv("COOP_PERF");
        if (perfEnv && perfEnv[0] == '1') perf::Enable();

        const char* sampleEnv = getenv("COOP_SAMPLE");
        if (sampleEnv)
        {
            int hz = atoi(sampleEnv);
            if (hz > 0) perf::StartSampling(hz);
        }
        return true;
    }();
    (void)envChecked;

    bool shutdownKillDone = false;
    m_shutdownKillDone = false;

    while (wakeReady &&
           (!m_yielded.IsEmpty() || m_blockedCount > 0 || !m_shutdown.load(detail::kLoadFlag)
                                 || !shutdownKillDone
                                 || !m_pendingContinuations.IsEmpty()
                                 || m_uring.PendingOps() > 0
                                 || m_completionWaits > 0))
    {
        ++m_loops;   // scheduler heartbeat (Cooperator::Loops)

        if (HasSubmissions(std::memory_order_acquire))
        {
            DrainSubmissions();
            m_uring.ReapOnly();
            if (!m_pendingContinuations.IsEmpty())
            {
                DrainContinuationsPaced();
            }
        }

        // When shutdown is requested, kill all live contexts from within the cooperator's
        // thread so they can exit naturally. Kill-aware waits wake immediately; unconditional
        // waits retain their completion condition. Idle shutdown diagnoses a wait with no remaining
        // completion source instead of abandoning it or parking forever.
        //
        if (m_shutdown.load(detail::kLoadFlag) && !shutdownKillDone)
        {
            DrainSubmissions();
            shutdownKillDone = true;
            m_shutdownKillDone = true;
            // Kill hooks cannot block, and unscheduled kill delivery only queues
            // waiters. Run on the owner thread without allocating a helper stack.
            m_contexts.Visit(
                [&](Context* c) -> bool
                {
                    if (c != submissionDrainer.m_context && !c->IsKilled())
                        c->KillSelf(KillCause::Kill);
                    return true;
                });

            // Wake the eventfd so any already-completable submission-drainer read is serviced
            // promptly. The read is also kill-aware, so shutdown does not rely on this write
            // racing ahead of the drainer re-arming another read.
            //
            WakeCooperator("Cooperator::Launch.shutdown");
        }

        RetireSubmissionDrainer(shutdownKillDone, submissionDrainer);

        if (m_yielded.IsEmpty())
        {
            RcuQuiesce();
            if (m_rcuRetireHead != nullptr) [[unlikely]]
            {
                RcuReclaimCompleted();
            }
            m_uring.Poll();

            // Release any sleeps whose deadline has passed (the timer CQE, if it fired, was just
            // dispatched by Poll, clearing m_timerArmed). Woken sleepers join the yielded list, so
            // the m_yielded check below picks them up before the loop considers blocking.
            //
            ServiceExpiredTimers();

            if (HasSubmissions(std::memory_order_acquire))
            {
                DrainSubmissions();
                if (!m_pendingContinuations.IsEmpty())
                {
                    DrainContinuationsPaced();
                }
            }

            // If this Poll completed IO that woke a context, schedule it before re-draining a
            // continuation backlog. The backlog is the synchronous chain the CQE-peek broke us out
            // of; the freshly-completed IO is exactly the work that was waiting behind it, and
            // re-draining the chain to its budget ceiling first is what would reintroduce the
            // completion-pickup tail the peek is meant to cut. The queued continuations are not
            // lost — they ride the next iteration's drain, interleaved with the woken context.
            //
            if (!m_yielded.IsEmpty())
            {
                continue;
            }

            // No context woke. Fire continuations queued by this poll's CQEs (and any earlier
            // release) before we consider blocking — they are runnable work, and they may wake
            // contexts of their own. Paced: a budget-truncated remainder rides the next iteration,
            // which Polls first (the m_pendingContinuations guard below loops us back).
            //
            DrainContinuationsPaced();

            if (!m_yielded.IsEmpty())
            {
                continue;
            }

            // A budget-truncated drain left continuations queued. They are runnable now, so loop
            // back to the top to Poll (harvesting any CQE that arrived meanwhile, e.g. an unrelated
            // IO completion that was waiting behind the chain) and fire the next budgeted batch,
            // rather than sleeping with runnable work in hand. This is the half of the bound that
            // turns drain length into bounded completion-pickup latency.
            //
            if (!m_pendingContinuations.IsEmpty())
            {
                continue;
            }

            // Polling and detached cleanup can finish the last external work without waking
            // a context. Retire the drainer now rather than parking on its own eventfd read.
            //
            if (RetireSubmissionDrainer(shutdownKillDone, submissionDrainer))
                continue;

            CheckShutdownInvariant(shutdownKillDone, submissionDrainer);

            // No runnable contexts. Sleep in io_uring until the next CQE instead of spinning.
            // The submission drainer's eventfd read is an ordinary in-flight uring op, so
            // cross-thread Submit() also wakes this path via CQE delivery.
            //
            if ((m_config.tieredWake && !shutdownKillDone) || m_blockedCount > 0 ||
                m_uring.PendingOps() > 0 || m_completionWaits > 0)
            {
                // Virtual time advances to the nearest timer whenever idle, including while
                // real IO is pending. The next iteration services due timers and polls real
                // completions; advancing the clock never synthesizes an IO result. A requeued
                // timer can therefore keep this mode from parking the thread.
                //
                if (m_virtualTime && !m_timers.Empty())
                {
                    int64_t nearest = m_timers.MinDeadlineUs();
                    if (nearest > m_virtualNowUs)
                    {
                        m_virtualNowUs = nearest;
                    }
                    continue;
                }

                if (m_config.tieredWake)
                {
                    WaitTiered(shutdownKillDone, submissionDrainer);
                }
                else
                {
                    // Publish parked state with seq_cst and re-verify that no submission,
                    // runnable work, or unserviced shutdown request arrived before sleeping in
                    // the kernel. Pairs with PushSubmission's seq_cst store/load so busy turns
                    // elide eventfd writes without risking a lost wake.
                    //
                    m_schedulerIdle.store(true, std::memory_order_relaxed);
                    m_eventfdParked.store(true, std::memory_order_seq_cst);
                    if (HasSubmissions(std::memory_order_seq_cst) ||
                        !m_yielded.IsEmpty() ||
                        !m_pendingContinuations.IsEmpty() ||
                        (m_shutdown.load(std::memory_order_seq_cst) && !shutdownKillDone))
                    {
                        m_eventfdParked.store(false, std::memory_order_relaxed);
                        m_schedulerIdle.store(false, std::memory_order_relaxed);
                        DrainSubmissions();
                        if (!m_pendingContinuations.IsEmpty())
                        {
                            DrainContinuationsPaced();
                        }
                        continue;
                    }
                    ScrubDirtyXState();
                    RcuOffline();
                    m_uring.WaitAndPoll();
                    RcuOnline();
                    m_eventfdParked.store(false, std::memory_order_relaxed);
                    m_schedulerIdle.store(false, std::memory_order_relaxed);
                }
                continue;
            }

            if (m_shutdown.load(detail::kLoadFlag))
            {
                continue;
            }
        }

        int remainingIterations = 16;
        while (remainingIterations && !m_yielded.IsEmpty())
        {
            COOP_PERF_INC(m_perf, perf::Counter::SchedulerLoop);
            remainingIterations--;

            auto* ctx = NextRunnable();
            bool const wasLoneRunnable = m_yielded.IsEmpty();
            Resume(ctx);

            // Was anything already runnable going into this reap? If not, and the reap then wakes a
            // context, that context is a fresh IO completion with nothing ahead of it -- and it
            // should be resumed before the continuation backlog is re-drained, the same
            // woken-context-first ordering the idle branch above uses. Re-draining a full budget of
            // a synchronous chain here is exactly what strands a just-completed IO behind it: the
            // resume-batch twin of the idle-branch completion-pickup tail.
            //
            bool hadRunnable = !m_yielded.IsEmpty();

            // Service deferred kernel task_work / CQ overflow immediately via Poll() so
            // DEFER_TASKRUN completions and readiness watchers wake on the very next scheduler
            // step, and flush deferred SQEs right away when no peer was waiting behind ctx
            // (wasLoneRunnable). Otherwise drain any already-materialized CQEs in userspace via
            // ReapIfReady() without calling io_uring_submit(), preserving 16-resume SQE batching
            // across runnable peers.
            //
            if (m_uring.NeedsKernelEnter() ||
                (wasLoneRunnable && m_uring.HasPendingSubmissions()))
            {
                m_uring.Poll();
            }
            else
            {
                m_uring.ReapIfReady(m_perf);
            }

            if (HasSubmissions(std::memory_order_acquire))
            {
                DrainSubmissions();
                if (!m_pendingContinuations.IsEmpty())
                {
                    DrainContinuationsPaced();
                }
                if (!m_yielded.IsEmpty())
                {
                    break;
                }
            }

            // Fire continuations after this iteration's reap -- but defer that drain for the
            // lone-wake case just described, letting the loop circle back to resume the woken
            // context first. Whenever a backlog already existed the drain proceeds as before, so a
            // continuation chain is never starved by a steady stream of context wakes: the
            // per-iteration drain still fires, bounded by the op budget. A deferred backlog is not
            // dropped -- it rides a later iteration (or the idle branch) once the freshly woken
            // context has had its turn.
            //
            if (hadRunnable || m_yielded.IsEmpty())
            {
                DrainContinuationsPaced();
            }
        }

        // Batch boundary: when runnable contexts remain (!m_yielded.IsEmpty()), the next outer
        // iteration bypasses the idle branch above. Flush accumulated deferred SQEs, harvest
        // pending completions (including COOP_TASKRUN / DEFER_TASKRUN task_work), and service due
        // timers only when work is actually present, keeping pure compute/coordinator batches free
        // of cross-TU Poll calls and syscalls while bounding IO and timer latency to at most one
        // 16-resume batch. When m_yielded is empty, the outer loop wraps directly into the idle
        // branch's Poll() and ServiceExpiredTimers(), avoiding a duplicate back-to-back Poll.
        //
        if (!m_yielded.IsEmpty())
        {
            if (m_uring.NeedsPoll())
            {
                m_uring.Poll();
            }
            if (!m_timers.Empty())
            {
                ServiceExpiredTimers();
            }
        }
    }

    RcuUnregister();
    epoch::SetManager(nullptr);

    // Seal submission admission, signal any SubmitSync callers that raced loop exit, and wait for
    // any in-flight producers to finish WakeCooperator before UringTeardownGuard closes m_wakeRing.
    //
    CloseAndDrainRemainingSubmissions();
    WaitForInFlightPushes();

    if (m_epochWatermarkSlotIdx != UINT32_MAX)
    {
        auto* slot = m_epochWatermarkSlot.load(std::memory_order_relaxed);
        m_epochWatermark.store(slot->load(std::memory_order_relaxed), std::memory_order_release);
        m_epochWatermarkSlot.store(&m_epochWatermark, std::memory_order_release);

        auto* pinSlot = m_publishedPinSlot.load(std::memory_order_relaxed);
        epoch::detail::CopyPublishedPinSlotLocal(m_localPublishedPins, *pinSlot);
        m_publishedPinSlot.store(&m_localPublishedPins, std::memory_order_release);

        epoch::detail::ReleaseEpochSlots(m_epochWatermarkSlotIdx);
        m_epochWatermarkSlotIdx = UINT32_MAX;
    }

    {
        std::lock_guard<std::mutex> lock(s_registryMutex);
        s_registry.Remove(this);
    }

    m_tid.store(0, std::memory_order_release);
#if COOP_HAVE_TSAN
    m_tsanThreadFiber = nullptr;
#endif
    Cooperator::thread_cooperator = nullptr;
}

void Cooperator::YieldFrom(Context* ctx)
{
    detail::AssertYieldAllowed(this, "Yield");
    assert(m_burstScratchOffset == 0 && "context switch with live BurstScratchLease");
    COOP_FLIGHT_RECORD_CTX(ctx, perf::FlightEventKind::ContextYield,
                           reinterpret_cast<uintptr_t>(ctx),
                           static_cast<uint32_t>(m_directYieldsRemaining));

    // Direct-yield fastpath: when another context is already runnable, switch straight into it
    // instead of trampolining back through the cooperator loop (which would cost a second switch
    // plus HandleCooperatorResumption). The yielding context takes the place the loop would have
    // given it -- pushed onto the yielded list -- and the next runnable is resumed directly.
    //
    // directYieldBudget is the quiet-ring bound: how many direct switches may pass before one falls
    // back through the loop when no IO is pending.
    //
    if (m_config.directYield && m_directYieldsRemaining > 0 && !m_yielded.IsEmpty())
    {
        // IO governor. Keeping execution on the direct-switch fastpath without visiting the
        // scheduler loop would otherwise leave queued SQEs unsubmitted (a timer never arms) and
        // task_work completions undelivered until the budget expires. Enter inline when work is
        // pending: a real Poll submits queued
        // SQEs AND reaps completions in one io_uring_enter (the enter runs task_work, materializing
        // the completions the same call reaps -- the harvest rides the submit for free).
        //
        // Submissions are urgent and cheap to detect: an unsubmitted SQE is work that has not STARTED,
        // strictly worse than a completion merely waiting, and HasPendingSubmissions is a field read,
        // so check it EVERY yield. Completions (and cross-thread submissions handed in via
        // m_submissionStack, acquire-ordered to match the loop) are lazier -- the work already
        // happened, and the submit-enter harvests task_work anyway -- so only SAMPLE those reads once
        // every kStride yields (a power of two, so the gate is a bitmask). After entering, clamp the
        // budget to ioPresentLimit so a steady completion stream keeps polling promptly.
        // ioPresentLimit == 0 disables the governor (pure count budget) for a known-CPU-bound workload.
        //
        constexpr int kStride = 4;
        if (m_config.ioPresentLimit > 0)
        {
            const bool sample = (m_directYieldsRemaining & (kStride - 1)) == 0;
            if (m_uring.HasPendingSubmissions() ||
                (sample && (m_uring.HasPendingCompletions() ||
                            HasSubmissions(std::memory_order_acquire))))
            {
                m_uring.Poll();

                if (m_directYieldsRemaining > m_config.ioPresentLimit)
                    m_directYieldsRemaining = m_config.ioPresentLimit;
            }
        }

        if (m_directYieldsRemaining == 0)
        {
            ctx->m_fastSaved = false;
            void* targetSp = m_sp;
            COOP_ASAN_SWITCH_BEGIN(m_asanThreadStack);
            COOP_TSAN_SWITCH(m_tsanThreadFiber);
            auto ret = ContextSwitch(&ctx->m_sp, targetSp,
                                     static_cast<int>(SchedulerJumpResult::YIELDED));
            COOP_ASAN_SWITCH_END();
            assert(static_cast<SchedulerJumpResult>(ret) == SchedulerJumpResult::RESUMED);
            return;
        }

        --m_directYieldsRemaining;

        Context* next = NextRunnable();

        if (m_config.trackContextCycles)
        {
            auto now = rdtsc();
            ctx->m_statistics.ticks += now - ctx->m_lastRdtsc;
            next->m_lastRdtsc = now;
        }

        ctx->m_state = SchedulerState::YIELDED;
        m_yielded.Push(ctx);

        RcuQuiesce();

        next->m_state = SchedulerState::RUNNING;
        m_scheduled = next;
        StallEnter();
        COOP_FLIGHT_RECORD_CTX_FLAGS(next, perf::FlightEventKind::ContextResume,
                                     reinterpret_cast<uintptr_t>(ctx),
                                     static_cast<uint32_t>(m_directYieldsRemaining),
                                     perf::kFlightFlagDirectSwitch);

        void* nextSp = next->m_sp;
        bool const targetFast = next->m_fastSaved;
        next->m_fastSaved = false;
        ctx->m_fastSaved = false;
        COOP_ASAN_SWITCH_BEGIN(detail::StackOf(next));
        COOP_TSAN_SWITCH(next->m_tsanFiber);
        auto ret = ContextSwitchTo(&ctx->m_sp, nextSp,
                                   static_cast<int>(SchedulerJumpResult::RESUMED),
                                   targetFast);
        COOP_ASAN_SWITCH_END();
        assert(static_cast<SchedulerJumpResult>(ret) == SchedulerJumpResult::RESUMED);
        return;
    }

    ctx->m_fastSaved = false;
    void* targetSp = m_sp;
    COOP_ASAN_SWITCH_BEGIN(m_asanThreadStack);
    COOP_TSAN_SWITCH(m_tsanThreadFiber);
    auto ret = ContextSwitch(&ctx->m_sp, targetSp, static_cast<int>(SchedulerJumpResult::YIELDED));
    COOP_ASAN_SWITCH_END();
    assert(static_cast<SchedulerJumpResult>(ret) == SchedulerJumpResult::RESUMED);
}

bool Cooperator::YieldFastFallbackFrom(Context* ctx)
{
    detail::AssertYieldAllowed(this, "YieldFast");
    assert(m_burstScratchOffset == 0 && "context switch with live BurstScratchLease");

    if (m_config.directYield && m_directYieldsRemaining > 0 && m_yielded.IsEmpty() &&
        !m_schedControlled && !m_uring.NeedsPoll() &&
        !HasSubmissions(std::memory_order_acquire) &&
        m_pendingContinuations.IsEmpty() && m_timers.Empty() &&
        !m_shutdown.load(detail::kLoadFlag))
    {
        --m_directYieldsRemaining;
        RcuQuiesce();
        StallEnter();
        return false;
    }

    ++ctx->m_statistics.yields;
    YieldFrom(ctx);
    return true;
}

#if COOP_HAVE_PRESERVE_NONE
COOP_PRESERVE_NONE bool Cooperator::YieldFastFrom(Context* ctx)
{
    detail::AssertYieldAllowed(this, "YieldFast");
    assert(m_burstScratchOffset == 0 && "context switch with live BurstScratchLease");

    if (m_config.directYield && m_directYieldsRemaining > 0)
    {
        if (m_yielded.IsEmpty())
        {
            if (!m_schedControlled &&
                !m_uring.NeedsPoll() &&
                !HasSubmissions(std::memory_order_acquire) &&
                m_pendingContinuations.IsEmpty() &&
                m_timers.Empty() &&
                !m_shutdown.load(detail::kLoadFlag))
            {
                --m_directYieldsRemaining;
                RcuQuiesce();
                StallEnter();
                return false;
            }
        }
        else
        {
            ++ctx->m_statistics.yields;
            COOP_FLIGHT_RECORD_CTX(ctx, perf::FlightEventKind::ContextYield,
                                   reinterpret_cast<uintptr_t>(ctx),
                                   static_cast<uint32_t>(m_directYieldsRemaining));

            constexpr int kStride = 4;
            if (m_config.ioPresentLimit > 0)
            {
                const bool sample = (m_directYieldsRemaining & (kStride - 1)) == 0;
                if (m_uring.HasPendingSubmissions() ||
                    (sample && (m_uring.HasPendingCompletions() ||
                                HasSubmissions(std::memory_order_acquire))))
                {
                    m_uring.Poll();

                    if (m_directYieldsRemaining > m_config.ioPresentLimit)
                        m_directYieldsRemaining = m_config.ioPresentLimit;
                }
            }

            if (m_directYieldsRemaining > 0)
            {
                --m_directYieldsRemaining;

                Context* next = NextRunnable();

                if (m_config.trackContextCycles)
                {
                    auto now = rdtsc();
                    ctx->m_statistics.ticks += now - ctx->m_lastRdtsc;
                    next->m_lastRdtsc = now;
                }

                ctx->m_state = SchedulerState::YIELDED;
                m_yielded.Push(ctx);

                RcuQuiesce();

                next->m_state = SchedulerState::RUNNING;
                m_scheduled = next;
                StallEnter();
                COOP_FLIGHT_RECORD_CTX_FLAGS(next, perf::FlightEventKind::ContextResume,
                                             reinterpret_cast<uintptr_t>(ctx),
                                             static_cast<uint32_t>(m_directYieldsRemaining),
                                             perf::kFlightFlagDirectSwitch);

                void* nextSp = next->m_sp;
                int const targetFast = next->m_fastSaved ? 1 : 0;
                next->m_fastSaved = false;
                ctx->m_fastSaved = true;
                COOP_ASAN_SWITCH_BEGIN(detail::StackOf(next));
                COOP_TSAN_SWITCH(next->m_tsanFiber);
                auto ret = ContextSwitchFast(&ctx->m_sp, nextSp,
                                             static_cast<int>(SchedulerJumpResult::RESUMED),
                                             targetFast);
                COOP_ASAN_SWITCH_END();
                assert(static_cast<SchedulerJumpResult>(ret) == SchedulerJumpResult::RESUMED);
                return true;
            }

            void* targetSp = m_sp;
            ctx->m_fastSaved = true;
            COOP_ASAN_SWITCH_BEGIN(m_asanThreadStack);
            COOP_TSAN_SWITCH(m_tsanThreadFiber);
            auto ret = ContextSwitchFast(&ctx->m_sp, targetSp,
                                         static_cast<int>(SchedulerJumpResult::YIELDED),
                                         0 /* targetFast */);
            COOP_ASAN_SWITCH_END();
            assert(static_cast<SchedulerJumpResult>(ret) == SchedulerJumpResult::RESUMED);
            return true;
        }
    }

    ++ctx->m_statistics.yields;
    COOP_FLIGHT_RECORD_CTX(ctx, perf::FlightEventKind::ContextYield,
                           reinterpret_cast<uintptr_t>(ctx),
                           static_cast<uint32_t>(m_directYieldsRemaining));

    void* targetSp = m_sp;
    ctx->m_fastSaved = true;
    COOP_ASAN_SWITCH_BEGIN(m_asanThreadStack);
    COOP_TSAN_SWITCH(m_tsanThreadFiber);
    auto ret = ContextSwitchFast(&ctx->m_sp, targetSp,
                                 static_cast<int>(SchedulerJumpResult::YIELDED),
                                 0 /* targetFast */);
    COOP_ASAN_SWITCH_END();
    assert(static_cast<SchedulerJumpResult>(ret) == SchedulerJumpResult::RESUMED);
    return true;
}
#endif

bool Cooperator::CheckpointSlow(Context* ctx)
{
#if !defined(NDEBUG) || defined(COOP_ENABLE_BURST_CHECKS)
    CheckpointAssertValid(ctx);
#endif
    if (m_config.directYield && !m_schedControlled && m_yielded.IsEmpty() &&
        !m_uring.NeedsPoll() && !HasSubmissions(std::memory_order_acquire) &&
        m_pendingContinuations.IsEmpty() && m_timers.Empty() &&
        !m_shutdown.load(detail::kLoadFlag))
    {
        if (m_config.directYieldBudget > 0)
        {
            m_directYieldsRemaining = m_config.directYieldBudget;
            ++m_loops;
            RcuQuiesce();
            StallEnter();
            return false;
        }
    }

    ++ctx->m_statistics.yields;
    ctx->m_currentPriority = ctx->m_priority;
    YieldFrom(ctx);
    return true;
}

Context* Cooperator::PickRunnable()
{
    if (!m_schedAdversarial)
    {
        // Seeded but round-robin: the control arm. The mode is live -- the seed was resolved and
        // reported -- but the order is the one the default path produces, so anything that changes
        // between "mode off" and "mode on, fifo" is the mode's own plumbing and not its policy.
        //
        Context* ctx = m_yielded.Pop();
        m_schedLastRan = ctx;
        return ctx;
    }

    const size_t count = m_yielded.Size();
    if (count == 0)
    {
        return nullptr;
    }

    // Draw uniformly from the runnable set. One PRNG step per selection, taken before the
    // anti-affinity adjustment below, so the stream advances the same way regardless of which
    // context happens to have run last -- that is what makes the schedule a function of the seed and
    // the selection history alone.
    //
    size_t index = static_cast<size_t>(NextSchedulingRandom() % count);

    auto it = m_yielded.begin();
    for (size_t i = 0; i < index; ++i)
    {
        ++it;
    }

    // Anti-affinity: never hand control back to whoever just had it while somebody else could look
    // at the state they left behind. Stepping to the neighbour (wrapping to the head) keeps the
    // choice deterministic.
    //
    if (count > 1 && *it == m_schedLastRan)
    {
        ++it;
        if (it == m_yielded.end())
        {
            it = m_yielded.begin();
        }
    }

    Context* ctx = *it;
    m_yielded.Remove(ctx);
    m_schedLastRan = ctx;
    return ctx;
}

void Cooperator::Resume(Context* ctx)
{
    // We must be running this from "within" the cooperator vs with a running context
    //
    assert(!m_scheduled);
    assert(ctx->m_state == SchedulerState::YIELDED);
    assert(m_burstScratchOffset == 0 && "context resume with live BurstScratchLease");

    ctx->m_state = SchedulerState::RUNNING;
    m_scheduled = ctx;
    StallEnter();

    // A fresh resume from the loop means io_uring was just polled (the loop polls at every batch
    // boundary and before idling), so the direct-yield budget refills here. The chain of direct
    // yields the resumed context may start is then bounded until control returns to the loop.
    //
    m_directYieldsRemaining = m_config.directYield ? m_config.directYieldBudget : 0;

    COOP_PERF_INC(m_perf, perf::Counter::ContextResume);
    COOP_FLIGHT_RECORD_CTX(ctx, perf::FlightEventKind::ContextResume,
                           reinterpret_cast<uintptr_t>(ctx),
                           static_cast<uint32_t>(!m_yielded.IsEmpty()));
    void* targetSp = ctx->m_sp;
    bool const targetFast = ctx->m_fastSaved;
    ctx->m_fastSaved = false;
    COOP_ASAN_SWITCH_BEGIN(detail::StackOf(ctx));
    COOP_TSAN_SWITCH(ctx->m_tsanFiber);
    auto ret = ContextSwitchTo(&m_sp, targetSp,
                               static_cast<int>(SchedulerJumpResult::RESUMED),
                               targetFast);
    COOP_ASAN_SWITCH_END();
    HandleCooperatorResumption(static_cast<SchedulerJumpResult>(ret));
}

void Cooperator::Block(Context* ctx)
{
    // Someone else is registering a (yielded) context as being blocked
    //
    if (m_scheduled != ctx)
    {
        assert(ctx->m_state == SchedulerState::YIELDED);
        ctx->m_state = SchedulerState::BLOCKED;
        m_yielded.Remove(ctx);
        m_blockedCount++;
        COOP_FLIGHT_RECORD_CTX(ctx, perf::FlightEventKind::ContextBlock,
                               reinterpret_cast<uintptr_t>(m_scheduled),
                               static_cast<uint32_t>(m_blockedCount));

        return;
    }

    detail::AssertYieldAllowed(this, "Block");
    assert(m_burstScratchOffset == 0 && "context switch with live BurstScratchLease");
    COOP_FLIGHT_RECORD_CTX(ctx, perf::FlightEventKind::ContextBlock,
                           reinterpret_cast<uintptr_t>(ctx),
                           static_cast<uint32_t>(m_blockedCount + 1));

    // The currently running context is placing itself into a blocked state. Direct-switch fastpath:
    // mark it blocked and switch straight into the next runnable, skipping the loop trampoline
    // (a second switch + HandleCooperatorResumption). The block/wake path is the bulk of a
    // contended Coordinator's cost, so this is where the fastpath pays off for cooperative locks and
    // sleeps.
    //
    // Crucially there is NO inline governor poll here, unlike the yield fastpath. A self-block can be
    // a teardown Flash whose own coordinator a completion would release; polling before this context
    // is marked BLOCKED would deliver that wake to a context not yet in BLOCKED state and lose
    // it (a hang). The original loop path records the block first and only polls once control is
    // back in the loop -- this matches that ordering: record, switch, and let directYieldBudget
    // bring the loop (and its poll) back. Yields can poll inline because a yielding context waits on
    // nothing, so nothing can wake it mid-poll.
    //
    if (m_config.directYield && m_directYieldsRemaining > 0 && !m_yielded.IsEmpty())
    {
        --m_directYieldsRemaining;

        ctx->m_state = SchedulerState::BLOCKED;
        m_blockedCount++;

        RcuQuiesce();

        Context* next = NextRunnable();

        if (m_config.trackContextCycles)
        {
            auto now = rdtsc();
            ctx->m_statistics.ticks += now - ctx->m_lastRdtsc;
            next->m_lastRdtsc = now;
        }

        next->m_state = SchedulerState::RUNNING;
        m_scheduled = next;
        StallEnter();
        COOP_FLIGHT_RECORD_CTX_FLAGS(next, perf::FlightEventKind::ContextResume,
                                     reinterpret_cast<uintptr_t>(ctx),
                                     static_cast<uint32_t>(m_directYieldsRemaining),
                                     perf::kFlightFlagDirectSwitch);

        void* nextSp = next->m_sp;
        bool const targetFast = next->m_fastSaved;
        next->m_fastSaved = false;
        ctx->m_fastSaved = false;
        COOP_ASAN_SWITCH_BEGIN(detail::StackOf(next));
        COOP_TSAN_SWITCH(next->m_tsanFiber);
        auto ret = ContextSwitchTo(&ctx->m_sp, nextSp,
                                   static_cast<int>(SchedulerJumpResult::RESUMED),
                                   targetFast);
        COOP_ASAN_SWITCH_END();
        assert(static_cast<SchedulerJumpResult>(ret) == SchedulerJumpResult::RESUMED);
        return;
    }

    ctx->m_fastSaved = false;
    void* targetSp = m_sp;
    COOP_ASAN_SWITCH_BEGIN(m_asanThreadStack);
    COOP_TSAN_SWITCH(m_tsanThreadFiber);
    auto ret = ContextSwitch(&ctx->m_sp, targetSp, static_cast<int>(SchedulerJumpResult::BLOCKED));
    COOP_ASAN_SWITCH_END();
    assert(static_cast<SchedulerJumpResult>(ret) == SchedulerJumpResult::RESUMED);
}

void Cooperator::Unblock(Context* ctx, const bool schedule)
{
    // When schedule is true, we need a currently running context to yield from. When false (e.g.
    // CQE processing from the cooperator loop), we just move the context to the yielded list.
    //
    assert(!schedule || m_scheduled);

    // In MultiCoordinator scenarios, two coordinators can fire before the consumer runs its
    // cleanup pass. The first Release already moved the context out of BLOCKED; the second
    // arrives here with the context in YIELDED or RUNNING. Silently ignore — the
    // MultiCoordinator cleanup will Release the extra coordinator when the consumer runs.
    //
    if (ctx->m_state != SchedulerState::BLOCKED)
    {
        return;
    }

    assert(m_blockedCount > 0);
    m_blockedCount--;
    COOP_FLIGHT_RECORD_CTX(ctx, perf::FlightEventKind::ContextUnblock,
                           reinterpret_cast<uintptr_t>(m_scheduled),
                           static_cast<uint32_t>(schedule));

    // Adversarial policy: a scheduled wake hands control straight from the waker to the waiter, so
    // no third context ever runs in the interval between the release and the waiter resuming. That
    // interval is precisely where a two-step mutation guarded by the released coordinator is
    // half-applied, so the handoff is the single largest blind spot in the runnable set. Routing the
    // wake through the queue instead removes it -- and it removes it into a path the runtime already
    // takes, since a CQE-driven release wakes with schedule=false anyway.
    //
    const bool handoff = schedule && !m_schedAdversarial;

    // If we are not scheduling it immediately, place it into the yielded state to be
    // scheduled organically later
    //
    if (!handoff)
    {
        ctx->m_state = SchedulerState::YIELDED;
        m_yielded.Push(ctx);
        return;
    }

    // Yield from the current context and jump into the unblocked one immediately if we were told
    // to schedule it.
    //

    auto* prev = m_scheduled;
    detail::AssertYieldAllowed(this, "Unblock");
    assert(m_burstScratchOffset == 0 && "context switch with live BurstScratchLease");
    RcuQuiesce();

    if (m_config.trackContextCycles)
    {
        auto now = rdtsc();
        prev->m_statistics.ticks += now - prev->m_lastRdtsc;
        ctx->m_lastRdtsc = now;
    }

    prev->m_state = SchedulerState::YIELDED;
    m_yielded.Push(prev);

    ctx->m_state = SchedulerState::RUNNING;
    m_scheduled = ctx;
    StallEnter();
    COOP_FLIGHT_RECORD_CTX_FLAGS(ctx, perf::FlightEventKind::ContextResume,
                                 reinterpret_cast<uintptr_t>(prev),
                                 1u,
                                 perf::kFlightFlagDirectSwitch);

    void* targetSp = ctx->m_sp;
    bool const targetFast = ctx->m_fastSaved;
    ctx->m_fastSaved = false;
    prev->m_fastSaved = false;
    COOP_ASAN_SWITCH_BEGIN(detail::StackOf(ctx));
    COOP_TSAN_SWITCH(ctx->m_tsanFiber);
    auto ret = ContextSwitchTo(&prev->m_sp, targetSp,
                               static_cast<int>(SchedulerJumpResult::RESUMED),
                               targetFast);
    COOP_ASAN_SWITCH_END();
    assert(static_cast<SchedulerJumpResult>(ret) == SchedulerJumpResult::RESUMED);
}

void Cooperator::WakeWaiter(Coordinated* waiter, const bool schedule)
{
    waiter->Satisfy();

    // A continuation is queued to fire from the loop drain (no context switch, no current
    // context required). A context waiter is unblocked as before.
    //
    if (waiter->IsContinuation())
    {
        m_pendingContinuations.Push(waiter);
    }
    else
    {
        Unblock(waiter->GetContext(), schedule);
    }
}

void Cooperator::DrainContinuations()
{
    // Run the queue to empty. Iterative, not recursive: a continuation whose body wakes another
    // continuation pushes it back onto this queue, which this same loop picks up — so native stack
    // depth stays bounded no matter how deep the continuation chain is.
    //
    // No budget or peek here, unlike the scheduler's paced drain. A caller invoking this directly
    // expects the queue gone on return: it is about to tear down state the queued continuations
    // capture (the coordinator they re-arm on, the counters they touch). Stopping at a budget would
    // strand the remainder to fire later, after that state is freed — a use-after-free. Latency
    // pacing is the scheduler's job (DrainContinuationsPaced), and only the scheduler's, because
    // only it guarantees it will loop back and finish the queue before anything observes the gap.
    //
    while (auto* waiter = m_pendingContinuations.Pop())
    {
        detail::ThunkScope inThunk;
        waiter->GetContinuation()->Run();
    }
}

void Cooperator::DrainContinuationsPaced()
{
    // Same iterative drain as DrainContinuations, but bounded so an always-ready synchronous chain
    // cannot monopolize the loop and starve io_uring completion pickup. Two cooperating bounds, see
    // the field comments on m_drainPeekStride / m_drainBudget for the rationale:
    //
    //   - The peek (m_drainPeekStride): every stride continuations, ask io_uring whether completions
    //     are actually pending (a userspace ring read, no syscall). Break the instant they are, so a
    //     waiting CQE is harvested within a stride. A quiet chain never trips it -- no spurious break.
    //   - The budget (m_drainBudget): a hard ceiling that backstops the peek and bounds stack depth.
    //
    // On break the remainder stays queued; the scheduler loop iterates back to Poll and re-drains,
    // so the chain still completes, interleaved with completion pickup. This partial-drain behavior
    // is safe only because the scheduler always comes back to finish it (see DrainContinuations).
    //
    uint32_t budget = m_drainBudget;
    uint32_t stride = m_drainPeekStride;
    uint32_t sinceCheck = 0;
    while (auto* waiter = m_pendingContinuations.Pop())
    {
        detail::ThunkScope inThunk;
        waiter->GetContinuation()->Run();
        if (budget && --budget == 0)
        {
            break;
        }
        if (stride && ++sinceCheck >= stride)
        {
            sinceCheck = 0;
            if (m_uring.HasPendingCompletions())
            {
                break;
            }
        }
    }
}

void Cooperator::ServiceExpiredTimers()
{
    // Release every sleep whose deadline has passed. schedule=false moves each woken context to the
    // yielded list rather than switching to it mid-loop. Reads the clock once, and only when there
    // is something to service. Each released coordinator's waiter is the blocked sleeping context;
    // the popped node is already unlinked, so the matching Sleeper destructor is a no-op.
    //
    if (m_timers.Empty())
    {
        return;
    }

    const int64_t now = NowUs();
    while (auto* node = m_timers.PopExpired(now))
    {
        node->GetCoordinator()->Release(nullptr, false /* schedule */);
    }

    // Every scheduler poll services timers here, including polls inside the tiered idle wait.
    // An obsolete timer can expire without releasing a sleeper (its original sleep was cancelled).
    // Restore the nearest-deadline invariant before any subsequent monitor or kernel wait.
    // Virtual time advances the queue directly and must never arm a real kernel timer.
    if (!m_virtualTime)
        ArmNearestTimer();
}

void Cooperator::ArmTimerKernel(int64_t deadlineUs, bool update)
{
    // Absolute monotonic deadlines survive deferred submission: runnable application work can
    // execute between preparing this SQE and the next Poll. Multiple pending arms may share this
    // timespec; tightening it only makes an older arm fire earlier, preserving the invariant.
    m_timerTs.tv_sec = deadlineUs / 1000000;
    m_timerTs.tv_nsec = (deadlineUs % 1000000) * 1000;

    auto* sqe = m_uring.GetSqe();
    assert(sqe);
    if (!update)
    {
        // Fresh timeout. Deliberately not counted in Uring::PendingOps(): a passive far-future
        // registration must not hold shutdown open. Contexts waiting on a timer retain the loop
        // independently; metadata owners without waiters may cancel their registrations after join.
        //
        io_uring_prep_timeout(sqe, &m_timerTs, 0, IORING_TIMEOUT_ABS);
        io_uring_sqe_set_data(sqe, reinterpret_cast<void*>(detail::kTimerTag));
    }
    else
    {
        // Reschedule the existing timeout in place. The update reaches the kernel before the (later)
        // armed deadline, so it always finds a live timer; its own acknowledgement CQE carries the
        // ack tag and is ignored. The single timeout object still delivers exactly one expiry CQE.
        //
        io_uring_prep_timeout_update(sqe, &m_timerTs, detail::kTimerTag, IORING_TIMEOUT_ABS);
        io_uring_sqe_set_data(sqe, reinterpret_cast<void*>(detail::kTimerAckTag));
    }
}

void Cooperator::ArmNearestTimer()
{
    // Maintain the invariant: if the queue is non-empty, an armed kernel timer exists whose deadline
    // is no later than the nearest queued deadline. Arming earlier than needed is a harmless spurious
    // wake that re-arms; arming later would let a sleep fire late, which the invariant forbids.
    //
    if (m_timers.Empty())
    {
        return;
    }

    const int64_t nearest = m_timers.MinDeadlineUs();
    if (!m_timerArmed)
    {
        ArmTimerKernel(nearest, false /* update */);
        m_timerArmed = true;
        m_timerDeadlineUs = nearest;
    }
    else if (nearest < m_timerDeadlineUs)
    {
        ArmTimerKernel(nearest, true /* update */);
        m_timerDeadlineUs = nearest;
    }
}

void Cooperator::SanityCheck()
{
    size_t yielded = 0;
    size_t blocked = 0;
    m_contexts.Visit([this, &yielded, &blocked](Context* ctx) -> bool
    {
        switch (ctx->m_state)
        {
            case SchedulerState::LAUNCHING:
                // In the Launch construction window: in m_contexts, on no
                // list, not scheduled. Exempt from list accounting.
                break;
            case SchedulerState::YIELDED:
                yielded++;
                break;
            case SchedulerState::BLOCKED:
                assert((static_cast<EmbeddedListHookups<Context, int, CONTEXT_LIST_STATE>*>(ctx))
                           ->Disconnected());
                blocked++;
                break;
            case SchedulerState::RUNNING:
                assert(ctx == m_scheduled);
        }
        return true;
    });

    assert(yielded == YieldedCount());
    assert(blocked == m_blockedCount);

    m_yielded.Visit([&yielded](Context* ctx) -> bool
    {
        yielded--;
        assert(ctx->m_state == SchedulerState::YIELDED);
        return true;
    });
    assert(yielded == 0);
}

} // end namespace coop (resumed below after extern "C" trampoline)

extern "C" void CoopContextEntry(coop::Context* ctx)
{
    // First and only arrival on this stack. Every other landing in the runtime is a switch call
    // returning; this one is a frame ContextInit wrote by hand, so it has to close the sanitizer's
    // switch itself.
    //
    COOP_ASAN_SWITCH_FIRST_ENTRY();

    try
    {
        ctx->m_entry(ctx);
    }
    catch (...)
    {
        coop::detail::ReportUnhandledException("context body");
        ctx->KillSelf(coop::KillCause::Exception);
    }

    // Run Launchable destructor (if any) while the context is still alive and schedulable,
    // since destruction may do cooperative IO (e.g. Descriptor Close).
    //
    if (ctx->m_cleanup)
    {
        ctx->m_cleanup(ctx);
    }

    // Destruct ContextVar slots. These run after the task and its Launchable are gone but before
    // ~Context(), so the context is still alive for any non-cooperative teardown. ContextVar
    // destructors must not yield or block.
    //
    coop::detail::ContextVarRegistry::Instance().DestructAll(ctx->m_segment.Bottom());

    // Cache the completion owner while Context is alive. Its storage is released only after
    // callable cleanup, context variables, child joining and the final switch all finish.
    //
    auto* submission = ctx->m_ownedSubmission;
#if COOP_HAVE_TSAN
    void* tsanFiber = ctx->m_tsanFiber;
#endif

    // Context destructor must run while we're still on this context's stack so that kill signals
    // can context-switch to waiters safely.
    //
    ctx->~Context();
    auto* co = coop::Cooperator::thread_cooperator;
    co->m_retiringSubmission = submission;
#if COOP_HAVE_TSAN
    co->m_retiringTsanFiber = tsanFiber;
#endif

    // The last switch this stack ever makes. It is not bracketed, because there is no return to
    // bracket: the cooperator reclaims the segment on the far side.
    //
    void* dummy;
    void* targetSp = co->m_sp;
    COOP_ASAN_SWITCH_BEGIN_FINAL(co->m_asanThreadStack);
    COOP_TSAN_SWITCH(co->m_tsanThreadFiber);
    ContextSwitch(
        &dummy,
        targetSp,
        static_cast<int>(coop::SchedulerJumpResult::EXITED));
}

namespace coop
{

void Cooperator::EnterContext(Context* ctx)
{
    COOP_PERF_INC(m_perf, perf::Counter::ContextSpawn);
    int64_t now = m_config.trackContextCycles ? rdtsc() : 0;

    Context* lastCtx = m_scheduled;
    void** save_sp = lastCtx ? &lastCtx->m_sp : &m_sp;
    bool isSelf = !lastCtx;

    if (lastCtx)
    {
        detail::AssertYieldAllowed(this, "Spawn");
        assert(m_burstScratchOffset == 0 && "context switch with live BurstScratchLease");
        RcuQuiesce();
        if (m_config.trackContextCycles)
        {
            lastCtx->m_statistics.ticks += now - lastCtx->m_lastRdtsc;
        }
        lastCtx->m_fastSaved = false;
        lastCtx->m_state = SchedulerState::YIELDED;
        m_yielded.Push(lastCtx);
        m_scheduled = nullptr;
    }
    else if (m_config.trackContextCycles)
    {
        m_ticks += now - m_lastRdtsc;
    }

    ctx->m_state = SchedulerState::RUNNING;
    m_scheduled = ctx;
    ctx->m_lastRdtsc = now;
    StallEnter();

#ifndef NDEBUG
    SanityCheck();
#endif

    // Prepare the new context's stack for first entry via ContextSwitch. If EnterContext was
    // reached from a re-entrant bare-scheduler-stack DrainSubmissions() while a stackless
    // ThunkScope (such as Dispatch) was on the native stack, clear m_inThunk for the spawned
    // fiber's turn and restore it on return.
    //
    bool const savedInThunk = isSelf ? m_inThunk : false;
    if (isSelf)
    {
        m_inThunk = false;
    }

#if COOP_HAVE_TSAN
    if (isSelf && m_tsanThreadFiber == nullptr)
    {
        m_tsanThreadFiber = detail::TsanCurrentFiber();
    }
#endif
    void* init_sp = ContextInit(ctx->m_segment.Top(), ctx);
    COOP_ASAN_SWITCH_BEGIN(detail::StackOf(ctx));
    COOP_TSAN_SWITCH(ctx->m_tsanFiber);
    auto ret = ContextSwitch(save_sp, init_sp, 0);
    COOP_ASAN_SWITCH_END();

    if (isSelf)
    {
        HandleCooperatorResumption(static_cast<SchedulerJumpResult>(ret));
        m_inThunk = savedInThunk;
    }
    else
    {
        assert(lastCtx == m_scheduled);
    }
}

void Cooperator::DeferContext(Context* ctx)
{
    COOP_PERF_INC(m_perf, perf::Counter::ContextSpawn);
    ctx->m_fastSaved = false;
    ctx->m_sp = ContextInit(ctx->m_segment.Top(), ctx);
    ctx->m_state = SchedulerState::YIELDED;
    m_yielded.Push(ctx);
#ifndef NDEBUG
    SanityCheck();
#endif
}

// BoundarySafeKill is invoked by Handles, which can be called within the cooperator's thread or
// from outside of it (boundary crossing).
//
void Cooperator::BoundarySafeKill(Context::Handle* handle, const bool crossed /* = false */,
                                  KillCause cause /* = KillCause::Kill */)
{
    if (this != Cooperator::thread_cooperator)
    {
        assert(!crossed);

        // Cross the thread boundary: submit work onto the cooperator and block until it
        // completes. SubmitSync guarantees the kill logic runs before we return.
        //
        if (!SubmitSync([handle, cause](Context* ctx)
        {
            ctx->GetCooperator()->BoundarySafeKill(handle, true /* crossed */, cause);
        }))
        {
            // Cooperator is shutting down; the kill will be handled by the shutdown sweep
            //
            return;
        }
        return;
    }

    if (crossed)
    {
        bool valid = false;

        // We transitioned into the cooperator's thread and can't guarantee that the context
        // was not destroyed during the jump. Instead, have to look at all the contexts to find
        // a match, and then (ABA) need to look at its handle, as that should not have been
        // reusable until this kill has completed and the owner that tried to kill with it
        // has the chance to consider reuse.
        //
        m_contexts.Visit([&](Context* check)
        {
            if (check != handle->m_context)
            {
                return true;
            }
                    
            if (check->m_handle == handle)
            {
                valid = true;
            }

            // Either way, we're not going to find a match past this
            //
            return false;
        });
        if (!valid)
        {
            // Already gone
            //
            return;
        }
    }
    
    // We are now certain that (a) we're in the cooperator's thread and (b) we have a valid context
    // to kill
    //

    if (m_scheduled)
    {
        // We were called originally from the cooperator's thread, so this is guaranteed
        // safe
        //
        m_scheduled->Kill(handle->m_context, true, cause);
    }
    else
    {
        // May need to plumb failure back through here; however this code path currently should
        // never happen because we don't kill handles from within the cooperator itself (today).
        //
        std::ignore = Spawn([&](Context* ctx)
        {
            ctx->Kill(handle->m_context, true, cause);
        });
    }
}

void Cooperator::PrintContextTree(Context* ctx /* = nullptr */, int indent /* = 0 */)
{
    if (ctx)
    {
        for (int i = 0 ; i < indent ; i++)
        {
            printf("\t");
        }
        const char* status = ctx->m_state == coop::SchedulerState::RUNNING ? "Running" :
            ctx->m_state == SchedulerState::YIELDED ? "Yielded" :
            ctx->m_state == SchedulerState::LAUNCHING ? "Launching" : "Blocked";
        printf("%s (%p) [%s%s] {yields=%lu, blocks=%lu, ticks=%lu, io=%lu/%lu}\n",
            ctx->GetName(),
            ctx,
            status,
            ctx->IsKilled() ? "!" : "",
            ctx->m_statistics.yields,
            ctx->m_statistics.blocks,
            ctx->m_statistics.ticks,
            ctx->m_statistics.ioSubmits,
            ctx->m_statistics.ioCompletes);
        ctx->m_children.Visit([&](coop::Context* child) -> bool
        {
            PrintContextTree(child, indent + 1);
            return true;
        });
        return;
    }

    size_t remaining = m_contexts.Size();
    printf("---- Context Tree (%lu, ticks=%ld) ----\n", remaining, m_ticks);
    m_contexts.Visit([&](coop::Context* child) -> bool
    {
        remaining--;
        if (!child->Parent())
        {
            PrintContextTree(child, 0);
        }
        return true;
    });
    assert(!remaining);
}

int64_t Cooperator::rdtsc() const
{
#if defined(__x86_64__)
    uint32_t hi, lo;
// cpuid forces a partial barrier preventing reordering, but we don't use rdtsc in a way that
// remotely cares about that.
//
#ifdef __NEVER__
    __asm__ __volatile__(
       "xorl %%eax,%%eax \n        cpuid" ::: "%rax", "%rcx", "%rdx");
#endif
    __asm__ __volatile__("rdtsc" : "=a"(lo),"=d"(hi));
    return static_cast<int64_t>((uint64_t)hi << 32 | lo);
#elif defined(__aarch64__)
    uint64_t val;
    __asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(val));
    return static_cast<int64_t>(val);
#else
#error "Unsupported architecture for rdtsc"
#endif
}

constinit thread_local Cooperator* Cooperator::thread_cooperator = nullptr;

} // end namespace coop
