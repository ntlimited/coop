# IKWIAD Non-Yielding Bursts, Exotic Register Leases, and Zero-Instruction Read-Side RCU

A stackful cooperative runtime pays a structural tax whenever compiler or library primitives defend
against preemption that cannot occur. On an ordinary OS thread, any instruction may lose the CPU to
another thread sharing the same address space or to a kernel context switch; thread-wide hardware
state belongs to the thread, temporary scratch buffers must live on each thread's stack or heap, and
concurrent memory reclamation requires explicit read-side stores and memory barriers to announce a
reader's presence.

Inside `coop`, a `Context` never migrates across OS threads and is never preempted by another
`Context` on its owning `Cooperator`. Nothing else runs on that OS thread until the active context
reaches an explicit suspension boundary (`Yield`, `Block`, blocking `io::*`, `WaitWithoutYield`, or a
switching `Spawn`/`Launch`). Making "this lexical region does not suspend" a first-class, zero-cost
contract (`NoYieldScope`) unlocks two tightly coupled primitive families:

1. **`coop::burst` and `coop::reg` (`coop/burst.h`)** — caller-saved-everything step pipelines
   (`COOP_PRESERVE_NONE`), cold slow-path isolation (`ColdSlowPath`, `ColdCall`, `ColdYield`),
   thread-scoped exotic hardware register leases (`FpModeLease`, `Avx512BurstLease`,
   `AmxTileLease`) with pre-park `XINUSE` scrubbing, and a lazily allocated per-cooperator L1
   scratchpad (`BurstScratchLease`).
2. **`coop::rcu` (`coop/rcu.h`)** — userspace `CONFIG_PREEMPT_NONE` Quiescent-State-Based
   Reclamation (QSBR) whose read-side critical section (`rcu::Guard`) emits **zero machine
   instructions** in release builds.

---

## 1. `NoYieldScope` and `BurstToken`

`NoYieldScope` marks a lexical scope in which the running context promises not to suspend:

```cpp
{
    coop::NoYieldScope burst("probe_step");
    coop::BurstToken tok = burst.Token();
    acc = RunStep(tok, state, acc);
}
```

### IKWIAD release vs verification semantics

- **Release (`NDEBUG && !COOP_ENABLE_BURST_CHECKS`)**: `NoYieldScope` is an empty, trivially
  destructible type (`std::is_empty_v<NoYieldScope>`) whose constructor and destructor compile to
  zero instructions and zero bytes when embedded via `[[no_unique_address]]`.
- **Debug or explicit burst checks (`!NDEBUG || COOP_ENABLE_BURST_CHECKS`)**: construction increments
  `Cooperator::m_noYieldDepth` and records the outermost site label. Any suspension site (`Yield`,
  `Block`, `Unblock` direct handoff, context-switching `Spawn`/`Launch`, `Handle::WaitWithoutYield`,
  `rcu::PollReclaim`, `rcu::Synchronize`) checks `m_noYieldDepth == 0` and aborts after printing the
  active outermost site string.
- **Debug exit hygiene**: when the outermost `NoYieldScope` exits in debug builds, the runtime
  poisons volatile caller-saved vector registers (`xmm0..xmm15` via legacy 128-bit SSE2 on `x86-64`
  so upper `XINUSE` bits are untouched; `v0..v7` and `v16..v31` on `aarch64`, preserving
  callee-saved `d8..d15`) and offers `Context::SchedulingCheckpoint()` when adversarial scheduling is
  active and no `ThunkScope`, epoch traversal pin, scratch lease, or debug borrow is held.

`BurstToken` is an empty, trivially copyable tag with a private default constructor befriending only
`NoYieldScope`. Accepting `BurstToken` by value in a non-yielding kernel proves at compile time that
every caller holds an active `NoYieldScope` (or a register, scratch, or RCU lease embedding one) at
zero register cost under the System V ABI.

---

## 2. `COOP_PRESERVE_NONE` and Cold Slow-Path Split

Indirect step pipelines (interpreters, vectorized operator stages, state-machine dispatchers) suffer
under standard System V and AAPCS64 calling conventions because every indirect callee must spill and
restore any callee-saved registers it touches, even when the caller keeps its own hot working set in
registers across the dispatch loop.

- **`COOP_PRESERVE_NONE`** expands to `[[clang::preserve_none]]` on Clang (`x86_64` and `aarch64`)
  and to empty on GCC. Pairing `COOP_PRESERVE_NONE` with `BurstToken` makes all general-purpose and
  vector registers caller-managed across step boundaries inside a non-yielding burst while remaining
  100% compatible with `_coop_switch_context` across suspension boundaries outside the burst.
