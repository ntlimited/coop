# coop/epoch/ — Epoch-Based Reclamation

Epoch-based reclamation (EBR) for shared, user-space objects accessed across contexts.
Provides safe deferred freeing when one context removes an object from a shared data structure
that another context may still be traversing.

## Core Problem

A context holds a pointer to a list node obtained from a shared structure, then yields.
Another context removes and frees that node. When the first context resumes, the pointer is
stale. EBR defers the free until all potential readers have passed a quiescent boundary.

## Design

### Epoch counter

`Manager::m_current` is a monotonically increasing `uint64_t` owned by the cooperator.
Zero is reserved as the sentinel for "not pinned." The epoch starts at 1. `Advance()` is
called by the writer to separate batches of retirements.

### Per-context pin state (`State`, `epoch.h`)

Each `Context` embeds an `epoch::State` (`Context::m_epochState`) with two independent pin slots,
each holding an epoch value or zero (`Epoch::Unpinned()`):

- `traversal` — short-lived, managed by `Manager::Enter`/`Exit` or `Guard`. Held for the
  duration of a single data-structure traversal. Set to the domain floor (`Epoch{1}`) on entry,
  cleared to zero on exit. This is intentionally a conservative quiescence marker because
  manager-local current counters are not a shared numeric epoch domain.

- `application` — long-lived, managed explicitly by the application. Held for the duration
  of a transaction or snapshot. Set to an epoch supplied by the caller (`Pin`), monotonically
  raised in place when refreshing a session's snapshot (`AdvancePin`), and cleared by `Unpin`.
  Coop internals never touch this slot. Applications that need snapshot ownership decoupled
  from any single `Context` lifetime use an intrusive `ManagedPin` registered on `Manager`
  (`Pin`, `AdvancePin` / `ManagedPin::Advance`, `Unpin`).

A cooperator may host hundreds or thousands of parked contexts whose stack segments are cold in
cache, while only active pins constrain reclamation. Active context pins are therefore tracked
intrusively on `Cooperator` rather than discovered by walking `m_contexts`:

- `Cooperator::m_activeTraversalPins` counts live context traversals. Because every traversal pins
  `Epoch{1}`, a non-zero count immediately fixes the cooperator's minimum at `Epoch{1}`.
- `Cooperator::m_applicationPins` (`ApplicationPinHeap`) is an intrusive pairing heap threaded
  through `State` and keyed by `State::application`. `Insert` (`Pin`), `IncreaseKey`
  (`AdvancePin` on a sole pin or leaf), `MinEpoch` (`PublishWatermark`, `SnapshotPins`), and
  `Count` (`SnapshotPins`) are $O(1)$; `Remove` (`Unpin`, or `~Context` of a context dying while
  pinned) and non-leaf `IncreaseKey` are amortized $O(\log K)$ in the number of actively pinned
  contexts $K$, never touching unpinned contexts and never allocating.
- `Manager::m_managedPinHead` links only actively pinned `ManagedPin` instances owned by that
  `Manager`.

### Retire queue (`RetireEntry`, `Manager`)

`RetireEntry` is an intrusive singly-linked node embedded in the object being retired.
The `reclaim` function pointer receives the `RetireEntry*`; the caller casts back to the
concrete type and frees it however it was allocated (slab return, delete, etc.).

Entries are appended to a FIFO tail and consumed from the head. Because retirement always
stamps the current epoch, the queue is monotonically ordered by `m_retiredAt`. `Reclaim`
scans the eligible prefix and stops at the first entry that is still protected.

Before invoking any reclaim callback, `Reclaim` detaches that entire prefix and subtracts
its size from the live queue's `PendingCount()`. The call owns this fixed batch even if a
callback yields or reenters `Reclaim`. Newly retired entries stay in the live queue for a
later call with a fresh boundary; a boundary computed before yielding cannot authorize
reclamation of those new entries. Nested calls may reclaim the live queue but cannot take
entries already admitted by an outer call. `PendingCount()` excludes detached batches,
including callbacks that have not yet run.

The callback loop saves each entry's successor before invocation because the callback may
free or retire that entry again. If a callback throws, its entry remains consumed; the
uninvoked suffix is prepended to the current live queue and restored to `PendingCount()`
before the exception propagates. Its older retirement epochs precede entries retired while
callbacks yielded or reentered the manager. Prefix admission and callback execution are two
O(batch) passes with no additional allocation or manager state. Retirement observers remain
attached to the live queue and receive every new `Retire` notification while a batch is active.

Reclamation condition: `entry->m_retiredAt < SafeEpoch()`. Strict less-than means an entry
retired at epoch E is not freed while any context is pinned at epoch E — it may still be
reading an object that was live at E.

