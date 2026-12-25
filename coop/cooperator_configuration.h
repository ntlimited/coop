#pragma once

#include <cstdint>
#include <cstring>

#include "io/uring_configuration.h"
#include "stack_pool.h"

namespace coop
{

static constexpr int COOPERATOR_NAME_MAX = 64;

// How a cooperator backs the deadlines of pure timers (Sleep, the Grid stealer's recheck park; IO
// operation timeouts are always exact and out of scope -- see docs/timer_wheel_001.md).
//
// KernelPerTimer is the default: each sleep arms its own IORING_OP_TIMEOUT, which the kernel backs
// with a distinct hrtimer. Proven and simple, but its kernel timer cost scales with the number of
// in-flight sleeps.
//
// UserspaceQueue keeps a per-cooperator userspace deadline structure and arms a single kernel timer
// for the nearest deadline, servicing every due sleep per wakeup. It collapses the kernel hrtimer
// churn at fan-out, but is the newer, less-proven-at-scale path, so it is opt-in and lands disabled
// by default.
//
// No auto-switch is provided; the modes are explicit. Choosing between them: a high count of
// concurrent timers whose timeouts are mostly NOT hit -- registered then cancelled before firing --
// strongly favors UserspaceQueue, which pays only a cheap insert and cancel for a never-fired timer.
// A small number of timers, or timers whose deadlines are usually reached, favor KernelPerTimer.
//
enum class TimerMode : uint8_t
{
    KernelPerTimer,
    UserspaceQueue,
};

// Whether the cooperator's choice of "which runnable context runs next" is left to the default
// policy or driven by a seeded pseudo-random stream.
//
// Default is the production path: the runnable list is a FIFO, so selection is strict round-robin
// and costs a list pop. Seeded replaces the pop with a draw from a per-cooperator PRNG, making the
// schedule a pure function of the seed and the scheduling history so far -- the same seed replays
// the same interleaving.
//
// This exists for testing, not for production. A cooperative runtime only makes shared state
// observable at suspension points, so the set of interleavings a program can ever exhibit is
// decided entirely by which context is picked at each of them. Under round-robin that set has
// exactly one member: one fixed rotation, explored on every run. A defect that needs a different
// rotation is not rare under round-robin, it is unreachable -- and looks like a defect that does
// not exist. Seeded selection turns the rotation into a parameter, and the seed turns any failure
// it finds back into a one-command reproduction.
//
enum class SchedulingMode : uint8_t
{
    Default,
    Seeded,
};

// Which context a seeded cooperator picks at a suspension point. Only consulted when
// schedulingMode is Seeded.
//
// Fifo keeps the default round-robin order. It is the control: the mode's plumbing is live (the
// seed is resolved and reported) but no scheduling decision changes, which is what makes "the mode
// itself perturbs nothing" a testable claim rather than an assertion.
//
// Adversarial draws uniformly from the runnable set, excluding whichever context the policy picked
// last so a suspending context never immediately resumes itself, and additionally routes a
// scheduled wake through the runnable queue instead of handing control straight to the woken
// waiter. Both changes serve one goal: maximize the number of distinct contexts that get to look at
// shared state during the interval a multi-step mutation leaves it inconsistent.
//
enum class YieldPolicy : uint8_t
{
    Fifo,
    Adversarial,
};

struct CooperatorConfiguration
{
    io::UringConfiguration uring;
    char name[COOPERATOR_NAME_MAX] = {};

    // Set the cooperator name (copies into the fixed buffer).
    //
    CooperatorConfiguration& SetName(const char* n)
    {
        if (n)
        {
            strncpy(name, n, COOPERATOR_NAME_MAX - 1);
            name[COOPERATOR_NAME_MAX - 1] = '\0';
        }
        return *this;
    }

    // CPU core to pin this cooperator's thread to. -1 (default) means auto round-robin
    // across available cores. Values >= 0 pin to that specific logical core ID.
    //
    int cpuAffinity = -1;

    // Experimental targeted wake protocol (docs/tiered_wake_01.md). Resource budgets are
    // clamped to 100us each. Zero skips a tier. Disabled preserves the eventfd path.
    bool tieredWake = false;
    bool wakeDiagnostics = false;
    uint32_t wakeHotUs = 1;
    uint32_t wakeSemiColdUs = 10;

    // Backing strategy for pure-timer deadlines. Defaults to the proven kernel-per-timer path; the
    // userspace deadline queue is opt-in (see TimerMode).
    //
    TimerMode timerMode = TimerMode::KernelPerTimer;

    // Virtual time (test/simulation): the cooperator's clock is a value it advances itself
    // rather than CLOCK_MONOTONIC. When idle with only timers pending, it jumps the clock
    // to the nearest deadline instead of really sleeping — so timer-heavy tests run at full
    // speed, deterministically. Forces TimerMode::UserspaceQueue (kernel timers cannot be
    // virtualized). Zero cost when off: one predicted-not-taken branch per clock read.
    //
    bool virtualTime = false;

    // Deterministic RNG seed for Cooperator::Rng(). 0 (default) seeds the PRNG from OS entropy —
    // a good fast RNG for production. A non-zero value seeds it deterministically: the same seed
    // reproduces the same stream, so a simulation (pair with virtualTime) is fully replayable from
    // its seed. The seed actually used is readable via Cooperator::Seed() — log it on a failing run,
    // pass it back here to reproduce.
    //
    uint64_t rngSeed = 0;

