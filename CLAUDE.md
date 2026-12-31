# Project: coop

## Overview

The `coop` project is a low level library for cooperative multitasking in C++. It prioritizes:
* High performance that trusts developers to know what they are doing
* Opinionated abstractions
* Safety, but not at the expense of performance of the above

## Code Organization
```
coop/           - Source files (.cpp)
build/debug/    - Debug build artifacts (git-ignored)
build/release/  - Release build artifacts (git-ignored)
tests/          - GTest code used to validate library behavior
benchmarks/     - Benchmark code to evaluate performance of the library and of alternative idioms
```

## Coding Standards

### Style
- 4-space indentation, no tabs
- Max line length: 100 characters, but sanity prevails
- `PascalCase` is used for classes, methods
- Member variables are prefixed with `m_`
- `NULL` should never be used, use `nullptr` instead
- Comments should be used liberally to document wider intent and goals, but code should speak for itself
- Multiline comments should be avoided. Comment blocks should have a trailing, empty `//` line to
  improve visual separation

### Documentation and comments

Write docs and comments for a reader who did not build the thing, not as notes from someone who did.

- **Motivate before mechanism.** Lead with why a thing exists, or the problem it solves, then how it
  works. A mechanism stated without its motivation reads as noise even when it is correct — and the
  author who just built it is the one least able to notice, because they supply the missing
  motivation automatically. Re-read durable prose cold, as a stranger to the project, before calling
  it done.
- **Describe the design as it is, not as a delta from how it was built.** Avoid development-journey
  residue ("we changed X to Y", "this used to …", "brought it down from …"); the reader never saw the
  prior state.
- **Keep process artifacts out of durable docs** — no commit hashes, no "as discussed", no reference
  that only makes sense mid-development.

### Best Practices
- Patterns that stack allocate, or enable stack allocation, are preferred
- RAII should be used wherever possible
- Thread locals are explicitly disallowed outside of `::coop::Cooperator__thread_cooperator`
- stdint types (`int64_t`, `uint8_t`) are encouraged over `int`, `unsigned char` where possible/
  appropriate
- All I/O calls should be implemented through the coop::io patterns. Syscalls likely should as well.
- Use separate `build/release` and `build/debug` directories for release and debug mode builds
  respectively
- Whenever context needs to be gathered at sufficient cost, suggest changes for CLAUDE.md directives
  that will reduce future costs.
- Prefer CRTP and contiguous layout over ABC inheritance for hot-path objects. Pure-virtual
  interfaces are API-boundary sugar (handler signatures, test seams), not data-owning base classes.
  See `DESIGN_IDIOMS.md` for the three-level pattern (Interface → CRTP → Final).

### Error Handling
- Errors should bubble up using a checked-return pattern

### Cross-Architecture (x86-64 / aarch64)
- coop targets both x86-64 and aarch64. Both must build and pass all tests
- **Memory ordering**: x86-64 TSO makes `relaxed` safe for flag-style atomics; aarch64's weak
  model does not. Use `detail::kStoreFlag` / `detail::kLoadFlag` from
  `coop/detail/memory_order.h` for cross-thread flag variables (shutdown, submission signals).
  Use explicit `acquire`/`release` for data-publishing patterns (epoch watermarks, skip list
  pointers)
- **Arch-conditional intrinsics**: any new SSE/AVX usage must have an aarch64 path
- **Build flags**: x86-64 uses `-msse4.2`; aarch64 uses `-march=armv8.2-a+crc` (Graviton2+
  baseline, enables LSE atomics). Set in `CMakeLists.txt`

## Architecture Notes

The library revolves around `Cooperator` and `Context` instances. The latter provide the stacks
which code runs on, and the former handles cooperating between them. The most fundamental building
block that ties these together is the `Coordinator`, which functions as a mutex facsimile and allows
one `Context` to block on action by another.

All actual "blocking" operations are forbidden, ideally including syscalls which should be dispatched
via the `coop::io` system which is built on top of `io_uring`.
The bounded exception is `io::Handle::WaitWithoutYield()` for an explicitly non-yielding resource
boundary: a running application context on the Handle's owning cooperator may block that OS thread
while driving the native ring to full Handle completion. It never replaces ordinary cooperative
`Wait()`/`WaitKill()` implicitly, and cannot depend on another local context running for progress.

