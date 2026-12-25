# coop/io/ — IO Internals

Deep implementation details for io_uring Handle lifecycle, uring configuration, and zero-copy
operations. For the IO operation API surface and variant table, see the top-level `CLAUDE.md`.

## IO Handle Lifecycle (`handle.cpp`)

An `io::Handle` ties an io_uring SQE to a `Coordinator` for synchronization.

**Submission**: `Submit(sqe)` calls `m_coord->TryAcquire(m_context)` (holds the coordinator),
sets `m_pendingCqes = 1`, and pushes onto descriptor's handle list. The SQE is **not** submitted
to the kernel immediately — it remains in the SQ ring until `Uring::Poll()` calls
`io_uring_submit()` (deferred submission). `SubmitLinked` (for timeouts) sets `m_pendingCqes = 2`
and links a timeout SQE. All SQE acquisition goes through `Uring::GetSqe()` which self-corrects
on SQ ring exhaustion by flushing pending SQEs.

**Completion**: io_uring CQE arrives -> `Callback` dispatches via tagged pointer (bit 0 of
userdata): untagged -> `Complete()`, tagged -> `OnSecondaryComplete()`. Both call `Finalize()`
which decrements `m_pendingCqes`; when it hits 0, pops from descriptor list and calls
`m_coord->Release(ctx, false)` (unblocks whoever is waiting on the coordinator). Neither
completion handler advances the CQ head — they only read `cqe->res`. The kernel-visible head is
advanced once per drain by `Uring::Poll` (see "CQ reaping" below), not once per CQE.

**Blocking pattern** (`Wait()` / `WaitKill()`): `Wait()` calls `CoordinateWith(ctx, m_coord)`
which blocks until the Handle's coordinator is released (IO completes). It is intentionally not
kill-aware, allowing post-kill cleanup IO. `WaitKill()` uses `CoordinateWithKill` instead.
Kill or deadline requests cancellation and then drains every original and secondary CQE before
returning the kernel result. A completion that wins the race preserves its accepted descriptor or
transferred byte count; `-ECANCELED` means the operation itself was cancelled. Already completed
IO keeps its result while still observing the context's kill/deadline diagnosis.
The operation macros generate both plain blocking wrappers
(`Recv`, `Accept`, ...) and kill-aware blocking wrappers (`RecvKill`, `AcceptKill`, ...).
`Result()` provides non-blocking access to the cached result (asserts all CQEs are drained).

**Non-yielding completion** (`WaitWithoutYield()`): CONTRACT(non-yielding-completion) for a
resource boundary that cannot yield. A running application context on the issuer's cooperator,
whether the issuer itself or a sibling, repeatedly calls the same native ring's `WaitAndPoll()`
until this Handle's pending CQEs reach zero, then returns the ordinary cached result (including
negative results). It does not acquire/release the coordinator, cancel/retry the operation, or
schedule application work. The Handle must already have been submitted; the Handle, issuer,
coordinator, descriptor, buffers and ring must live at stable addresses through completion.
Progress must not require another local context or continuation to run. Return can leave contexts
and continuations queued, so their captured objects must remain alive until those users retire.
Other ring CQEs can be dispatched and have their ordinary side effects during the drive; this is
not a no-side-effect or scheduler-quiescence guarantee. Cross-thread, non-native-ring,
scheduler-thunk and recursive CQE-dispatch calls are outside its contract.

**Encapsulation**: Handle fields are private. Internal access from IO operation macros and
implementation files goes through `detail::HandleExtension` (friend struct), which exposes
`GetSqe`, `Fd`, and `Timeout` static methods.

**PendingOps tracking**: `Submit`/`SubmitLinked` increment `m_ring->m_pendingOps`; `Finalize`
decrements it when `m_pendingCqes` reaches 0. The cooperator loop uses this counter to keep
polling io_uring during shutdown while cancel CQEs are still in flight.