- **`ColdSlowPath` / `ColdCall` / `ColdYield`** isolate rare refill, logging, or budget-driven
  cooperative yield branches behind `[[gnu::noinline, gnu::cold]]` (and `COOP_PRESERVE_ALL` for
  `ColdCall` and `ColdYield`), shifting register save/restore traffic into the cold callee's frame so
  the hot loop avoids prologue spills and dynamic stack realignment (`DRAP`).

---

## 3. Exotic Register Leases and Pre-Park `XINUSE` Hygiene (`coop::reg`)

coop's context switch (`_coop_switch_context`) deliberately omits thread-wide floating-point control
registers (`MXCSR`, `FPCR`) and volatile wide vector/matrix state (`YMM`/`ZMM`/`k0..k7`/`TMM`) so
ordinary fiber switches stay minimal (see `docs/context_switch_core_01.md`). `coop::reg` provides two
complementary guarantees for code that uses those hardware features inside a burst.

### Scoped floating-point control (`reg::FpModeLease`)

`FpModeLease` embeds `NoYieldScope`, snapshots `MXCSR` (`x86-64`) or `FPCR` (`aarch64`), computes the
requested control word (`FpMode::FlushDenormals` for `FTZ|DAZ` on `x86-64` and `FZ` on `aarch64`, plus
directional rounding modes), writes the hardware register **only when the value actually changes**
(avoiding serializing control-register pipeline flushes on nested identical leases), and restores the
saved value unconditionally in `~FpModeLease()` before `~NoYieldScope()` runs. Sibling contexts on
the same cooperator never observe mutated floating-point modes.

### Pre-park `XINUSE` scrubbing (`reg::Avx512BurstLease` and `reg::AmxTileLease`)

On modern `x86-64` processors, touching AVX-512 upper registers (`zmm16..zmm31`, `k0..k7`, upper
`YMM`/`ZMM` halves) or Intel AMX tiles (`tmm0..tmm7`) marks the corresponding hardware `XINUSE`
state-component bits (`XGETBV(1)` bits `2, 5, 6, 7, 17, 18`). Even after the burst finishes and those
registers hold dead values, the Linux kernel must save and restore up to ~2.5 KiB of AVX-512 state
and 8 KiB of AMX tile state via `XSAVES`/`XRSTORS` every time the OS thread enters and wakes from a
blocking kernel sleep (`io_uring` `WaitAndPoll()`).

Instead of scrubbing registers after every short burst — which would discard cached AMX tile
configuration (`ldtilecfg`, ~45 cycles) between back-to-back bursts on the same cooperator —
`Cooperator` tracks a single owner-local byte `m_dirtyXState` and a 64-bit `m_activeTileCfgHash`:

- `reg::Avx512BurstLease` embeds `NoYieldScope` and sets `kDirtyHiZmm` (one byte store in release).
- `reg::AmxTileLease` embeds `NoYieldScope`, compares the `TileConfig` fingerprint against
  `m_activeTileCfgHash` (executing `ldtilecfg` only on a shape miss), and sets `kDirtyAmxTiles`.
  `reg::AmxSupported()` verifies CPUID, OS `XCR0` bits `17|18`, and requests process-wide Linux
  kernel dynamic XSTATE permission (`ARCH_REQ_XCOMP_PERM` / `ARCH_GET_XCOMP_PERM` for bit 18) once.
- Right before parking in `m_uring.WaitAndPoll()` (including `WaitTiered`),
  `Cooperator::ScrubDirtyXState()` checks `if (m_dirtyXState != 0) [[unlikely]]`:
  - `kDirtyAmxTiles`: executes `tilerelease` and clears `m_activeTileCfgHash = 0`, returning
    `XTILECFG` (bit 17) and `XTILEDATA` (bit 18) to `XINUSE = 0`.
  - `kDirtyHiZmm`: snapshots live `MXCSR` (`stmxcsr`) and executes standard-form `XRSTOR` with
    `RFBM = 0xE4` against a zeroed `XSTATE_BV == 0` header (unlike `vzeroupper` + `vpxorq`/`kxorw`,
    which leave `XINUSE` bits 5 and 7 modified on Intel Xeon), returning `YMM_Hi128` (bit 2),
    `Opmask` (bit 5), `ZMM_Hi256` (bit 6), and `Hi16_ZMM` (bit 7) (`0xe4`) to `XINUSE = 0`.

Cooperators that never use AVX-512 or AMX bursts execute one predicted-not-taken byte test before
kernel sleep.

---

## 4. Per-Cooperator L1 Burst Scratchpad (`BurstScratchLease`)

Allocating 64-byte-aligned working buffers on a 16 KiB fiber stack forces dynamic stack realignment
(`DRAP`) in function prologues, consumes scarce stack headroom, and scatters hot working sets across
distinct cold fiber stacks rather than reusing core-local L1D cache lines.