### Context (`coop/context.h`)
Contexts are the unit of execution. Each has its own stack segment allocated by the Cooperator.
```cpp
ctx->SetName("name");
ctx->Yield();           // cooperate — return control to scheduler
ctx->YieldFast();       // caller-saved preserve_none yield + quiet lone-context elision
ctx->Checkpoint();      // inline zero-spill hot-loop safepoint
ctx->IsKilled();        // check kill signal
ctx->GetCooperator();   // owning cooperator
ctx->Parent();          // parent context (tree structure)
ctx->Detach();          // disassociate from parent
```
Contexts form a parent-child tree. Killing a parent kills its children.

**Naming note**: `Context::Handle` is a lifecycle handle to a spawned context (for kill/tracking).
`io::Handle` is an io_uring operation handle (for async IO). They are unrelated.

### Free Functions (`coop/self.h`, `coop/cooperator.hpp`)
Thread-local convenience functions that avoid explicit cooperator/context references:
```cpp
Context* Self();              // current context
bool Yield();                 // cooperate
bool YieldFast(bool force = false); // caller-saved preserve_none yield
bool Checkpoint();            // inline zero-spill hot-loop safepoint
bool IsKilled();              // check kill signal
bool IsShuttingDown();        // check cooperator shutdown
Cooperator* GetCooperator();  // thread-local cooperator
io::Uring* GetUring();        // thread-local uring
```

`Spawn` and `Launch` are also available as free functions (template, in `cooperator.hpp`):
```cpp
Spawn([](Context* ctx) { ... });
Spawn(config, [](Context* ctx) { ... }, &handle);
Launch<MyHandler>(config, fd, ...);
Launch<MyHandler>(args...);
```

### StackPool (`coop/stack_pool.h`)
Size-class allocator for context stack segments, owned by `Cooperator`. 9 power-of-2 buckets
(4KB–1MB) with tiered retention caps and per-bucket circular rings (LIFO hot reuse, FIFO oldest
eviction) whose cache-hit pop/push and `constexpr RoundUpStackSize` inline directly on the
spawn/exit hot path. Stack sizes in `SpawnConfiguration` are transparently rounded up.
`s_defaultConfiguration` uses 16KB (or 64KB under AddressSanitizer/ThreadSanitizer);
`s_microConfiguration` (`COOP_MICRO_STACK_SIZE`) provides a 4KB microstack preset for leaf tasks
and dense fan-out (expanding automatically to `COOP_DEFAULT_STACK_SIZE` under sanitizers).
Explicit stack sizes and the `COOP_DEFAULT_STACK_SIZE` build override take precedence. See
`coop/CLAUDE.md` for internals.

### Spawn vs Launch (`coop/cooperator.h`)
Two ways to create contexts:
- `bool Spawn(Fn const& fn)` — lambda copied to context stack, for simple one-off tasks
- `LaunchResult<T> Launch<T>(Args&&...)` — Launchable subclass; `spawned` is whether a
  context was created, `object` is live only if it yielded. `if (!Launch<T>(...))` means
  spawn failed, not "already finished".

Both accept optional `SpawnConfiguration` and `Context::Handle*`.
Both are available as free functions (prefer these) or as `Cooperator` methods.