**Destruction**: if `m_pendingCqes > 0`, submits `IORING_OP_ASYNC_CANCEL` (increments
`m_pendingCqes` for the cancel CQE), then `m_coord->Flash(ctx)` to block until all CQEs drain.
This means Handle destructors **cooperatively block** — the scheduler runs other contexts and
polls io_uring during the Flash, which is how the cancel CQEs get processed.

**Reuse after CoordinateWith(Kill)**: when `CoordinateWith` or `CoordinateWithKill` returns,
the winning coordinator was acquired by `MultiCoordinator`. Release it explicitly, then resubmit
the async op (which calls `Submit` -> `TryAcquire` again). The losing coordinator was never
acquired (its ordinal was removed from the wait list), and the Handle's pending CQE will
eventually fire and release it via `Finalize`.

## Uring Configuration (`uring_configuration.h`, `uring.cpp`)

`UringConfiguration` controls io_uring setup flags. Key fields:
- `coopTaskrun` (default **true**): `IORING_SETUP_COOP_TASKRUN` — defers kernel task_work to
  the next `io_uring_enter()`. Natural fit: task_work runs during submission, so completions
  are in the CQ by the time we peek. ~5% faster than bare at scale, lower variance.
- `deferTaskrun`: `IORING_SETUP_DEFER_TASKRUN` — stronger variant, completions only appear
  after explicit `io_uring_get_events()`. Gives full control but **adds ~20-30% overhead** in
  coop's submit-then-wait pattern (extra kernel transition per Poll). Lower latency variance.
  Use only when predictable completion timing matters more than throughput.
- `SINGLE_ISSUER` is always forced (not configurable).

**Benchmark finding**: `DEFER_TASKRUN` is consistently slower because coop's hot path is
submit -> block -> wake-on-completion. With `COOP_TASKRUN`, task_work piggybacks on the submit
`io_uring_enter()` for free. With `DEFER_TASKRUN`, `Poll()` must make a separate
`io_uring_get_events()` syscall. See `bench_uring_config.cpp` for numbers.

**Deferred submission**: SQEs are not submitted to the kernel at `Handle::Submit()` time.
Instead, `Uring::Poll()` calls `io_uring_submit()` unconditionally before processing CQEs.
This batches multiple SQEs from a single context resume (or across resumes if poll frequency
is reduced) into one `io_uring_enter()` syscall. For `COOP_TASKRUN`, this also flushes pending
task_work. For `DEFER_TASKRUN`, `io_uring_get_events()` is additionally called since
`io_uring_submit()` alone cannot flush deferred completions. `Uring::GetSqe()` provides
self-correcting SQE acquisition: if the SQ ring is full, it flushes pending SQEs and retries.

`Poll()` checks pending SQEs and `IORING_SQ_TASKRUN | IORING_SQ_CQ_OVERFLOW` before calling
`io_uring_submit()`. TASKRUN signals pending kernel task_work; CQ_OVERFLOW signals completed
operations parked outside the mapped CQ. liburing enters with GETEVENTS for either flag,
even with no SQEs and with SQPOLL. Both bits share one volatile read and one mask test;
when neither flag nor SQEs are present, no submit or additional syscall is requested.
DEFER_TASKRUN retains its separate get_events call. `HasPendingCompletions()` recognizes
the same flags, so the direct-yield IO governor and continuation pacing see overflow too.

**CQ reaping**: after submitting, `Poll()` reaps the whole ready batch with `io_uring_for_each_cqe`
and then advances the kernel-visible CQ head exactly once via `io_uring_cq_advance(n)`. The
alternative — `io_uring_cqe_seen` inside each completion handler — issues a release store to the CQ
head per CQE plus pays the terminating empty-queue probe of `io_uring_peek_cqe` on every Poll. The
batched form is safe because each callback only reads `cqe->res` and never depends on the kernel
reclaiming a slot mid-drain. The win scales with how many completions land in one window: a Poll
that reaps a single CQE is one head store either way (and still drops the peek probe), while a
fan-out burst that reaps a large batch collapses N head stores into one. Completions that overflow
the ring stay on the kernel overflow list. `ReapOnly()` deliberately performs no kernel entry;
its callers reach `Poll()` at each finite scheduler batch boundary. Direct yields also have
a finite switch budget, including when their IO governor is disabled. Thus a continuously
runnable context cannot indefinitely defer the enter needed to harvest overflow.