Because periodic drain loops often poll `Reclaim()` when nothing is eligible, `Manager::Reclaim()`
short-circuits before paying `SafeEpoch()`'s `seq_cst` fence and cross-core scan when:

1. `m_retireHead == nullptr` (nothing retired),
2. the owning cooperator's own watermark is $\le \text{m\_retireHead->m\_retiredAt}$, or
3. the witness slot `m_lastBlockerSlot` recorded on the most recent full scan still holds a
   watermark $\le \text{m\_retireHead->m\_retiredAt}$ (`relaxed` probe).

Because the retire FIFO is monotonically ordered by `m_retiredAt`, any active pin at or below
`m_retireHead->m_retiredAt` forces `SafeEpoch()` at or below that oldest entry and guarantees zero
reclaimable items. Returning `0` on a witness hit never authorizes a free; actual reclamation
always runs the full `SafeEpoch()` fence and table scan.

### Manager lifecycle

One `Manager` instance per cooperator, created and owned by the application (not the
cooperator itself). Registered on the cooperator thread via `SetManager` / `GetManager`
(thread-local pointer). The bootstrap task that starts per-cooperator services calls
`SetManager` before any epoch operations run.

`Manager` is policy-free: it provides `Retire` (enqueue), `SafeEpoch` (compute horizon),
and `Reclaim` (free below horizon). When and how often to call `Reclaim` is a consumer
decision — typically once per scheduler loop iteration or per commit.

### Guard (RAII traversal pin)

`Guard` pins the traversal slot on construction and unpins on destruction. Traversal is a
quiescence contract, not an MVCC snapshot: it publishes epoch 1, the minimum valid epoch.
This deliberately blocks reclamation while any traversal is active and stays correct when
different cooperators' local `Manager::m_current` counters have advanced by different amounts.
Application pins retain their caller-supplied snapshot epoch.

```cpp
{
    epoch::Guard guard(manager);      // pins traversal
    auto* node = list.Find(key);      // safe to read node
}                                     // traversal unpinned
manager.Reclaim();                    // may now free node if retired
```

## Multi-cooperator support

Each running cooperator claims a dedicated 64-byte cache-line-aligned slot in the process-wide
lock-free `detail::WatermarkTable` on `Cooperator::Launch()` entry and releases it (resetting the
slot to `Epoch::Alive()`) on `Launch()` exit. `SafeEpoch()` scans `0 .. m_activeBound - 1` across
contiguous slots with `acquire` loads — no mutexes and no pointer chasing across `Cooperator`
instances. An inline root chunk covers up to 64 concurrent cooperators without heap allocation;
overflow chunks of 64 slots link lazily via atomic CAS if more than 64 cooperators run at once and
remain live for the process lifetime so scans stay wait-free.

### Watermark publish protocol

`PublishWatermark()` recomputes and publishes the local cooperator's minimum pinned epoch after
every application pin change (`Pin`, `AdvancePin`, `Unpin`, and the `ManagedPin` overloads) and on
any `Exit` that cannot take a direct fast path:

1. If `m_cooperator->m_activeTraversalPins > 0`, the minimum is `Epoch{1}`.
2. Otherwise start from `m_cooperator->m_applicationPins.MinEpoch()` ($O(1)$ pairing-heap root,
   or `Epoch::Alive()` when empty) and take the minimum across `m_managedPinHead`.
3. Record `m_epochExact` (when publishing from the cooperator's own `Manager`; clear to
   `Unpinned()` otherwise) and `release`-store the watermark into `Cooperator::m_epochWatermark`,
   the cooperator's `WatermarkTable` slot, and `m_externalWatermark` when attached.
4. On fresh reader entry (`Enter` and `Pin` from `Unpinned()`), execute a `seq_cst` fence after
   publishing so the pin is globally ordered before any subsequent structure-pointer load.
5. On monotonic snapshot refresh (`AdvancePin` from `old` to `newer` with `old <= newer < Alive()`),
   no `seq_cst` fence is required and no transient `Alive()` value is published: both the pre-store
   watermark ($\le \text{old} \le \text{newer}$) and the post-store watermark ($\le \text{newer}$)
   block reclamation of every epoch $\ge \text{newer}$, while the `release` store orders all prior
   reads of `[old, newer)` data before any reclaimer's `acquire` load observes the raised horizon.

`Enter` increments `m_activeTraversalPins`, publishes `Epoch{1}` directly without consulting the
heap or managed pins, and executes the `seq_cst` entry fence. Every watermark update and
`SnapshotPins()` query is therefore independent of the total number of contexts parked on the
cooperator.

### Exit fast paths and `m_epochExact`