### Submit (`coop/cooperator.h`)
Cross-thread API for queuing work onto a cooperator from external threads. Uses eventfd for
wake notification by default and an intrusive linked list (unbounded, no capacity limit).
The scheduler drains submissions on every iteration, after polling and between resume batches.
`CooperatorConfiguration::tieredWake` opts into an experimental store/monitor/MSG_RING
notification protocol; it retains the same queue and admission rules and is disabled by
default. See `docs/tiered_wake_01.md` for the protocol, resource budgets and limitations.
`Cooperate` is the in-context sibling: the spawn-result countdown is embedded in
`CooperateHandle` and notifies on the caller, so the target never heap-allocates
to notify.
```cpp
// Fire-and-forget with lambda (heap-allocated, freed after execution)
cooperator.Submit([&](Context* ctx) { ... });
cooperator.Submit([&](Context* ctx) { ... }, config);

// Blocking: caller blocks until the spawned context completes
cooperator.SubmitSync([&](Context* ctx) { ... });

// Legacy function-pointer style (wraps to template Submit)
cooperator.Submit(&MyFunc, argPtr);
cooperator.Submit(&MyFunc, argPtr, config);
```
`Cooperate(CooperateSubmission&)` queues a caller-owned one-shot slot from any thread. Include
`coop/cooperate_submission.h` and provide a body function and borrowed state; no submission,
cancellation or completion allocation is needed. The target still allocates its execution stack.
The slot's optional nonblocking completion callback runs once on the thread retiring the work;
executed work completes on the target owner after worker retirement. The callback must not yield
or block and cannot assume an active context. `Wait(ctx)` joins the body, attached child subtrees,
callable/context-variable cleanup, context retirement, callback and queued cancellation
notifications. A killed waiter requests cancellation and still joins; `CancelAndWait(ctx)` requests
it explicitly. `Cancel()` alone is only a request and may run on any thread. Queued cancellation
prevents body invocation. `Cancelled` and `Refused` guarantee no body invocation; `Killed` means
an invoked body returned with its context killed, so effects may have occurred. `Failed` means
the body threw: the exception is diagnosed and attached children are cancelled and joined before
retirement. `Completed` is
frozen when the body returns normally, including when cancellation arrives during later cleanup.
Retain the slot and borrowed state until `Wait` returns or a plain-thread successor observes
`IsRetired()`. The callback itself cannot free either: final latch publication follows it.
`IsRetired()` stays false during an active Wait. Join concurrent API calls before freeing, and keep
the target until retirement; destroying an unlaunched target retires its queue. Detached work must
not borrow caller storage. A slot is not reusable: repeated submission returns false unchanged.
Idle Wait returns Idle; concurrent waiters and destruction before retirement terminate in all builds.

A pool can instead transfer an idle slot with `slot.SubmitDetached(target, retire)`.
The nonblocking `noexcept` retirement callback receives the same state and status after
completion and the last latch access. It can destroy the enclosing record or reconstruct
the slot immediately. Transfer is exclusive, including when admission fails synchronously.
Do not wait, cancel, poll or touch the transferred slot. Keep the target alive through
submission return and retirement. Detached here describes ownership of the slot. Attached
children still join normally.

The callable overloads accept a borrowed `StorageAllocator` for the node and captures.
For example, a consumer that accounts all memory can use a bounded pool per caller.
```cpp
target.Submit(std::move(task), config, &pool);
target.SubmitSync(std::move(syncTask), config, &pool);
target.Cooperate(std::move(remoteTask), &handle, config, &pool);
```
The allocator must support concurrent producers and cross-thread release. Keep it alive
until all storage is returned. A spawn handle alone cannot establish this. Allocation
refusal (including default nothrow new) or closed admission returns false. Construction
of the user's callable may itself throw. Remote asynchronous success means queued.
A later spawn failure destroys the callable and reports false to a supplied handle.
`SubmitSync` also returns false on spawn or body failure. Both success and failure join
attached children and destroy the callable before the synchronous reply.
An external `Context::Handle::Kill()` relies on the shutdown sweep if the target is shutting
down. Otherwise, a failed synchronous kill submission diagnoses the lost kill and aborts.

Configure `CooperatorConfiguration::stackPool.storage` separately to account target stacks
and pool metadata. Stacks can remain cached across requests. The submission allocator
does not cover allocations inside the user's code or cooperator initialization.

### Launchable (`coop/launchable.h`)
OOP alternative to lambda spawning. Subclass, implement `virtual void Launch() final`. Instance is
placement-new'd onto the context's stack segment.
```cpp
struct MyHandler : Launchable {
    MyHandler(Context* ctx, int fd, ...) : Launchable(ctx), m_fd(fd), ... {
        ctx->SetName("MyHandler");
    }
    virtual void Launch() final { /* runs on own context */ }
    io::Descriptor m_fd;
};
auto r = Launch<MyHandler>(fd, ...);
if (!r) { /* spawn failed */ }
// r.object is live only if Launch() yielded
```

### CountdownLatch (`coop/countdown_latch.h`)
One cooperative waiter joins a fixed number of arrivals from any thread without
per-latch allocation or kernel objects. Reset before publication, arrive exactly
N times, and retain storage through Wait. WaitKill reports cancellation promptly
and then drains accepted arrivals. Completion uses the owner's existing wake
transport, including tiered wake when configured. Registered waits retain the
scheduler and its wake transport through shutdown. See `docs/countdown_latch.md`.