`Cooperator` owns a lazily allocated, 4096-byte-aligned scratch slab (default `64 KiB` via
`CooperatorConfiguration::burstScratchBytes`, backed by `posix_memalign` and `MADV_HUGEPAGE` on first
use; **zero bytes allocated** on cooperators that never acquire a lease). `BurstScratchLease` embeds
`NoYieldScope`, bump-allocates aligned slices in two ALU operations on the relative watermark offset,
poisons/unpoisons slices and alignment gaps under AddressSanitizer, and rewinds the watermark in
`~BurstScratchLease()`. Every context switch asserts `m_burstScratchOffset == 0` in debug builds.

---

## 5. Zero-Instruction Read-Side RCU (`coop::rcu`)

### Why cooperative scheduling makes read-side RCU free

General-purpose userspace EBR (`coop::epoch::Guard`) allows a context to hold an application pin or
be inspected at arbitrary moments, so entering a traversal requires writing a watermark and issuing a
`seq_cst` store-buffer fence (~5–15 ns per guard).

When readers only need short, non-yielding pointer traversals, `NoYieldScope` provides the exact
invariant of a `CONFIG_PREEMPT_NONE` Linux kernel CPU:

1. No context inside `rcu::Guard` can suspend or migrate.
2. No parked (`YIELDED` or `BLOCKED`) context on a cooperator can be mid-`rcu::Guard`.
3. Therefore, **every scheduler dispatch point on `Cooperator` and every idle `WaitAndPoll()` sleep
   is a global quiescent state for every context on that cooperator**.

`rcu::Guard` embeds `NoYieldScope` bracketed by compiler-only `std::atomic_signal_fence`s. In
release builds it emits **zero machine instructions**: reading an RCU-protected pointer via
`rcu::Load(ptr, guard)` is a single acquire load (`mov` on `x86-64`, `ldar` on `aarch64`).

### Grace-period protocol and idle-cooperator immunity

- **Global epoch**: `g_rcuGlobalEpoch` sits isolated on its own 64-byte cache line and advances by 2
  (`2, 4, 6, ...`) only when a writer retires data or calls `rcu::Synchronize`. When no writer is
  retiring objects, the cache line remains in **Shared (`S`)** state across all cores.
- **Scheduler fast path**: at context resumptions and direct switches, `Cooperator::RcuQuiesce()`
  performs one relaxed load of `g_rcuGlobalEpoch` and compares it against owner-local
  `m_rcuLocalEpoch` (~0.25 ns, zero stores, zero fences). Only when a writer has bumped the global
  epoch does `RcuQuiesceSlow` acquire-load the new epoch and release-store `(epoch | 1)` into the
  cooperator's dedicated 64-byte-aligned slot in the lock-free global slot table (64 inline slots
  plus lazy overflow chunks).
- **Offline idle parking**: around `WaitAndPoll()`, the cooperator calls `RcuOffline()` (storing `0`
  with `seq_cst` ordering) and `RcuOnline()` upon wake (publishing `global | 1` followed by a
  `seq_cst` barrier). Reclaimers treat `0` slots as quiescent immediately, so parked cooperators
  never block memory reclamation and never receive wakeup interrupts for grace periods.
- **Reclamation**: writers unlink with release/acq_rel stores, enqueue retired nodes on their
  cooperator via `rcu::Retire` (or `rcu::RetireBatch`), and reclaim asynchronously via non-blocking
  `rcu::PollReclaim()` or wait cooperatively via `rcu::Synchronize(ctx)` (which functions
  unconditionally, including on killed contexts during RAII teardown).

---

## Covenants

- **Never suspend inside `NoYieldScope` or `rcu::Guard`.** Any operation that can switch contexts or
  park the OS thread (`Yield`, `Block`, `CoordinateWith`, blocking `io::*`, `WaitWithoutYield`,
  switching `Spawn`/`Launch`) invalidates volatile register leases, scratch watermarks, and RCU grace
  periods.
- **Restore thread FP controls before `NoYieldScope` exit.** `FpModeLease` restores `MXCSR`/`FPCR` in
  its destructor body before its embedded `NoYieldScope` member destructs. Manual `MXCSR`/`FPCR`
  edits outside `FpModeLease` remain governed by the context-switch ABI contract.
- **Gate exotic ISA helpers on runtime capability checks.** `ScrubDirtyXState()` and `AmxTileLease`
  must never execute AVX-512 or AMX instructions unless `reg::Avx512Supported()` /
  `reg::AmxSupported()` (including OS `XCR0` and Linux `ARCH_GET_XCOMP_PERM`) succeeded.
- **`rcu::Synchronize` must complete unconditionally on killed contexts.** Memory reclamation safety
  cannot short-circuit on cancellation; teardown paths rely on grace periods completing in full.