When an `Exit` decrements `m_activeTraversalPins` and other traversals are still open
(`m_activeTraversalPins > 0`), the minimum remains `Epoch{1}` and `Exit` stores `Epoch{1}`
immediately.

When the last open traversal exits (`m_activeTraversalPins == 0`), even an $O(1)$
`PublishWatermark()` would dereference the pairing-heap root on a cold parked context's stack and
check `m_managedPinHead`. For the common non-overlapping lookup on the cooperator's own `Manager`
(`Cooperator::m_epochMgr`), `Cooperator::m_epochExact` caches the pre-traversal minimum on the
same cache line as `m_epochWatermark` so `Exit` can restore it directly.

Because a `PublishWatermark()` evaluation sees every context pin on the cooperator plus only the
calling `Manager`'s `m_managedPinHead`, only `Cooperator::m_epochMgr` sees every pin on a
single-manager cooperator. `m_epochExact` is written and read only by that own `Manager` and
cleared by every other writer under one invariant:

> `m_epochExact` is either `Unpinned()` (0, "not known") or the exact minimum over the pins
> visible to `Cooperator::m_epochMgr` when `PublishWatermark()` last ran on it, with no pin added
> or invalidated since except a single open traversal.

- `PublishWatermark()` on the own `Manager` stores its result in `m_epochExact` as well as
  publishing it (while a traversal is open that result is `Epoch{1}`, so a subsequent final `Exit`
  sees `1` and recomputes). `PublishWatermark()` on any other `Manager` stores `Unpinned()`,
  because its evaluation omits the own `Manager`'s managed pins.
- `Enter` leaves `m_epochExact` intact for a sole traversal and clears it to `Unpinned()` whenever
  another traversal is already active (`++m_activeTraversalPins > 1`).
- Once `m_activeTraversalPins` reaches zero, `Exit` through the own `Manager` restores
  `m_epochExact` directly when it is above `Epoch{1}`; otherwise, and always through any other
  `Manager`, it runs `PublishWatermark()`.
- `~Manager` (which resets the watermark to `Alive()` regardless of remaining pins),
  `SetExternalWatermark`, and `Context::~Context` of a context dying while holding a traversal or
  application pin all clear `m_epochExact` to `Unpinned()`. `Context::~Context` also decrements
  `m_activeTraversalPins` and unlinks `m_epochState` from `m_applicationPins` so no dangling
  pointer or phantom traversal count outlives the stack segment, while leaving the published
  watermark low until the next publication heals it.

Why the own `Manager`'s `Exit` may publish `m_epochExact`: from the evaluation that wrote
`m_epochExact = E` until this `Exit`, the only pin added was the traversal now exiting (any other
pin change ran `PublishWatermark()` and overwrote the word with `1` or `Unpinned()`, and any
overlapping `Enter`, `~Manager`, `SetExternalWatermark`, or pinned-context death cleared it).
Every remaining pin visible to the own `Manager` was present when `E` was computed and is
therefore $\ge E$. Publishing a value at or below the true minimum can only delay reclamation,
never allow a premature free. A second `Manager` on the same cooperator never restores the word,
and its pin mutations and destructor clear it.

Whether more than one `Manager` may exist per cooperator is a design question this document does not
decide: production code builds one, and tests build second ones.

Since only the cooperator's own thread ever writes the watermark, no CAS is needed. The release
store and acquire scan carry the pin value; the fences provide the ordering across the distinct
watermark and structure-pointer atomics.

An explicit Coordinator or semaphore signal still establishes an ordinary happens-before chain:

```
B: watermark.store(E, release)
B: signal to A (semaphore.release / coordinator.Release)
A: signal from B (semaphore.acquire / coordinator.Acquire)
A: watermark.load(acquire)  → sees E
```

### SafeEpoch

Wait-free $O(\text{active slots})$ contiguous `acquire` loads over `detail::WatermarkTable`.
Returns the global minimum across all launched cooperators (plus the calling cooperator's local
watermark if unlaunched). Unoccupied slots and cooperators whose `Manager` has been destroyed hold
`Epoch::Alive()`. `SafeEpoch` executes a `seq_cst` fence after the caller's physical unlink and
before scanning watermarks. Together with the post-pin reader fence, this closes the unsignalled
store-buffering race: the reader cannot obtain the pre-unlink pointer while the reclaimer also
misses its pin.

### State fields

`State::traversal` and `State::application` remain plain (non-atomic) `Epoch` values.
They are read and written only on the owning cooperator's thread. The watermark atom is
the only cross-thread visibility boundary.

### Cross-cooperator Coordinator limitation

`Coordinator` manipulates a single cooperator's context queues (blocked → yielded). It is
not safe to use across cooperators. Use `Cooperator::Submit` or OS primitives
(`std::binary_semaphore`) for cross-cooperator synchronization.