### Coordinator (`coop/coordinator.h`)
Mutex facsimile — one context holds, others block in a FIFO queue.
- `TryAcquire(ctx)` / `Acquire(ctx)` — non-blocking / blocking
- `Release(ctx)` — unblocks head of wait list
- `Flash(ctx)` — barrier: wait, acquire, release (serialization point)

### Semaphore (`coop/semaphore.h`)
Counting admission gate, and the reference pattern for layering coordination on
`Coordinator`: each blocked acquirer parks on its own stack-resident Coordinator (as
`io::Handle` does), and `Release` grants strictly FIFO — no barging (a large waiter at
the head is not passed by smaller acquires). `Acquire(ctx, n)` / `AcquireKill(ctx, n[,
timeout])` / `TryAcquire(n)` return an RAII `Permit`; abandonment (kill/timeout) withdraws
the reservation cleanly. `Permit` is movable — including into a spawned child
(`[p = std::move(permit)]`), which is how bounded fan-out hands admission to children.
Single-cooperator, atomic-free. Zero cost unused (two words + empty list; the uncontended
acquire is a counter check).

### Group (`coop/group.h`)
Structured-concurrency scope (errgroup / JoinSet / gate). `Go(fn)` spawns a child under
the group; the destructor (or `Wait()`) joins all children so none outlive the scope.
Fail-fast: the first child returning `false` cancels its siblings via `Handle::Kill`
(which they observe through kill-aware waits) and makes `Wait()` return false.
The implicit `Go(fn)` configuration uses `s_defaultConfiguration` (16 KiB normally,
64 KiB in sanitizer builds). It does not inherit its parent's stack size or priority;
`Spawn(fn)` inside a context does inherit both. Use `Go(config, fn)` to choose explicitly.
`SetLimit(n)` bounds in-flight children through a Semaphore — `Go` blocks the owner at the
limit. Child fns return `bool` (true = ok) or `void` (always ok) and must be kill-aware
for cancellation to reach them (`CoordinateWithKill`, `io::*Kill`, `chan::RecvKill` /
`SendKill`). Complementary to kill trees: a kill tree propagates termination down; a
Group drains up and can refuse/cancel work.

### Deadlines & kill cause (`coop/context.h`)
`Context` carries an optional deadline (`SetDeadlineIn`/`SetDeadline`, absolute
monotonic-us; children inherit at spawn, tightening-only) enforced at the
`CoordinateWithKill` chokepoint: a wait past the budget kills the tree and reports
`Killed()`. `WhyKilled()` returns the first cause (`Kill`/`Deadline`/`Drain`/`Exception`),
which picks the HTTP status and metric bucket. `OnKill(hook)` registers a stack-resident
kill hook (a cheap `ShutdownOnKillGuard` for the no-context case). All zero cost when
unset (one predicted-not-taken branch; the deadline body is out-of-line).

### CoordinateWith / CoordinateWithKill (`coop/coordinate_with.h`)
`CoordinateWith` blocks the calling context until one of the given coordinators or signals is
released. Arguments may be `Coordinator*` or `Signal*` in any combination, with an optional
trailing `time::Interval` timeout. Signal arguments are converted internally and cleaned up
automatically. **CoordinateWith does NOT implicitly include the kill signal.**

`CoordinateWithKill` is sugar that prepends the context's kill signal as the first argument,
delegates to `CoordinateWith`, and translates index 0 (kill) to the `Killed()` sentinel.
```cpp
auto result = CoordinateWith(ctx, &coord);           // no kill awareness
auto result = CoordinateWithKill(ctx, &coord);       // kill-aware
auto result = CoordinateWith(ctx, &signal, &coord);  // explicit Signal*
auto result = CoordinateWith(ctx, &coord, timeout);  // with timeout
auto result = CoordinateWithKill(ctx, &coord, timeout); // kill + timeout
```
Both have `(Args...)` convenience overloads that use `Self()` as the context.

See `coop/CLAUDE.md` for fast path details (single-arg, two-pass TryAcquire, CoordinateWithKill
specialization).

### CoordinationResult (`coop/coordination_result.h`)
Return type of `CoordinateWith` / `CoordinateWithKill`. Wraps the acquired `Coordinator*` with
sentinel detection:
- `Killed()` — only possible from `CoordinateWithKill`
- `TimedOut()` / `Error()` — check sentinel conditions
- `operator Coordinator*()` / `operator->()` — access the acquired coordinator
- `operator==(Coordinator*)` / `operator==(const Coordinator&)` — pointer comparison