**Non-native urings** (running as dedicated contexts via `Uring::Run()`) use the same deferred
model — their `Poll()` submits + processes CQEs on each scheduling round. IO latency is bounded
by the round-robin cycle time.

`Init()` uses a progressive fallback chain: `DEFER_TASKRUN` -> `COOP_TASKRUN` -> `SINGLE_ISSUER`
only -> bare init. Each step logs a warning.

**Registered ring fd**: after a successful init, `Init()` calls `io_uring_register_ring_fd()`.
`io_uring_enter()` is the hottest syscall coop makes, and coop runs many cooperators in one
process with one ring per thread — so the process file table is shared (CLONE_FILES) and the
kernel makes every enter pay an atomic fd refcount grab/put plus an fd->file lookup on the ring
fd. Registering the ring resolves the file once and lets each enter reference it by a small index
(`IORING_ENTER_REGISTERED_RING`), skipping that per-enter tax. liburing flips the ring into
registered-fd mode on success and ORs the flag into every later enter, so Submit/Poll/WaitAndPoll
need no change. Safe because `SINGLE_ISSUER` already guarantees only the registering (owning)
thread ever enters the ring — the one documented caveat (register on one thread, enter on
another) cannot arise. Needs kernel 5.18+; on older kernels the register call fails, the ring
keeps its plain fd, and `Init()` warns and continues. Measured saving: ~15ns per enter in an
isolated multi-thread microbench (~12-15%), ~8-20ns per blocking `io::Read` round trip end to end
in coop (the enter is one part of a ~280ns scheduler round trip, so a smaller fraction there).

**Ring teardown and thread affinity**: Registered ring file descriptors are entries in the kernel
table of the task (thread) that initialized them. `io_uring_queue_exit()` implicitly issues a
task-scoped unregister request (`IORING_UNREGISTER_RING_FDS`) against the calling thread's
table. Destroying a registered `Uring` from a thread other than its owner mutates the destroying
thread's registration table. Because each task has its own registration table and each table's
first entry is index 0, rings registered by different threads routinely hold the same index — so
cross-thread teardown clears the calling thread's matching slot. On kernels that apply this
request to the calling thread's table rather than rejecting it, this silently invalidates an
unrelated live ring's registered index on the destroying thread. Observed applied on Linux 6.18.36
and rejected with `EEXIST` on 6.1.161; the version at which the behaviour changes has not been
determined, so treat kernels between those as untested rather than safe. The failure does not
crash at the point of misuse; it surfaces later as `EBADF` or index cross-contamination when the
destroying thread enters its own ring. Therefore, ring construction, submission, and teardown
must be strictly thread-affine. `Uring::Teardown()` runs on the owning thread via a scope guard
during `Cooperator::Launch()` unwind, while `~Uring()` acts only as a backstop for unlaunched
rings. If foreign-thread teardown occurs at runtime, coop abandons the release to prevent
corrupting live registrations on the calling thread.

**SQPOLL** (`sqpoll`): `IORING_SETUP_SQPOLL` — a kernel thread polls the SQ ring for new
entries, eliminating `io_uring_enter()` syscalls for submission. Incompatible with
`coopTaskrun`/`deferTaskrun` — disable those when enabling SQPOLL. Requires `CAP_SYS_ADMIN`
(or cgroup permissions) and a larger ring (1024+ entries) to avoid SQ overflow under
concurrent load. `sqpollIdleMs` controls how long the kernel thread busy-polls before going
idle (0 = kernel default ~1000ms). Under sustained load the idle timeout is irrelevant; tune
for bursty workloads.

