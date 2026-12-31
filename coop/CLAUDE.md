# coop/ — Core Internals

Deep implementation details for the scheduler, context lifecycle, stack pool, and coordination
fast paths. For API surface and usage patterns, see the top-level `CLAUDE.md`.

## StackPool (`stack_pool.h`)

Size-class allocator for context stack segments, owned by `Cooperator` and configured through
`CooperatorConfiguration::stackPool` (`StackPoolConfiguration`). Eliminates `mmap`/`munmap` and
`posix_memalign`/`free` syscalls on the spawn/exit hot path while keeping hot stack segments
packed for DTLB locality.

**Buckets & retention**: 9 power-of-2 sizes from 4KB to 1MB, covering both runtime defaults
(16KB / 64KB ASan) and larger explicitly configured stack budgets (such as 256KB or 512KB).
Requests round up via `RoundUpStackSize()`; allocations larger than 1MB bypass the pool. Default
retention caps scale so no bucket holds more than 32 segments or 4MB of idle stack memory per
cooperator (32 for 4KB–128KB, 16 for 256KB, 8 for 512KB, 4 for 1MB). `StackPoolConfiguration`
exposes `retentionShift` and `maxRetainedBytesPerBucket` to scale per-bucket idle retention up or
down (up to 512 segments per bucket; caps <= 32 use inline rings with zero constructor heap
allocation). Each bucket stores segment pointers in a circular ring rather than touching dead
stack memory.

**2 MiB hugepage arena slabs & guard pages**: In uninstrumented debug builds, `guardPages`
defaults on so every segment is surrounded by `PROT_NONE` guard pages. In release and ASan
builds, `guardPages` defaults off and unguarded segments allocate via aligned heap storage by
default (`useHugepageSlabs = false`) so short-lived cooperators avoid 2 MiB THP page-zeroing
latency. Long-lived cooperators can opt into `CooperatorConfiguration::useHugepageSlabs = true`
(or `stackPool.useHugepageSlabs = true`) to sub-allocate unguarded segments up to 256KB out of
lazily mapped 2 MiB-aligned `MADV_HUGEPAGE` slabs (`Slab` metadata lives out-of-line so the
hugepage itself stays clean and aligned). Slab carving per bucket is bounded to twice its
retention cap so steady-state working sets share contiguous 2 MiB hugepage TLB entries while
unbounded concurrency bursts spill to `posix_memalign`/`free`; drained slabs unmap automatically
once their `liveCount` drops to zero. Release callers can opt all stacks (`guardPages = true`)
or only large stacks (`guardPageMinStackSize`, e.g. `262144`) into `PROT_NONE` guard pages.

**Allocation path**: `Spawn`/`Launch` call `m_stackPool.Allocate(roundedSize)` — pops the newest
entry from the ring (LIFO, reusing cache- and TLB-warm pages and unpoisoning once under ASan), or
falls back to `RawAllocate` (guard-page `mmap`, 2 MiB hugepage slab sub-allocation, or
`posix_memalign`). `HandleCooperatorResumption(EXITED)` calls `m_stackPool.Free(ptr, size)` —
appends `ptr` to the ring without dereferencing or unpoisoning it, evicting the oldest entry at
the ring head via `RawFree` when the bucket is at capacity.

A non-null `stackPool.storage` supplies stack blocks, aligned slabs, descriptor tables and
expanded rings for the pool lifetime. Cached hits never call the allocator. Ring allocation
failure retains the inline capacity. Refused stack or slab growth fails the spawn without
a heap retry. Guarded blocks include both guard pages and require page-aligned storage
that supports `mprotect`. The pool restores write access before returning them. The owner
chooses hugepage policy for 2 MiB slabs.

Stack sizes in `SpawnConfiguration` are transparently rounded up, so contexts may get slightly
more stack than requested (strictly better).

## CoordinateWith / CoordinateWithKill Fast Paths

**Single-arg fast path**: `CoordinateWithImpl` bypasses `MultiCoordinator` for a single argument,
using `Acquire` directly. This generates much smaller code that the compiler inlines.

**Two-pass TryAcquire**: `MultiCoordinator::Acquire` tries all coordinators without hooking up
to wait lists first. Since scheduling is cooperative, no coordinator state can change between
TryAcquire calls. Only if all fail does it hook up and block. This eliminates
`AddAsBlocked`/`RemoveAsBlocked` on the uncontended fast path (~60% of cycles previously).