No `operator size_t()`. The `index` field is internal to `MultiCoordinator` / `CoordinateWith`.

### Scheduler Internals (`coop/cooperator.cpp`)
Contexts have three states: `YIELDED` (runnable), `RUNNING` (active), `BLOCKED` (waiting on a
coordinator). The cooperator loop pops yielded contexts, resumes them, and polls io_uring after
each resume. Shutdown fires all application kill signals on the owner thread. Handlers must check
`IsKilled()` or use `CoordinateWithKill` explicitly for kill-aware IO. Ordinary waits keep their
completion conditions: shutdown retains every context through cleanup and retirement. After every
completion source drains, blocked contexts invoke the cooperator's shutdown-invariant handler
(default: bounded best-effort diagnostic and abort), rather than escaping the owner or waiting
indefinitely. See `coop/CLAUDE.md` for the full loop and shutdown sequence.

### Context Lifecycle (`coop/context.cpp`)
Contexts form a parent-child tree. Construction registers in parent's `m_children` list.
Kill propagation uses iterative post-order traversal. Destruction kills children, waits for
attached child subtrees via `m_lastChild`, then detaches and retires before
`ContextSwitch(EXITED)` back to the cooperator. A parent's child join therefore covers attached
descendants, including cleanup that ignores kill. Explicit `Detach()` excludes its subtree.
Task locals, callable/Launchable cleanup, and ContextVars have earlier lifetimes; drain children
explicitly before destroying state they borrow. See `coop/CLAUDE.md` for the full lifecycle.

### IO (`coop/io/`)
All IO goes through io_uring. Each operation has 4 variants:
1. `bool Op(Handle&, ...)` — async
2. `bool Op(Handle&, ..., time::Interval)` — async + timeout
3. `int Op(Descriptor&, ...)` — blocking (creates Coordinator internally)
4. `int Op(Descriptor&, ..., time::Interval)` — blocking + timeout

Key operations: `Accept`, `Recv`, `Send`, `Read`, `Write`, `ReadFile`, `Open`, `Close`,
`Shutdown`, `Connect`, `Sendfile`, `Splice`, `SpliceToFile`, `Statx`/`StatxFd`, `Fsync`

`SpliceToFile` moves socket bytes into a file via a kernel pipe (zero userspace copies) using
per-uring pooled pipes (`PipePool`/`PipeLease`). `Statx` is the through-the-ring stat for
open->stat->sendfile chains.

Blocking variants use `COOP_IO_IMPLEMENTATIONS` macros or `COOP_IO_IMPLEMENTATIONS_FASTPATH`
(tries a nonblocking direct syscall before io_uring — used by Recv and Send). See
`coop/io/CLAUDE.md` for Handle lifecycle, uring configuration (COOP_TASKRUN, SQPOLL),
fast-path details, and zero-copy operation internals.

**Connect** accepts either a dotted-quad IP or a hostname. Hostnames are resolved cooperatively
via `Resolve4` (DNS over UDP through io_uring). `PlaintextStream` wraps a `Descriptor` for
socket IO (`Recv`, `Send`, `SendAll`). `ReadFile(path, buf, bufSize)` reads an entire file.

**Reactor** (`coop/io/reactor.h`) is a readiness/timer event-loop surface backed by io_uring, for
bridging foreign libraries that expect an epoll-style reactor (libcurl multi, c-ares, libpq async).
`Watch(fd, mask)`/`Unwatch(fd)`/`SetTimeout(ms)` with fn-ptr callbacks; it owns one POLL_ADD watcher
context per fd (transient, self-retiring) and the yield-off-stack deferral that keeps a callback from
re-entering a non-reentrant foreign API. Opt-in, zero-cost when unused. Consumers drive readiness
edge-triggered — a callback must drain its fd or it re-fires. See `examples/curl_coop.h` for a
complete libcurl driver on top of it, and its header for the curl-vs-native benchmark context.

### SSL/TLS (`coop/io/ssl/`)
Two BIO modes: **Memory BIO** (default, staging buffer) and **Socket BIO** (real fd, enables
kTLS). See `coop/io/ssl/CLAUDE.md` for BIO modes, kTLS activation, TCP_NODELAY rationale, and
data path dispatch.