**Benchmark finding**: SQPOLL yields 44-70% throughput improvement under concurrent load
(345K req/s vs 203K baseline at 256 connections). The win scales with concurrency because the
kernel thread amortizes submission cost across more in-flight operations. At low concurrency
(10 connections) the improvement is ~32%. The default `COOP_TASKRUN` mode is flat at ~200K
regardless of concurrency. See `bench_server.cpp --sqpoll` for testing.

## IO Operation Macros (`detail/op_macros.h`)

Two macro sets for generating the 4 standard operation variants:

- `COOP_IO_IMPLEMENTATIONS(name, prep_fn, ARGS)` — standard path, blocking variants go
  through io_uring unconditionally.
- `COOP_IO_IMPLEMENTATIONS_FASTPATH(name, prep_fn, try_fn, ARGS)` — blocking variants try
  a nonblocking direct syscall before constructing Handle/Coordinator/SQE machinery. On
  success or hard error, returns immediately. On EAGAIN/EWOULDBLOCK, falls through to io_uring.

**Fast path trade-off**: saves ~500ns per operation when data is immediately available (skips
Handle construction, Coordinator TryAcquire, SQE allocation, Poll, Finalize). Costs a wasted
EAGAIN syscall when data is not available. It helps when data is usually ready (keep-alive HTTP
with pipelined requests, pre-staged/buffered sends) and hurts a strict request/response with
negligible turnaround — a trivial-process ping-pong EAGAINs ~85% of recvs, a pure penalty.

**The fast path is opt-in.** Plain `Recv`/`Send`/`SendAll` submit straight to io_uring; the
speculative variants are `RecvFastpath` / `SendFastpath` / `SendAllFastpath`, so a call site reads
honestly (no hidden nonblocking syscall behind a plain `Recv`). The HTTP transport
(`http/transport.h`) opts in explicitly — keep-alive is exactly where it pays off, and it doubles
as the demo. The earlier default-on orientation penalized the ping-pong case silently; the flip is
behavior-neutral for the HTTP server (still on the fastpath) and ~6% faster for the echo facsimile
(which only ever paid the wasted EAGAINs).

**Adding fast path to new operations**: write a static inline `Try*` wrapper that calls the
direct syscall with appropriate nonblocking flags (e.g. `MSG_DONTWAIT` for socket ops), then
use `COOP_IO_IMPLEMENTATIONS_FASTPATH`. The Try function signature must match
`int try_fn(int fd, ...args...)` using standard syscall return conventions.

Both macro families now also generate a kill-aware blocking family named `*Kill` (`RecvKill`,
`PollKill`, `AcceptKill`, etc.). These wrappers preserve the default blocking API while making
kill sensitivity explicit and uniform across the operation surface.

## Socket Shutdown Guard (`shutdown_on_kill.h`)

`ShutdownOnKillGuard` is the amortized alternative for tight socket loops that do not want to
plumb `*Kill` through every call. It spawns one detached watcher per guarded descriptor; the
watcher waits on the owning context's kill signal and then issues `Shutdown(desc, SHUT_RDWR)` to
wake plain blocking socket IO. This is intentionally a socket-level wake strategy, not a generic
replacement for per-call kill-aware IO.

## Sendfile (`sendfile.h`)

