#pragma once

#include <cassert>
#include <cstdint>
#include <cstring>
#include <liburing.h>
#include <memory>
#include <sys/types.h>
#include <tuple>
#include <utility>
#include <vector>

#include "pipe_pool.h"
#include "uring_configuration.h"

#include "coop/coordinator.h"
#include "coop/detail/embedded_list.h"
#include "coop/perf/probe.h"

#ifndef IORING_SETUP_DEFER_TASKRUN
#define IORING_SETUP_DEFER_TASKRUN (1U << 13)
#endif
#ifndef IORING_SQ_TASKRUN
#define IORING_SQ_TASKRUN (1U << 2)
#endif
#ifndef IORING_SQ_CQ_OVERFLOW
#define IORING_SQ_CQ_OVERFLOW (1U << 1)
#endif

namespace coop
{

struct Context;

namespace io
{

struct BufferArena;
struct BufferRing;
struct Descriptor;

// the coop::io::Uring serves as a wrapper around io_uring, as wrapped by liburing. It is not
// expected that most developers will need to interact with the uring in any direct fashion:
// instead, the
//
struct Uring
{
    using DescriptorList = EmbeddedList<Descriptor>;

    // Constructor and destructor are both out-of-line so std::unique_ptr<BufferRing> can hold an
    // incomplete type in this header; their definitions in uring.cpp see the full BufferRing (the
    // constructor for exception-cleanup of the member, the destructor for its unregister-on-destroy).
    //
    Uring(UringConfiguration const& config = s_defaultUringConfiguration);
    ~Uring();

    int PendingOps() const { return m_pendingOps; }
    int RingFd() const { return m_ring.ring_fd; }
    bool IsInitialized() const noexcept { return m_initialized; }
    struct io_uring* Ring() { return &m_ring; }

    // The default provided buffer ring registered by Init when UringConfiguration::bufferRingEntries
    // is set and the kernel supports pbuf rings; nullptr otherwise (feature absent or not requested).
    //
    BufferRing* GetBufferRing() const { return m_bufferRing.get(); }

    // Per-thread pipes for splice data paths (fills lazily; closed with the uring).
    //
    PipePool& GetPipePool() { return m_pipePool; }

    // The optional registered buffer arena (UringConfiguration::registeredBufferBytes);
    // nullptr when not configured or registration failed (probe idiom).
    //
    BufferArena* GetBufferArena() const { return m_bufferArena.get(); }

    // True when io_uring has completions waiting to be harvested -- either CQEs already sitting in
    // the completion ring, on the kernel CQ overflow list, or, under COOP_TASKRUN, kernel
    // task_work that will materialize CQEs on the next io_uring_enter(). It is a pure userspace
    // read of kernel-mapped ring memory (the CQ head/tail and the SQ kflags word), no syscall. The
    // continuation drain uses it to yield back to the scheduler the instant real IO is ready,
    // rather than running a fixed thunk budget.
    //
    bool HasPendingCompletions() const
    {
        return io_uring_cq_ready(&m_ring) > 0 ||
               (IO_URING_READ_ONCE(*m_ring.sq.kflags) &
                (IORING_SQ_TASKRUN | IORING_SQ_CQ_OVERFLOW));
    }

    // True when SQEs have been queued (Handle::Submit et al.) but not yet flushed to the kernel with
    // io_uring_submit. Deferred submission batches these to the batch-boundary Poll for throughput,
    // but a fastpath that defers the loop indefinitely leaves them unsubmitted -- a timer never arms,
    // an async op never starts. The directYield governor reads this to bound submission staleness.
    //
    bool HasPendingSubmissions() const { return m_pendingSqes > 0; }

    // True when kernel task_work or CQ overflow requires an io_uring_enter(GETEVENTS) to
    // materialize completions into the mapped CQ ring (or when a fallback DEFER_TASKRUN ring
    // lacks IORING_SETUP_TASKRUN_FLAG while operations are in flight). Distinct from
    // io_uring_cq_ready(), which ReapIfReady() can drain in userspace without submitting SQEs.
    //
    bool NeedsKernelEnter() const
    {
        return (IO_URING_READ_ONCE(*m_ring.sq.kflags) &
                (IORING_SQ_TASKRUN | IORING_SQ_CQ_OVERFLOW)) != 0 ||
               ((m_ring.flags & (IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_TASKRUN_FLAG)) ==
                    IORING_SETUP_DEFER_TASKRUN &&
                m_pendingOps > 0);
    }

    // True when Poll() has work to do — deferred SQEs awaiting io_uring_submit, CQEs already
    // materialized in the completion ring, or kernel task_work / CQ overflow requiring an enter.
    // Pure userspace reads of ring state; zero syscalls when idle.
    //
    bool NeedsPoll() const
    {
        return m_pendingSqes > 0 ||
               io_uring_cq_ready(&m_ring) > 0 ||
               NeedsKernelEnter();
    }

    void Init();
    void Teardown();
    static void QueueExit(struct io_uring* ring);

    // Submit any pending SQEs to the kernel. Returns the number of SQEs submitted (from
    // io_uring_submit), or 0 if nothing was pending.
    //
    int Submit();