### Performance Counters (`coop/perf/`)
Three compile-time modes via `COOP_PERF_MODE`: 0=disabled (default, zero overhead), 1=always-on
(direct increment, ~1ns), 2=dynamic (`asm goto` NOP/JMP binary patching, toggled at runtime).
Per-cooperator counters (no atomics — single-threaded). Probes in scheduler, io_uring, and
context lifecycle. Extensible by consumers via X-macro `.def` files. See `coop/perf/CLAUDE.md`
for the counter table, patching engine internals, extension mechanism, and instructions for
adding new probes.

**Multi-cooperator observability**: Cooperators can be named via `CooperatorConfiguration::name`.
A global registry (`Cooperator::VisitRegistry`) enumerates all live cooperators. The status
server exposes `/api/cooperators` (all cooperators' summary + context trees for the local one,
summary-only for remote ones) and `/api/cooperators/perf` (per-cooperator counter breakdown).
Counter reads are tear-free on x86-64 and safe to read cross-thread for observability.
CPU sampler samples include the `Cooperator*` that was active at sample time.

### Bump Allocator (`coop/alloc.h`)
Contexts have a bump heap that grows upward from just past the Launchable/lambda at the
segment's bottom. `ctx->Allocate<T>(extra, args...)` bump-allocates `sizeof(T) + extra` bytes,
placement-new constructs T, and returns an `Alloc<T>` RAII wrapper that destructs + de-bumps
on scope exit. Free function `coop::Allocate<T>(extra, args...)` uses `Self()`.

The bump heap enables contiguous allocations with trailing flexible arrays — the object and its
buffer are one allocation with zero pointer indirection. Allocations are strictly LIFO.

### Continuations & Work-Sharing (`coop/continuation.h`, `coop/work/`)

Two stackless, run-to-completion units, both `coop::Thunk` (`virtual void Run()`):

- **Continuation** (`coordinator.h` / `continuation.h`) — the in-cooperator species. Registered on a
  Coordinator in place of a blocked Context; fires as a function call (no context switch) from the
  loop's drain when the coordinator is Released. Single-cooperator: never migrates, atomic-free.
  Structured (`coord.Continue(fn)` → frame-hosted, `Await()` a result) or detached
  (`coord.ContinueDetached(fn)` → pooled, self-freeing, no awaiter). ~8ns dispatch; fires from real
  io_uring CQEs.
- **Erg** (`coop/work/erg.h`) — the cross-core species: shed into a `work::Grid`, run by a stealer
  on whatever cooperator pulls it.

`Continuation::Run` is `noexcept`; custom overrides and the frame/detached helpers must not throw.
The scheduler does not recover a continuation contract violation. A subscription message-handler exception
diagnoses the failure and retires every subscription arm, including during initial buffered
delivery. Grid stealers diagnose a throwing Erg, free stealer-owned storage and continue with later
work. `RunErg` called directly or by an inline overflow path frees owned storage and rethrows to its
caller. These boundaries do not add allocation to successful work.

`work::Grid` is the **opt-in** work-sharing domain. Cooperators `Join` it, each getting a shard (a
bounded Chase-Lev `work::detail::Deque`) and a daemon stealer that pulls local / steals from peers /
runs Ergs to completion and parks on a short io_uring timer when idle. `Shed(fn)` is the verb —
sibling to `Spawn`: with a Grid it sheds a balanced Erg any participant may steal; without one it
falls back to `Spawn` ("shed = spawn"). Opt-in is free: a non-participant has a null participation
field and a byte-for-byte unchanged scheduler loop.

Debug-only guard: suspending (Yield/Block) inside a Thunk asserts (`detail::ThunkScope` /
`AssertNotInThunk`) — run-to-completion units must not stall their host context. Compiled out in
release. See `docs/cross_thread_substrate_01.md` for the design, covenants, and the performance comparison.