Sends file data directly to a socket via the `sendfile()` syscall — zero userspace copies. Uses
`io::Poll` fallback on EAGAIN (socket must be non-blocking). `SendfileKill` /
`SendfileAllKill` are the explicit kill-aware siblings for loops that want prompt cancellation
without a socket-level shutdown guard.
```cpp
int Sendfile(Descriptor& desc, int in_fd, off_t offset, size_t count);
int SendfileAll(Descriptor& desc, int in_fd, off_t offset, size_t count);
int SendfileKill(Descriptor& desc, int in_fd, off_t offset, size_t count);
int SendfileAllKill(Descriptor& desc, int in_fd, off_t offset, size_t count);
int SendfileKill(Descriptor& desc, int in_fd, off_t offset, size_t count,
                 time::Interval timeout);
```
The SSL layer provides `ssl::Sendfile` / `ssl::SendfileAll` which dispatch to `io::Sendfile` for
kTLS connections (kernel encrypts file data in-flight, zero copies) and fall back to pread+Send for
non-kTLS connections. Both layers expose explicit `*Kill` variants. The timed
`SendfileKill(..., time::Interval)` overload uses forced-async io_uring file-to-pipe
splice and nonblocking pipe-to-socket splice, including kTLS. Source page faults run on an
io_uring worker, preserving zero-copy without blocking the scheduler. Non-kTLS TLS uses
16 KiB cooperative `ReadKill` staging. Untimed overloads retain their zero-copy behavior.

HTTP server and WebSocket sends use timed partial-progress operations and observe kill and
context deadlines in every wait. Positive socket progress refreshes inactivity timeouts;
a persistent byte budget yields even when repeated writes remain immediately writable.
The connection shutdown guard remains available for receive-side and other socket cleanup.

## Splice (`splice.h`)

Moves data between two sockets via a kernel pipe — zero userspace copies. Uses `io::Poll` for
cooperative waiting on both sides. `SpliceKill` is the explicit kill-aware sibling for loops that
want per-call cancellation rather than a socket-level shutdown guard. The caller manages the pipe
(`pipe2(pipefd, O_NONBLOCK)`, reuse across calls). Both sockets must be non-blocking.
```cpp
int pipefd[2];
pipe2(pipefd, O_NONBLOCK);
int n = io::Splice(in, out, pipefd, 65536);  // up to 65KB per call
int k = io::SpliceKill(in, out, pipefd, 65536);
```
The TCP proxy uses this for bidirectional relay — data moves between client and upstream sockets
entirely in-kernel without entering userspace. The example now pairs plain `Splice` with
`ShutdownOnKillGuard` to keep the hot relay loop on the cheap blocking path while still waking
promptly on kill.

The file-leg sibling `SpliceToFile(in, fileFd, offset, pipefd, len)` moves socket bytes into a
regular file at an offset (socket -> pipe -> page cache, zero userspace copies). The socket leg
waits cooperatively; the file leg completes synchronously against the page cache (the same
dirty-throttling trade a buffered write makes). On any negative return the pipe may hold
undrained bytes — `PipeLease::MarkDirty()` it.

## Pipe pool (`pipe_pool.h`)

Splice hops need a pipe, and `pipe2()` per transfer is two fds and a syscall on the hot path.
Each `Uring` owns a `PipePool` (`GetUring()->GetPipePool()`) caching up to 8 pipe pairs per
thread, filled lazily, closed with the uring. `PipeLease` is the RAII lease: clean release
returns the pipe to the cache; `MarkDirty()` (after an abort between a splice's fill and drain
phases) closes it instead — a pipe with residual bytes would corrupt its next user.

## Statx (`statx.h`)

File metadata through the ring (IORING_OP_STATX) — the cooperative replacement for blocking
`fstat`/`stat` in open->stat->sendfile chains. `Statx(path, flags, mask, &stx)` by path,
`StatxFd(fd, mask, &stx)` by descriptor (AT_EMPTY_PATH). Metadata is usually dentry-cache hot;
the point is that a cold inode only blocks the calling context, not the cooperator.

## Armed lifecycle (`armed_handle.h`, `detail/armed_handle_impl.hpp`, `armed_accept.{h,cpp}`)

`ArmedHandleImpl<Derived, Entry>` is the multishot lifecycle core: coordinator held across
the CQE stream, bounded surfaced-slot queue, consumer park/wake, cancel, teardown drain.
Species supply SQE prep, CQE decode, disposal, and re-arm/backpressure policy; every
species destructor calls `TeardownDrain()` before the base dtor (the drain runs species
callbacks). Tagged userdata: bit 1 armed, bit 2 species, bit 0 cancel-ack. Species today:
`ArmedHandle` (multishot recv over a pbuf ring) and `ArmedAccept` (multishot accept,
SOCK_NONBLOCK fds, three-tier backpressure: pause at maxPending via cancel — the listen
backlog takes over — burst-absorb to max(2x, +16) for the Poll-batch race with the
deferred cancel, shed-with-reset past that, counted).

