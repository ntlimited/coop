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

Each context carries a `State` in its `ContextVar` slot (file-scope `s_state` in `epoch.cpp`).
Two independent slots, each pinned at an epoch value or zero (unpinned):

- `traversal` — short-lived, managed by `Manager::Enter`/`Exit` or `Guard`. Held for the
  duration of a single data-structure traversal. Set to the domain floor (epoch 1) on entry,
  cleared to zero on exit. This is intentionally a conservative quiescence marker because
  manager-local current counters are not a shared numeric epoch domain.

- `application` — long-lived, managed explicitly by the application. Held for the duration
  of a transaction or snapshot. Set to an epoch supplied by the caller (`Pin`), cleared by
  `Unpin`. Coop internals never touch this slot.

`SafeEpoch` scans all contexts on the cooperator and returns the minimum non-zero value
across both slots. If no context is pinned, it returns `UINT64_MAX` (everything reclaimable).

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

`SafeEpoch` reads `m_epochWatermark` from every cooperator in the global registry via
`Cooperator::VisitRegistry`. Each watermark is an `std::atomic<Epoch>` stored in the
`Cooperator` struct itself, published by `Manager::PublishWatermark()`.

### Watermark publish protocol

`PublishWatermark()` is called after every pin/unpin (`Exit`, `Pin`, `Unpin`, and the managed
variants). `Enter` publishes without scanning: the traversal pin is `Epoch{1}`, and no pin of any
kind is lower (every pinned epoch is at least 1), so the minimum over any set containing it is
exactly 1. Entry cost is therefore independent of how many contexts are parked on the cooperator.

A full recomputation does the following:

1. Scan all contexts on the local cooperator — `State` fields are non-atomic (same thread).
2. Compute `min(traversal, application)` across all contexts, defaulting to `Alive()`.
3. `release`-store the result into `Cooperator::m_epochWatermark`.
4. On reader entry, execute a `seq_cst` fence before the caller may load a structure pointer.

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

O(cooperators) atomic reads. Returns the global minimum across all cooperator watermarks.
A cooperator whose Manager has been destroyed resets its watermark to `Alive()` in `~Manager`.
`SafeEpoch` executes a `seq_cst` fence after the caller's physical unlink and before loading
watermarks. Together with the post-pin reader fence, this closes the unsignalled store-buffering
race: the reader cannot obtain the pre-unlink pointer while the reclaimer also misses its pin.

### State fields

`State::traversal` and `State::application` remain plain (non-atomic) `Epoch` values.
They are read and written only on the owning cooperator's thread. The watermark atom is
the only cross-thread visibility boundary.

### Cross-cooperator Coordinator limitation

`Coordinator` manipulates a single cooperator's context queues (blocked → yielded). It is
not safe to use across cooperators. Use `Cooperator::Submit` or OS primitives
(`std::binary_semaphore`) for cross-cooperator synchronization.