**CoordinateWithKill fast path**: for the common case of a single `Coordinator*` argument
(for example explicit async-handle accept loops), `CoordinateWithKill` has a `constexpr if`
specialization that checks `IsKilled()` then `TryAcquire()` before falling through to the full
`CoordinateWith` path. This avoids constructing a 2-arg `MultiCoordinator` (kill signal +
coordinator) on every uncontended explicit kill-aware wait. Safety: cooperative scheduling means
nothing changes between the two checks; if TryAcquire fails, the full multiplexed path handles it
correctly.

## Scheduler Internals (`cooperator.cpp`)

Contexts have three states: `YIELDED` (runnable), `RUNNING` (active on the cooperator's thread),
and `BLOCKED` (waiting for a coordinator release, e.g. IO completion or lock acquisition).

The cooperator loop in `Cooperator::Launch()`:
```
while (has yielded/blocked contexts OR not shutdown OR shutdown kill not done OR pending work):
    1. If shutdown requested and kill not done: drain submissions, deliver unscheduled kills
    2. If yielded list empty:
       a. Poll io_uring + opportunistically drain submissions
       b. After shutdown, diagnose blocked contexts when no application completion source remains
       c. Otherwise WaitAndPoll() blocks until the next CQE
          (ordinary IO completion or the submission-drainer eventfd read)
    3. Drain submissions, then pop up to 16 yielded contexts, Resume each one:
       - After each Resume returns (context yielded/blocked/exited): poll io_uring
       - Break early if m_hasSubmissions is set (atomic flag, no syscall)
       - Interleaved polling is critical -- CQE processing between context
         resumes is what unblocks Handle::Flash barriers during destruction
```

**Submission system**: eventfd-based by default. External threads push `SubmissionEntry` nodes to an
intrusive FIFO (mutex-protected), then `write()` to the eventfd. A dedicated submission-drainer
context keeps a blocking eventfd read in flight through io_uring, so cross-thread submits wake
the scheduler as an ordinary CQE. The scheduler also opportunistically checks `m_hasSubmissions`
and drains the list directly on scheduler iterations.

**Experimental tiered wake** (`tieredWake`, off by default): `WaitTiered` replaces only the
final idle wait; HOT and SEMI-COLD notifications increment an isolated doorbell word, while
COLD notifications send MSG_RING from a separately serialized sender ring. The MSG_RING backend
has no submission drainer or eventfd; unsupported kernels retain both through the eventfd fallback.
The doorbell generation and state share one atomic word so the final COLD CAS cannot miss a
store-only notification. Shutdown with pending cleanup IO, timers or registered completion waits
may still park. The inner readiness check diagnoses an unretirable blocked context before parking;
shutdown with no live contexts or pending work reaches loop exit.
See `docs/tiered_wake_01.md` for the ordering proof and ISA/power limits.

**Shutdown sequence**: `Shutdown()` sets `m_shutdown` flag and writes to the eventfd.
The owner loop visits all live application contexts and fires their kill
signals (`schedule=false` -> kill-aware waiters move to yielded without immediately switching).
Handlers that
loop (accept loops, read loops) must use an explicit wake path — generated blocking `*Kill`
wrappers, explicit `CoordinateWithKill` composition, timeouts, or a socket shutdown guard.
Handle destructors run Cancel + Flash during stack unwind, draining in-flight IO. Ordinary waits
remain unconditional: shutdown requests cancellation but cannot prove that a resource, child or
borrowed state has finished. The scheduler retains every live context through actual retirement.
Producers must still satisfy ordinary waits. Once kills, runnable work, continuations, submissions,
counted application IO, timer registrations and registered completion waits have drained, remaining
blocked contexts cannot retire: the scheduler invokes its shutdown-invariant handler instead of
returning or waiting indefinitely. The wake service itself is excluded from this diagnostic.

`SetShutdownInvariantHandler` configures one cooperator, before Launch or on its owner thread. The
handler receives a borrowed bounded diagnostic with the stuck count and available context names;
spawn sites are not stored. It must not throw, block or return. A null or returning handler selects
the default: best-effort nonblocking stderr output, then abort. Output uses socket/pipe/pseudo-terminal
sinks only, so an unavailable sink or a potentially blocking file can lose the diagnostic but cannot
delay the abort. Applications can choose an immediate exit without touching any output sink.

The eventfd drainer remains alive for every other context, registered countdown waits (including
dispatch replies), continuations and other counted IO. Retirement is checked after idle polling
and continuation draining,
including polls inside the tiered wait, before kernel parking. Once only the drainer's own
read remains and every other context has retired, shutdown cancels it rather than parking on it
indefinitely.

**Important**: the loop condition includes blocked contexts (ordinary waits and retirement joins),
`!shutdownKillDone` (guarantees the kill logic runs even when all contexts are blocked) and
`m_uring.PendingOps() > 0` (keeps the loop alive to poll io_uring for cancel CQEs while Handle
destructors drain in-flight operations). Passive timer registrations alone do not retain shutdown;
contexts waiting on those timers do.

**Context switch** (`detail/context_switch.{S,h,cpp}`, `detail/yield_fast.S`):
`_coop_switch_context` saves all ABI callee-saved registers and swaps the stack, while
`_coop_switch_context_fast` (`YieldFast`) uses Clang's compiler-visible `preserve_none` calling
convention so callers spill only live registers and the switch saves only the frame link and
dynamic-realignment base pointer at the identical 56-byte (x86-64) / 160-byte (aarch64) offsets
(`Context::m_fastSaved` dispatches mixed-mode restores via `_coop_switch_context_to_fast`).
Every switch entry is a plain compiler-visible call — never an inline-asm block hiding control
flow (see `docs/context_switch_core_01.md`). `ContextInit` seeds a fresh stack with the full
core's save-area layout (x86-64: abort, trampoline, `%rbp = Context*`, rbx/r12-r15 zeroed); the
trampoline reads `Context*` from `%rbp` (x86-64) / `x19` (aarch64). aarch64 `_coop_switch_context`
also preserves d8-d15 (the low 64 bits of v8-v15); under `preserve_none` (`YieldFast`), d8-d15 are
caller-saved and spilled by the compiler only when live. Caller-saved vector values, including
AVX/AVX-512 on x86-64, are spilled by the compiler when live across the call. FP controls/status
are shared by contexts on the OS thread; temporary changes must be restored before any operation
that can switch contexts, including Spawn and blocking IO. The saved-stack readers in
`detail/stack_walk.h` and `tools/coop_gdb.py` must match the layout.

**Direct-yield fastpath** (`CooperatorConfiguration::directYield`, default **true**): without
direct switching, a `Yield` trampolines through the scheduler loop (two switches). With
`directYield` enabled, a yield that finds another
runnable context switches straight into it (`Cooperator::YieldFrom` / `Cooperator::YieldFastFrom`).
To keep interleaved `io_uring` polling responsive, the chain is bounded by `directYieldBudget`:
the budget refills in `Resume` (just after the loop polls) and decrements per direct switch; at
zero, control falls back through the loop.

`YieldFast()` additionally elides the loop round-trip when no peer is runnable and no IO,
submission, continuation, timer, or shutdown work is pending within `directYieldBudget`
(refreshing QSBR and stall state in userspace and returning `false`), falling back through the
scheduler loop once per budget to advance the loop heartbeat. `Checkpoint()` provides the inline
hot-loop safepoint companion: when `m_yielded.IsEmpty()` and budget remains, it decrements the
budget inline in a few instructions without a function call or SIMD/GPR spill pollution; at the
budget boundary (or immediately when a peer is runnable), `CheckpointSlow()` inspects ring,
submission, continuation, timer, and shutdown readiness out-of-line, refilling the budget with
zero switches when quiet and yielding only when service is needed.

The same direct-switch also applies to the **self-block** path (`Cooperator::Block`) — a contended
`Coordinator`'s block/wake is the bulk of a cooperative lock/sleep's cost (sleep round-trip 81→35ns,
lock cycle 90→60ns with directYield on). The block fastpath does **not** poll inline (the yield one
does): a self-block can be a teardown `Flash` whose wake a premature poll would lose, so it marks
the context `BLOCKED` first and lets the budget bring the loop's poll back.

**IO governor** (`ioPresentLimit`, default 8; 0 disables): the budget bound alone defers io_uring
polling, which under `COOP_TASKRUN` can leave a queued SQE unsubmitted (timer never arms) for
milliseconds. On a direct yield, when work is pending the governor enters the kernel **inline** — one
`Poll()` submits SQEs and reaps completions in a single `io_uring_enter`. Submissions are detected
every switch (`HasPendingSubmissions`, a field read); completions are sampled. Cuts timer-wake
lateness under spinners from ~9.6ms to ~115µs at zero quiet-ring cost. See
`docs/fast_context_switch_01.md`.

**Seeded / adversarial selection** (opt-in, `CooperatorConfiguration::schedulingMode`): every site
that takes a context off `m_yielded` goes through `Cooperator::NextRunnable`, whose default arm is
the FIFO pop -- so the shipped policy is strict round-robin, and the reachable interleaving set has
exactly one member. `SchedulingMode::Seeded` swaps in a per-cooperator splitmix64 draw
(`PickRunnable`, out of line); `YieldPolicy::Adversarial` additionally suppresses the direct wake
handoff in `Unblock`, so a `Release` goes through the runnable queue instead of switching straight
into its waiter. Drivable without rebuilding via `COOP_SCHED_SEED` / `COOP_SCHED_POLICY`, which print
the seed needed to replay. Off by default; the default path is one never-taken branch. See
`docs/adversarial_scheduling_01.md`.

**Scheduling checkpoints**: `Context::SchedulingCheckpoint()` is an explicit caller-marked boundary
where adversarial scheduling may give an already-runnable peer one observation turn. It returns
false without suspending unless the policy is seeded Adversarial and a peer is runnable. When active,
it records the current context as the anti-affinity exclusion and delegates to forced `Yield(true)`,
so it returns true only after a peer ran. It uses the existing `YieldFrom` / `NextRunnable` path; it
does not create a selector, runnable representation, callback, allocation, I/O path, or fairness
guarantee. Like `Yield`, a checkpoint may run only with no pinned traversal epoch, outstanding debug
borrow, or active thunk.

## Context Lifecycle (`context.cpp`)

**Construction**: parent registers child in `m_children` list; first child `TryAcquire`s the
parent's `m_lastChild` coordinator (holds it so the parent's destructor will block).