    // Process any available CQEs without blocking. Submits pending SQEs first (deferred
    // submission), then processes completions. Returns the number of CQEs dispatched.
    //
    int Poll();

    // Process already-materialized CQEs without entering the kernel — no io_uring_submit and
    // no get_events. The scheduler calls ReapIfReady between resumes within a batch so that SQEs
    // armed by successive resumes accumulate into a single submit at the batch boundary, rather
    // than one io_uring_enter per resume, while skipping the cross-TU call altogether when the CQ
    // ring is empty.
    //
    // Under COOP_TASKRUN completions only surface on an io_uring_enter, so mid-batch this only
    // dispatches what a prior submit already delivered; the batch-boundary Poll() is what flushes
    // the accumulated SQEs and harvests their task_work. Returns the number of CQEs dispatched.
    //
    int ReapOnly();

    int ReapIfReady(perf::Counters& perf)
    {
        assert(m_initialized && "ReapIfReady called on uninitialized or torn-down ring");
        COOP_PERF_INC(perf, perf::Counter::PollCycle);
        if (io_uring_cq_ready(&m_ring) == 0) [[likely]]
        {
            return 0;
        }
        return ReapReadySlow();
    }

    int ReapReadySlow();

    // Block until at least one CQE is available. Submits pending SQEs first. Used by the
    // cooperator when all contexts are blocked on IO, and by Handle::WaitWithoutYield from a
    // running application context on this native ring. It must not be called recursively from
    // CQE dispatch. It replaces a tight spin with an efficient kernel wait. Returns the number
    // of CQEs dispatched; callbacks may queue other application work without running it here.
    //
    int WaitAndPoll();

    // Get an SQE from the submission ring. If the ring is full, flushes pending SQEs to the
    // kernel and retries. Returns nullptr only if the ring is truly exhausted (shouldn't happen
    // in normal operation).
    //
    struct io_uring_sqe* GetSqe();

    // Get the first SQE of a linked pair (operation plus linked timeout), guaranteeing that the
    // follower's slot is also free so the pair is never split across a submit. Flushes pending
    // SQEs when fewer than two slots remain. Returns nullptr if two slots cannot be made free;
    // otherwise the caller must prepare the follower with the next GetSqe() before any other
    // SQE is acquired.
    //
    struct io_uring_sqe* GetLinkedSqe();

    void LedgerAccounted(char const* site, struct io_uring_sqe const* sqe, uintptr_t userData);
    void LedgerCompleted(char const* site,
                         uintptr_t userData,
                         int result,
                         int pendingCqesBefore,
                         int pendingCqesAfter,
                         int pendingOpsBefore,
                         int pendingOpsAfter);
    void LedgerEnterFailure(char const* site, int err);
    void LedgerTeardown(char const* site);
    static bool IsRetryableError(int err);
    void HandleFatalEnterError(char const* site, int err);

    // Slow path of GetSqe(): submit pending SQEs to make room in a full SQ.
    //
    void FlushFullSq();
#ifndef NDEBUG
    static void SetInjectedEnterError(int err);
    static uint64_t OffOwnerThreadTeardownCount();
    static void ResetOffOwnerThreadTeardownCount();
#endif

    pid_t OwnerTid() const { return m_ownerTid; }

    void Run(Context* ctx);

    // TODO lock down the guts
    //

    friend struct Descriptor;
    friend struct Handle;

    // Register/Unregister handle kernel fd registration only. The descriptor list is managed
    // directly by Descriptor constructors/destructors.
    //
    void Register(Descriptor*);
    void Unregister(Descriptor*);

    struct  io_uring m_ring;
    DescriptorList m_descriptors;
    int m_pendingOps{0};
    int m_pendingSqes{0};
    int m_ledgerAcquiredSinceSubmit{0};
    int m_ledgerAccountedSinceSubmit{0};
    pid_t m_ownerTid{0};
    bool m_initialized{false};
    bool m_filesRegistered{false};

    // io_uring fd registration table. Slots contain the real fd or -1 for empty. Registration is
    // opt-in via the Descriptor(Registered, ...) constructor. When a descriptor is registered, its
    // slot index is stored in Descriptor::m_registeredIndex and operations use IOSQE_FIXED_FILE.
    // The kernel-side table is registered SPARSE at Init; per-descriptor slots attach and detach
    // through FILES_UPDATE. m_freeSlots makes allocation O(1); m_registrationBroken is the sticky
    // latch — after the first update failure the feature is off for the ring's lifetime rather
    // than degrading per call (a failing registration path is a configuration problem, and
    // half-registered workloads are harder to reason about than unregistered ones).
    //
    std::vector<int> m_registered;
    std::vector<int> m_freeSlots;
    bool m_registrationBroken{false};
    UringConfiguration m_config;

    // Optional default provided buffer ring, registered by Init when configured and supported.
    // Held by pointer so its registration outlives Init and is torn down with the Uring.
    //
    std::unique_ptr<BufferRing> m_bufferRing;
    std::unique_ptr<BufferArena> m_bufferArena;
    PipePool m_pipePool;
};

} // end namespace io

} // end namespace coop

#include "descriptor.h"