## Registration (`uring.cpp` Register/Unregister, `buffer_arena.h`, `fixed_buffer.h`)

The fixed-file table registers SPARSE at Init (RLIMIT_NOFILE pre-checked — liburing's
sparse helper silently setrlimits the process on -EMFILE, which a per-ring call must not);
slots attach via FILES_UPDATE from an O(1) free stack. First update failure latches the
feature off for the ring's lifetime; a failed unregister also quarantines its slot.
`BufferArena` (opt-in `registeredBufferBytes`) registers one anonymous slab as fixed
buffer 0 for the READ_FIXED/WRITE_FIXED disk legs and future SEND_ZC; `io::FixedBuffer`
overloads Read/Write under the same names. There is no registered-buffer recv in any
released kernel; the socket read path is pbuf rings or caller-owned buffers. Measured
(bench_disk_path): WRITE_FIXED beats the plain bounce 8-20% at 64K+, and splice beats
both ~2x — splice remains the ReadBodyToFile engine.

## Scatter I/O Batch (`batch.h`, `batch.cpp`)

Issuing $K$ independent positional reads or writes from one context via $K$ separate `io::Handle`
instances requires $K$ `Coordinator`s, $K$ intrusive `Descriptor::m_handles` splices, and $K$
`Wait()` calls. `io::Batch` (backed by caller storage) and `io::StaticBatch<MaxOps>` (owning
`MaxOps` inline 16-byte `BatchItem` slots on the stack) collapse all $K$ operations onto one
`Coordinator` and one `Uring::Poll()` submission:

- `AddRead`, `AddWrite`, `AddReadFixed`, `AddWriteFixed`, and `AddFsync` acquire SQEs directly
  from the ring, apply `IOSQE_FIXED_FILE` automatically for registered descriptors, and tag each
  SQE's userdata with `BatchItem* | 0x4` (bit 2 set, bit 1 clear; bit 0 distinguishes cancel
  acknowledgments, and `(data & ~0x7) != 0` separates `BatchItem*` from the small `kTimerTag` /
  `kTimerAckTag` integer cookies `0x4` / `0x5`).
- `Wait()` flushes all $K$ SQEs in a single `Uring::Poll()` (`io_uring_enter()`), returns with
  zero context switches when all $K$ complete inline, and otherwise parks once on the single
  `Coordinator` until `m_pendingCqes == 0`. Returns the count of negative CQE results (`0` when
  all slots succeeded); per-slot outcomes are inspected via `Result(i)`.
- `WaitKill()` and `~Batch()` uphold the sacred teardown drain: if cancelled or destroyed while
  CQEs remain in flight, `Cancel()` issues `IORING_OP_ASYNC_CANCEL` for every pending slot and
  `Flash()` drains all primary and cancel-ack CQEs unconditionally so kernel DMA never outlives
  the caller's buffers. `Reset()` prepares a drained batch for reuse across consecutive waves.

## `RWF_DONTCACHE` (`rw_flags.h`, `rw_flags.cpp`, `read.{h,cpp}`, `write.{h,cpp}`)

`io::kRwfDontCache` (`0x80`, Linux 6.14+ `RWF_DONTCACHE`) requests page-cache-coherent reads and
writes whose newly instantiated clean pages drop upon completion without evicting already-resident
hot pages. `io::DontCacheSupported()` probes kernel support once per process via a 1-byte EOF
`preadv2` on a disk-backed temporary file (zero heap allocation, cached in an atomic tri-state),
and `io::FilterSupportedRwFlags(desc, rwFlags)` additionally caches per-descriptor filesystem
capability in `Descriptor::m_dontCacheState` so pre-6.14 kernels and memory/virtual filesystems
without `FOP_DONTCACHE` (`tmpfs`, `ramfs`, `overlayfs`) strip the flag upfront without failing
with `-EOPNOTSUPP`. `Read`, `Write`, `Pread`, `Pwrite`, `ReadFlags`, `WriteFlags`, and `Batch`
all filter `rwFlags` automatically.