### HTTP Server (`coop/http/`)
coop does no routing. The server parses each request and calls one handler that owns dispatch:
```cpp
using RequestHandler = void (*)(ConnectionBase& conn, void* userData);
```
The handler inspects `conn.GetRequestLine()->path` and does its own matching, static serving (via
the `ServeFile(conn, path, searchPaths)` helper), and 404s. There is no `Route` table in coop:
consumers (including the built-in status dashboard's `StatusDispatch`) carry their own.

**Connection architecture** (`coop/http/connection.h`): Three-level CRTP hierarchy following
the Interface → CRTP → Final pattern (see `DESIGN_IDIOMS.md`):
- `ConnectionBase` — pure-virtual interface. Handlers take `ConnectionBase&`. Virtual dispatch
  happens once per handler call.
- `ConnectionImpl<Derived>` — CRTP template with all parser state and methods. Accesses the
  recv buffer via `RecvBuf()` and send buffer via `SendBuf()` — compile-time offset, zero
  indirection. Accesses transport via CRTP dispatch (fully inlined). Explicit template
  instantiation in `connection.cpp` for `PlaintextTransport` and `TlsTransport`.
- `Connection<Transport>` — final concrete type. Owns the transport, dual buffer sizes, and
  trailing `char m_buf[0]` (layout: `[recv ... recvBufSize] [send ... sendBufSize]`).
  Allocated via `ctx->Allocate<Connection<T>>(recvBufSize + sendBufSize, ...)` from the bump
  heap — one contiguous allocation for the object + both buffers.

Parsing is strictly sequential (request line -> args -> headers -> body), lazy, and memoized.
Each phase implicitly skips the previous phase if not consumed. All string_views and data
pointers are zero-copy into the recv buffer.

**Bounded vs unbounded**: HTTP elements split into bounded (method, path, arg names, header
names — safe to access directly via string_view/const char*) and unbounded (arg values, header
values, body — delivered via `Chunk*` with zero-copy and completion flag).

**Flyweight pattern**: `GetRequestLine()` returns `RequestLine*` (null = failure).
`ReadArgValue()`, `ReadHeaderValue()`, `ReadBody()` return `Chunk*` (null = end/error).
Flyweight instances are Connection members, no heap allocation.

**Pull API**:
```cpp
PlaintextTransport transport(desc);
auto conn = ctx->Allocate<Connection<PlaintextTransport>>(bufSize + sendBufSize,
    transport, ctx, co, bufSize, sendBufSize);
auto* req = conn->GetRequestLine();      // RequestLine* (method, path)
while (auto* name = conn->NextArgName()) // query string args
    auto* val = conn->ReadArgValue();    // Chunk* (zero-copy)
while (auto* name = conn->NextHeaderName())
    auto* val = conn->ReadHeaderValue();
while (auto* chunk = conn->ReadBody())   // handles chunked TE internally
    process(chunk->data, chunk->size);
conn->Send(200, "text/plain", body);
```

**Response methods**: `Send` (status + body), `SendHeaders` (headers only), `BeginChunked` /
`SendChunk` / `EndChunked` (chunked response), `Sendfile` (zero-copy file serving).

**Component response API** (proxying): `BeginResponse(status, reason)` / `AppendHeader(name,
value)` / `EndHeaders()` emit status line, arbitrary headers, and the Connection trailer as
separate steps; body bytes then flow via `SendRawBytes` (Content-Length framing) or
`SendChunk`/`EndChunked` (chunked). Any 3-digit status code works — codes outside the
pre-compiled table are formatted at runtime with the given reason (e.g. an upstream's
phrase) or a status-class default. `ForceClose()` makes the response close-framed and exits
the keep-alive loop. `RequestLine` exposes `target`/`query` (raw request-target, verbatim)
for upstream forwarding alongside the parsed `path`.

**Disk data paths**: `ReadBodyToFile(fd, offset)` on both server connection and client
receives a body straight to a file — buffered bytes first, then splice (plaintext) or a
parser-buffer bounce (TLS/chunked); keep-alive framing is preserved. `Sendfile` (server) and
`SendBodyFromFile` (client) serve/upload straight from a file. See `coop/http/CLAUDE.md`.

`RunServer(ctx, config)` accepts connections in a loop, launches an `HttpConnection` (Launchable,
32KB stack) per client, and calls `config.handler` (non-null required, else it logs and returns
false). No method filtering, no path matching — handlers decide. `ServerConfiguration`
declares the topology: `bindAddress` (borrowed numeric IPv4 address, default `0.0.0.0`
for every interface; invalid input refuses startup), `reusePort` (one-listener-per-cooperator
sharding), `backlog`,
`multishotAccept` (ArmedAccept path with bounded pending queue), `maxPendingAccepts`,
and `pbufRecv` (parse from provided-buffer-ring chunks via one armed multishot recv per
connection — zero-copy heads, classic recv otherwise; see coop/http/CLAUDE.md).
Both Run*Server variants return bool — bind/listen failures are checked and logged, never
asserted away.

**Keep-alive**: HTTP/1.1 keep-alive is enabled by default. `HttpConnection::Launch` loops over
requests on the same connection. `Connection::Reset()` reinitializes parser state between
requests, preserving leftover buffer data for pipelining. The loop exits on send error, kill,
or when the client sends `Connection: close`. The `Connection` header detection piggybacks on
the existing special-header mechanism (alongside Content-Length / Transfer-Encoding).
`KeepAlive()` returns the current keep-alive state. `SkipBody()` drains unconsumed body bytes
before `Reset()` to keep the parser positioned correctly. Optional `timeout` (default 30s).

**Graceful drain** (`coop/http/server_handle.h`): pass a `ServerHandle*` as
`ServerConfiguration::control` (nullptr = no drain machinery, identical behavior). In drain
mode connections detach from the acceptor and register with the handle. `Drain(ctx,
timeout)` is two-phase: soft — stop accepting (shut the listen socket) and wake idle
keep-alive connections (SHUT_RD → clean EOF), in-flight responses get `Connection: close`;
hard — at the deadline, SHUT_RDWR the stragglers so their blocked IO unwinds. Daemon
contexts (`SpawnConfiguration::daemon`, e.g. Grid stealers) are excluded from
`Cooperator::NonDaemonContexts()` so a drain-until-idle is not held open by background
helpers.

`SpawnStatusServer(co, port, staticPath)` provides a JSON API at `/api/status` and serves the
dashboard from static files. Multi-cooperator endpoints: `/api/cooperators` (all cooperators),
`/api/cooperators/perf` (per-cooperator counters).

## Design Review

These are red flags that should trigger pushback **before implementation**, even when the proposal
is well-reasoned and the plan is detailed. A good idea with the wrong orientation is worse than no
change — the cost of implementing and reverting far exceeds the cost of a harder conversation
upfront.

### Cleanup paths are sacred
Destructor and RAII teardown paths must work unconditionally — including on killed contexts. Any
change that requires an escape hatch (e.g. `AcquireAlways`) for cleanup to function is a design
smell. If a proposed change breaks cleanup, the change is wrong, not the cleanup.

### Opt-in vs opt-out orientation
When a change inverts an opt-in pattern to opt-out (or vice versa), enumerate both sides before
implementing: how many call sites benefit from the new default vs. how many need the escape hatch?
If the escape hatch cases are harder to get right (destructors, error paths, less-tested code),
the original orientation is probably correct. A small number of well-placed opt-in call sites is
better than pervasive opt-out burden.

### Escape hatches signal wrong direction
If a "simplification" requires a new back-door API to preserve existing behavior for certain
callers, that's strong evidence the simplification is pointed the wrong way. The need for an
escape hatch means the change is adding complexity, not removing it — it's just moving the
complexity to harder-to-audit places.

### Complexity budget
If a change touches more than ~5 files, introduces new friend declarations or extension classes,
or discovers multiple crash bugs during implementation, stop and re-evaluate the premise. The
implementation difficulty is signal about the design, not just about the implementation.

### ABC inheritance on data-owning objects
If a proposed design puts an abstract base class on an object that owns variable-size data or is
accessed per-element on the hot path, push back. ABC forces pointer indirection or virtual
dispatch for the base to reach derived-class data — exactly the wrong trade for objects where
memory layout matters. Prefer CRTP for implementation polymorphism and pure-virtual interfaces
only at API boundaries. See `DESIGN_IDIOMS.md`.

See `DESIGN_IDIOMS.md` for patterns and idioms that should guide new API design.

## Building

The project requires liburing >= 2.3 (Ubuntu 24.04+). A Docker-based build environment is
provided for hosts with older liburing:

- `./docker-build.sh` — debug build (or `./docker-build.sh release`)
- `./docker-test.sh` — run tests (or `./docker-test.sh debug --gtest_filter=IO.*`)

The host kernel's io_uring feature level doesn't matter for compilation — `uring.cpp` has compat
defines. Runtime fallbacks in `Uring::Init()` handle missing kernel features gracefully.

# Debugging guidelines

- Tests should be run in debug mode; release tests are not unimportant but should never be run
  before debug tests pass.
- Targetted usage of the gtest filter for changes is encouraged to save time, but run all tests
  when called for - making foundational changes

## Debugging Strategy

- Running tests with GDB attached can save time, both for diagnosing potentially hanging tests
  and investigating crashes that would be lost/harder to investigate after the process is dead