**Kill propagation**: `Kill(other)` uses iterative post-order traversal (children before parents)
to avoid stack overflow on deep trees. For each descendant: fires `m_killedSignal` with
`schedule=false` (no context switches during traversal). For the target itself, fires with
the caller's `schedule` flag. Contexts blocked on coordinators are woken via `CoordinateWithKill`'s
kill signal multiplexing when they are next scheduled.

**Destruction** (runs on the context's own stack, in `CoopContextEntry`):
1. `Kill(this)` if not already killed — propagates to any remaining children
2. Clear `m_handle->m_context` pointer
3. `m_lastChild.Acquire(this)` — blocks until all attached child subtrees have finished
4. `Detach()` from parent — removes from children list; last child `Release`s `m_lastChild`
5. Remove from cooperator's `m_contexts` list

The parent link survives the descendant wait, so acquiring `m_lastChild` joins attached
descendants transitively. This wait is not kill-aware: kill requests termination but does not
prove completion. Automatic detach queues the parent without switching to it; context retirement
finishes before the parent resumes. Explicit `Detach()` still removes a subtree immediately from
parental cancellation and joining; its caller must provide the independent lifetime contract.

This boundary does not preserve task locals, callable captures, Launchable members, or ContextVars:
their cleanup runs before `~Context()`. Drain children explicitly before destroying any such state
they borrow. A cleared Handle or `Group::Wait()` return is also not a transitive Context join; these
report their respective earlier task-completion boundaries. `SubmitSync` joins attached child
subtrees before callable destruction and return, but its own ContextVars and Context retire later.

`Context::JoinChildren(KillCause cancel = KillCause::None)` exposes this retirement boundary
before borrowed state unwinds. By default it only joins; an explicit cause first cancels attached
child trees without killing a healthy caller. Its initial wait observes caller kill/deadline,
then drains retirement even if cancellation wins. It releases its gate acquisition so the caller
can spawn and join again. Call it from the owning running context; detached trees are excluded.

After `~Context()`, `CoopContextEntry` does `ContextSwitch(EXITED)` back to the cooperator,
which returns the allocation to the `StackPool` for reuse (or frees it if the pool bucket is
full).

**Launchable note**: instances are placement-new'd onto the context's stack segment. Their C++
destructors run via `m_cleanup` (a typed destructor trampoline set by `Launch<T>`) after
`m_entry` returns but before `~Context()`. This allows Launchable members (Descriptor,
PlaintextStream, etc.) to use RAII normally — their destructors may do cooperative IO.

## Exception boundaries

An exception escaping a context body stops at `CoopContextEntry`: the runtime diagnoses it,
requests `KillCause::Exception` for that context tree and runs ordinary callable, ContextVar,
child and stack retirement. An earlier kill cause remains authoritative. Body-local state has
already unwound; callers must still join children before destroying any state those children borrow.
User destructors, kill hooks and completion callbacks must not throw.

Caller-owned submissions freeze `Status::Failed` when their body throws and join attached children
before publishing retirement. Typed submissions cancel and join attached children on either
exit path before destroying their callable; `SubmitSync` publishes false on failure after that
destruction. Asynchronous and legacy Cooperate admission results retain their existing meaning and
do not become body-success results.

`Spawn`/`Launch` construction runs synchronously before context entry. A throwing callable,
Launchable or ContextVar constructor rolls back completed ContextVars, the handle, parent-child
registration and stack allocation, then rethrows to the caller. A submitted context that cannot be
constructed follows its existing spawn-failure notification path.

Continuations are nonthrowing: `Continuation::Run` and every override are `noexcept`. The frame
and detached helpers require their callable and result construction to honor that boundary; the
scheduler does not catch continuation failures or retain an exception for Await. A contract
violation terminates. Construction before a continuation is registered remains ordinary caller code.

Subscription message handlers have their own failure boundary: they diagnose failure and retire
all arms, through the same helper for ordinary and initial buffered delivery. Undispatched items
remain in the channels. Handlers that can throw or take Control consume one item at a time;
nonthrowing value-only handlers retain batched delivery. Their continuation adapter stays
nonthrowing. Grid stealers diagnose failed Ergs, free stealer-owned storage and keep
consuming work; direct `RunErg` calls clean up owned storage and rethrow. Message-type construction
and assignment retain their existing channel contracts; these boundaries do not provide
transactional rollback for arbitrary user operations.

## Placement storage alignment

`Segment::m_bottom` retains 128-byte alignment so ContextVar's fixed offsets can hold types
aligned up to 128 bytes. This is stronger than the context-switch ABI's 16-byte stack requirement.
It also makes Context over-aligned: StackPool's release path uses `posix_memalign` with
`alignof(Context)` and debug guard-page allocation checks that the page offset preserves it.
Recycled blocks preserve the same alignment; their ownership and free operation do not change.

Spawn/Launch align the absolute address after the ContextVar region to the callable/Launchable's
alignment. If the aligned object does not fit below the segment top, both APIs return their
spawn-failure result before constructing ContextVars or moving/constructing the object, in all
build modes. Context registration is rolled back and the block returns to the pool.
Entry and cleanup use the same typed address calculation. The bump heap already aligns
absolute addresses for each allocated type. ContextVar rejects alignment above 128 bytes, and
CooperatorVar rejects alignment above its 64-byte inline-storage contract at compile time.
Detached continuations with extended alignment use matching aligned new/delete outside the
size-only pool; ordinary continuations keep their existing pool and reuse path. Frame-hosted
continuation result storage uses `alignas(Stored)`. Default typed new obtains extended alignment
from the C++ allocator automatically.
Custom submission storage receives the complete node size and alignment.

Submission-drainer stack allocation failure closes admission before entering the
scheduler. Queued work is rejected through the ordinary final-drain completion
path, so synchronous callers receive failure and teardown cannot depend on an
unspawned context. `StackPool::FailNextAllocationForTesting` injects one owner-thread
allocation refusal before Launch to exercise this path on every wake fallback.

Shutdown kill delivery and wake-reader retirement do not allocate helper stacks;
unscheduled kills run on the owner thread and queue resumed waiters. Application
drain censuses use `WakeContextCount()` and `IsWakeContext()` rather than assuming
that every transport contributes a reader. The owner records the reader before
application dispatch and withdraws it only at actual context exit. This also
lets cleanup exclude a runtime reader independently of application parentage.