## Buffer ring + multishot recv (`buffer_ring.h`, `armed_handle.{h,cpp}`)

Opt-in. Classic recv is caller-owned: every recv pins a userspace buffer at submit time, so an armed
keep-alive connection holds a recv buffer for its whole life even while idle. A provided buffer ring
(`IORING_REGISTER_PBUF_RING`, 5.19+) inverts that — the kernel draws a buffer from a shared pool only
when bytes land, so resident recv memory tracks in-flight depth, not connection count.

- `BufferRing` registers/seeds a pbuf ring, decodes the kernel-selected buffer id from a recv CQE,
  and batches buffer recycle (`Return` + `Publish`).
- `ArmedHandle` is the multishot-aware sibling of `io::Handle` (a separate type because multishot
  breaks Handle's one-shot count-to-zero release invariant, which the sacred destructor drain
  depends on). It holds its coordinator across the whole CQE stream, surfaces one chunk per CQE to a
  blocking `Next()` consumer, recycles buffers, re-arms on benign `!F_MORE`, and surfaces `-ENOBUFS`.
  Its per-connection chunk queue is allocated lazily on the first delivered byte (idle connections
  cost O(1), not O(pool)).
- `Uring::Init` registers an optional default ring when `UringConfiguration::bufferRingEntries > 0`,
  reachable via `GetBufferRing()`; the registration is the runtime feature probe (absent support →
  warn + classic recv).

Armed CQE callbacks must NOT call `io_uring_cqe_seen` — `Uring::Poll` owns the single batched
`io_uring_cq_advance`. `Handle::Callback` routes armed-tagged userdata (bit 1) to
`ArmedHandle::Dispatch`. See `docs/buffer_ring_multishot_01.md` for the design, the measured
throughput/memory A/B (`benchmarks/bench_buffer_ring_throughput.cpp`), covenants, and the push/pull
impedance with coop's pull consumers.

## DNS resolver (`resolve.h`, `resolve.cpp`, `detail/dns.hpp`)

`ResolverConfig` is a borrowed immutable view of caller-provided nameservers and hosts text, with
explicit per-attempt timeout and attempt count. The explicit `Resolve4(config, ...)` path performs
no configuration I/O or allocations. `ParseResolverConfig` parses into caller-owned address storage;
hosts lookup scans text without building an owning map. Packet names are borrowed views with bounded
compression traversal; reply acceptance requires matching question and associated A/CNAME ownership.
Truncation surfaces as `-EMSGSIZE` rather than implicit TCP fallback or false no-data.

Legacy overloads use a one-pointer `CooperatorVar` slot, allocating default configuration only on
first hostname lookup. A coordinator serializes setup across cooperative file reads; only a complete
successful snapshot is published. No mutable process-global configuration, DNS answer cache, or new
thread-local exists. See `docs/dns_resolver.md` for lifetime, retry and error contracts.
`coop_dns_parser_tests` needs no io_uring; native first-use concurrency is `DnsRuntimeTest.*`.

Timed file sends preserve zero-copy for plaintext and kTLS while suppressing SIGPIPE
locally around the immediate nonblocking socket splice. The original thread signal mask
is restored before any cooperative wait, and an already pending SIGPIPE is preserved.
kTLS stages less than one full record, appends with SPLICE_F_MORE, and explicitly flushes
with MSG_NOSIGNAL so kernel retries during socket close retain safe signal behavior.
After a positive partial splice, the helper returns that actual count and discards unused
staged pages; a terminal result still requires the caller to end the stream.