    // Per-context CPU-cycle accounting. When set, every resume reads the timestamp counter and
    // charges the elapsed cycles to the running context's m_statistics.ticks (surfaced by the
    // status server's per-context view). It is pure observability — nothing on a scheduling or
    // correctness path consumes ticks — and the rdtsc it requires is the single largest cost on
    // the bare yield path, so it lands off by default. Turn it on only when the dashboard's
    // cycle column is wanted.
    //
    bool trackContextCycles = false;

    // Direct context-to-context yield. A plain Context::Yield normally trampolines through the
    // cooperator loop -- two switches plus the loop's bookkeeping -- which is also where io_uring
    // is polled. With this set, a yield that finds another runnable context switches straight into
    // it (one switch), skipping the round trip. To keep io_uring responsive (CQE processing
    // between resumes is what unblocks Handle::Flash teardown barriers), the chain of direct
    // switches is bounded: after directYieldBudget of them control falls back through the loop,
    // which polls. So poll latency is bounded by directYieldBudget switches regardless of how
    // tightly contexts yield among themselves.
    //
    // Motivated by a peer stackful runtime's direct-switch yield; lands off by default until the
    // win is proven across regimes (see the cross-thread-substrate methodology note).
    //
    bool directYield = false;

    // Upper bound on consecutive direct yields before one falls back through the cooperator loop
    // to poll io_uring. Smaller bounds poll latency more tightly at the cost of more frequent
    // round trips; larger amortizes the round trip further. Only consulted when directYield is set.
    // This is the *quiet-ring* bound: how long the fastpath defers a poll when no completion is
    // pending.
    //
    int directYieldBudget = 64;

    // directYield IO governor. A fixed budget alone cannot tell whether deferring the loop is
    // starving pending IO. When directYield is set, the fastpath instead enters the kernel inline
    // (a real Poll: submit queued SQEs + reap completions in one io_uring_enter) the moment work is
    // pending -- aggressively for unsubmitted SQEs (work that has not started), lazily for
    // completions (already happened, and the submit-enter harvests them anyway). After entering, the
    // remaining budget is clamped to ioPresentLimit so a steady completion stream keeps polling
    // promptly, rather than running out the full directYieldBudget.
    //
    // Set to 0 to disable the governor entirely (pure count budget) for a known-CPU-bound workload.
    //
    // A wall-clock floor for the short-list/expensive-task case is still future work (#23).
    //
    int ioPresentLimit = 8;

    // Seeded scheduling (see SchedulingMode / YieldPolicy). Off by default: with schedulingMode
    // Default the scheduler's selection sites take the same list pop they always did, and the
    // policy fields are never read.
    //
    // The environment overrides these, so a binary built without any of them in mind can still be
    // driven: COOP_SCHED_SEED=<n> selects Seeded with that seed, COOP_SCHED_SEED=random derives
    // one, and COOP_SCHED_POLICY=adversarial|fifo selects the policy (adversarial implies Seeded).
    // Whenever the mode ends up on, the resolved seed is reported once on stderr with the exact
    // environment needed to replay it.
    //
    SchedulingMode schedulingMode = SchedulingMode::Default;
    YieldPolicy    yieldPolicy    = YieldPolicy::Fifo;

    // Seed for the per-cooperator selection stream. Every cooperator in the process seeds its
    // stream from this same value; their streams diverge naturally because their runnable sets do.
    // A single-cooperator program is therefore fully reproducible under a fixed seed. A
    // multi-cooperator one gets reproducible per-cooperator streams, but the interleaving *between*
    // cooperators is still the operating system's to decide.
    //
    uint64_t schedulingSeed = 0;

    // Context stack segment pooling, optional 2 MiB hugepage slab backing, and guard pages.
    //
    StackPoolConfiguration stackPool = {};

    // Opt unguarded context stack segments (up to 256 KiB) into 2 MiB-aligned MADV_HUGEPAGE
    // arena slabs (alias OR'd with stackPool.useHugepageSlabs). Off by default so short-lived
    // cooperators avoid 2 MiB THP first-touch page zeroing; enable on long-lived cooperators.
    //
    bool useHugepageSlabs = false;

    // Capacity in bytes of the lazily-allocated per-cooperator 64B-aligned L1 burst scratchpad
    // (BurstScratchLease). Allocated on first use only, so cooperators that never acquire a
    // BurstScratchLease pay zero memory overhead. Set to 0 to disable scratch allocation.
    //
    size_t burstScratchBytes = 65536;
};

static const CooperatorConfiguration s_defaultCooperatorConfiguration = {
    .uring = io::s_defaultUringConfiguration,
    .name = {},
    .cpuAffinity = -1,
    .timerMode = TimerMode::KernelPerTimer,
    .trackContextCycles = false,
    .directYield = false,
    .directYieldBudget = 64,
    .ioPresentLimit = 8,
    .schedulingMode = SchedulingMode::Default,
    .yieldPolicy = YieldPolicy::Fifo,
    .schedulingSeed = 0,
    .stackPool = {},
    .useHugepageSlabs = false,
    .burstScratchBytes = 65536,
};

namespace detail
{
    inline StackPoolConfiguration EffectiveStackPoolConfig(
        CooperatorConfiguration const& cfg) noexcept
    {
        StackPoolConfiguration out = cfg.stackPool;
        if (cfg.useHugepageSlabs)
        {
            out.useHugepageSlabs = true;
        }
        return out;
    }
} // end namespace detail

} // end namespace coop
