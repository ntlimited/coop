#include <cassert>
#include <cerrno>
#include <cstdint>
#include <liburing.h>
#include <spdlog/spdlog.h>

#include "handle.h"

#include "armed_handle.h"
#include "batch.h"
#include "descriptor.h"
#include "uring.h"

#include "coop/context.h"
#include "coop/coordinate_with.h"
#include "coop/coordinator.h"
#include "coop/detail/timer_tag.h"
#include "coop/perf/probe.h"
#include "coop/burst.h"
#include "coop/cooperator.h"
#include "coop/self.h"
#include "coop/thunk.h"

namespace coop
{

namespace io
{

Handle::Handle(
    Context* context,
    Descriptor& descriptor,
    Coordinator* coordinator)
: m_ring(descriptor.m_ring)
, m_descriptor(&descriptor)
, m_coord(coordinator)
, m_context(context)
, m_result(0)
, m_pendingCqes(0)
, m_timedOut(false)
, m_fastPathArmed(false)
{
}

Handle::Handle(
    Context* context,
    Uring* ring,
    Coordinator* coordinator)
: m_ring(ring)
, m_descriptor(nullptr)
, m_coord(coordinator)
, m_context(context)
, m_result(0)
, m_pendingCqes(0)
, m_timedOut(false)
, m_fastPathArmed(false)
{
}

Handle::~Handle()
{
    if (m_pendingCqes > 0)
    {
        Cancel();
        m_coord->Flash(m_context);
    }
    assert(Disconnected());
}

void Handle::Submit(struct io_uring_sqe* sqe)
{
    Submit(sqe, 1);
}

void Handle::Submit(struct io_uring_sqe* sqe, int pendingCqes)
{
    SPDLOG_TRACE("handle submit ctx={}", m_context->GetName());

    COOP_PERF_INC(m_context->GetCooperator()->GetPerfCounters(), perf::Counter::IoSubmit);
    ++m_context->m_statistics.ioSubmits;
    m_timedOut = false;
    m_fastPathArmed = false;
    m_pendingCqes = pendingCqes;
    m_expectNotif = pendingCqes > 1;
    m_ring->m_pendingOps++;
    m_coord->TryAcquire(m_context);
    if (m_descriptor)
    {
        m_descriptor->m_handles.Push(this);
    }

    if (m_descriptor && m_descriptor->m_registeredIndex >= 0)
    {
        sqe->fd = m_descriptor->m_registeredIndex;
        sqe->flags |= IOSQE_FIXED_FILE;
    }

    io_uring_sqe_set_data(sqe, reinterpret_cast<void*>(this));
    m_ring->LedgerAccounted("Handle::Submit", sqe, reinterpret_cast<uintptr_t>(this));
}

void Handle::SubmitWithTimeout(struct io_uring_sqe* sqe, time::Interval timeout)
{
    auto secs = std::chrono::duration_cast<std::chrono::seconds>(timeout);
    m_timeout.tv_sec = secs.count();
    m_timeout.tv_nsec = std::chrono::duration_cast<std::chrono::nanoseconds>(
        timeout - secs).count();
    SubmitLinked(sqe);
}

void Handle::SubmitLinked(struct io_uring_sqe* sqe)
{
    SPDLOG_TRACE("handle submit_linked ctx={}", m_context->GetName());

    m_timedOut = false;
    m_fastPathArmed = false;
    m_pendingCqes = 2;
    m_ring->m_pendingOps++;
    m_coord->TryAcquire(m_context);
    if (m_descriptor)
    {
        m_descriptor->m_handles.Push(this);
    }

    if (m_descriptor && m_descriptor->m_registeredIndex >= 0)
    {
        sqe->fd = m_descriptor->m_registeredIndex;
        sqe->flags |= IOSQE_FIXED_FILE;
    }

    // Mark the operation SQE as linked so the next SQE becomes a linked timeout
    //
    sqe->flags |= IOSQE_IO_LINK;
    io_uring_sqe_set_data(sqe, reinterpret_cast<void*>(this));
    m_ring->LedgerAccounted("Handle::SubmitLinked",
                            sqe,
                            reinterpret_cast<uintptr_t>(this));

    // Second SQE: linked timeout with tagged pointer (bit 0 set)
    //
    // The slot was reserved by GetLinkedSqe(), so this cannot flush or fail.
    //
    auto* timeout_sqe = m_ring->GetSqe();
    assert(timeout_sqe);
    io_uring_prep_link_timeout(timeout_sqe, &m_timeout, 0);
    io_uring_sqe_set_data(timeout_sqe, reinterpret_cast<void*>(
        reinterpret_cast<uintptr_t>(this) | 1));
    m_ring->LedgerAccounted("Handle::SubmitLinked.timeout",
                            timeout_sqe,
                            reinterpret_cast<uintptr_t>(this) | 1);
}

void Handle::Cancel()
{
    if (m_pendingCqes == 0)
    {
        return;
    }

    auto* sqe = m_ring->GetSqe();
    assert(sqe);

    // Cancel targets the original SQE by its userdata (untagged `this`). The cancel SQE's own
    // userdata is tagged so its completion routes to OnSecondaryComplete.
    //
    io_uring_prep_cancel(sqe, reinterpret_cast<void*>(this), 0);
    io_uring_sqe_set_data(sqe, reinterpret_cast<void*>(
        reinterpret_cast<uintptr_t>(this) | 1));
    m_ring->LedgerAccounted("Handle::Cancel",
                            sqe,
                            reinterpret_cast<uintptr_t>(this) | 1);
    m_pendingCqes++;
}

// DECLARED-PRIOR(io-defer-min-pending-ops,
// owner=declared-prior-gate,
// expires=first-independent-multi-architecture-io-batching-calibration):
// Minimum in-flight io_uring operations before an ordinary blocking op defers its submit across
// runnable peers. Below this the flow is effectively serial and benefits from a prompt eager
// submit; above it, when runnable peers exist on the cooperator, folding the submit into the
// batch-boundary Poll() amortizes the io_uring_enter(). The threshold is fixed without knowledge
// of this system's measured workload behaviour. It changes batching timing only -- when a submit
// reaches the kernel -- never whether an fsync runs.
//
static constexpr int kDeferMinPendingOps = 8;

bool Handle::DeferSubmit() const
{
    // Two distinct cases benefit from skipping Wait()'s eager Poll() and letting the SQE flush at
    // the scheduler's batch-boundary Poll():
    //
    //   1. Fast-path-armed ops (m_fastPathArmed): a nonblocking direct syscall just returned
    //      EAGAIN/EWOULDBLOCK, so an immediate io_uring_submit() has no inline completion to
    //      harvest. Deferring lets every active connection that hits EAGAIN in the same resume
    //      wave (including low-concurrency waves with PendingOps <= kDeferMinPendingOps) batch
    //      into one io_uring_enter() at the batch boundary, and lets ReapOnly() wake any peer
    //      whose CQE arrived meanwhile before the ring enters the kernel.
    //
    //   2. High-concurrency ordinary ring ops: io::Recv/Send/Read/Statx submit straight to
    //      io_uring without a prior nonblocking probe, so an eager Poll() often catches an inline
    //      completion and avoids two context switches. Deferring trades that inline check for
    //      cross-context SQE batching, which only amortizes io_uring_enter() when enough ops are
    //      in flight (PendingOps > kDeferMinPendingOps) AND runnable peers exist on this
    //      cooperator (HasRunnablePeers()) to contribute more SQEs before the batch boundary.
    //      Parked background operations (the submission drainer, multishot accept, idle keep-alive
    //      receives) contribute to PendingOps without providing runnable peers to batch with;
    //      requiring HasRunnablePeers() keeps a lone active flow on the zero-switch inline path
    //      and lets the tail context of a runnable wave flush the accumulated batch inline.
    //
    if (m_fastPathArmed)
    {
        return true;
    }

    return m_ring->PendingOps() > kDeferMinPendingOps &&
           m_context->GetCooperator()->HasRunnablePeers();
}

int Handle::Wait()
{
    // Fast path: submit pending SQEs and check for immediate completion. With COOP_TASKRUN
    // (or bare mode), task_work runs during io_uring_submit(), so synchronously completed
    // operations have CQEs ready immediately. This avoids two context switches (block +
    // resume) for the common case where the kernel completes the operation inline — e.g.
    // sends to sockets with available buffer space, recvs from sockets with data already
    // queued.
    //
    // Safety: Poll() may process CQEs for other handles, moving their blocked contexts to
    // the yielded list. This is safe — cooperative scheduling means no context switch occurs
    // until we explicitly block or yield.
    //
    // DeferSubmit() skips this eager Poll() when a prior nonblocking syscall already returned
    // EAGAIN (MarkFastPathArmed) or when runnable peer contexts exist under high in-flight
    // concurrency so SQEs accumulate into the scheduler's batch-boundary Poll().
    //
    bool const defer = DeferSubmit();
    m_fastPathArmed = false;
    if (!defer)
    {
        m_ring->Poll();
        if (m_pendingCqes == 0)
        {
            return m_result;
        }
    }

    // Slow path: operation not yet complete, block until CQE arrives. The coordinator is
    // still held (from Submit's TryAcquire), so Acquire will block. When the CQE eventually
    // completes, Finalize releases the coordinator and unblocks us.
    //
    CoordinateWith(m_context, m_coord);
    return m_result;
}

int Handle::WaitKill()
{
    // Same fast path as Wait(): submit pending SQEs and consume any CQEs that are already ready,
    // unless DeferSubmit() folds submission into the scheduler's batch-boundary Poll() (see
    // MarkFastPathArmed / DeferSubmit).
    //
    bool const defer = DeferSubmit();
    m_fastPathArmed = false;
    if (!defer)
    {
        m_ring->Poll();
        if (m_pendingCqes == 0)
        {
            // Completion has already transferred ownership or bytes. Observe cancellation
            // for its deadline/kill diagnosis without replacing the actual operation result.
            //
            (void)coop::detail::KillAwareWaitCancelled(m_context);
            return m_result;
        }
    }

    auto result = CoordinateWithKill(m_context, m_coord);
    if (result.Killed())
    {
        // Cancellation cannot undo an operation that already succeeded. Drain the original
        // completion and every secondary CQE before selecting its result, so accepted
        // descriptors and transferred bytes remain visible if completion beats cancellation.
        //
        Cancel();
        m_coord->Flash(m_context);
        return m_result;
    }

    m_coord->Release(m_context, false);
    return m_result;
}

int Handle::WaitWithoutYield()
{
    // CONTRACT(non-yielding-completion): only an application context on the issuing
    // cooperator may drive its native ring. An already completed submitted operation is valid.
    coop::detail::AssertNotInThunk();
    assert(Cooperator::thread_cooperator != nullptr);
    coop::detail::AssertYieldAllowed(Cooperator::thread_cooperator, "Handle::WaitWithoutYield");
    auto* current = Self();
    assert(current != nullptr);
    assert(m_context != nullptr);
    assert(current->GetCooperator() == m_context->GetCooperator());
    assert(m_ring == current->GetCooperator()->GetUring());
    while (m_pendingCqes > 0)
    {
        m_ring->WaitAndPoll();
    }
    return m_result;
}

int Handle::Result() const
{
    assert(m_pendingCqes == 0);
    return m_result;
}

void Handle::Finalize(int cqeResult, uintptr_t cqeUserData)
{
    int pendingCqesBefore = m_pendingCqes;
    int pendingOpsBefore = m_ring->m_pendingOps;
    if (--m_pendingCqes > 0)
    {
        m_ring->LedgerCompleted("Handle::Finalize.partial",
                                cqeUserData,
                                cqeResult,
                                pendingCqesBefore,
                                m_pendingCqes,
                                pendingOpsBefore,
                                m_ring->m_pendingOps);
        return;
    }

    m_ring->m_pendingOps--;
    m_ring->LedgerCompleted("Handle::Finalize.final",
                            cqeUserData,
                            cqeResult,
                            pendingCqesBefore,
                            m_pendingCqes,
                            pendingOpsBefore,
                            m_ring->m_pendingOps);

    if (m_descriptor)
    {
        this->Pop();
    }
    // The ring has reported this submission's last CQE. Run the hook before
    // Release queues a continuation or marks a waiter runnable.
    if (m_syncCqe)
    {
        SyncCqeFn fn = m_syncCqe;
        void* arg = m_syncCqeArg;
        m_syncCqe = nullptr;
        m_syncCqeArg = nullptr;
        fn(arg);
    }
    m_coord->Release(m_context, false /* schedule */);
}

// Both completion handlers read cqe->res and then drop the CQE; neither depends on the kernel
// reclaiming the slot mid-drain. CQ-head advancement is therefore not performed here — Uring::Poll
// reaps a whole batch with a single io_uring_cq_advance(n) after the last callback returns,
// collapsing what would be N per-CQE release stores to the kernel-visible head into one store.
//
void Handle::Complete(struct io_uring_cqe* cqe)
{
    COOP_PERF_INC(m_context->GetCooperator()->GetPerfCounters(), perf::Counter::IoComplete);
    ++m_context->m_statistics.ioCompletes;

    // A zero-copy send completes twice: the result CQE (F_MORE set), then the F_NOTIF
    // buffer-release CQE — the notification must not overwrite the transfer result. A
    // FAILED zc send posts a single CQE with neither flag and NO notification follows;
    // detecting that here drains the expected-but-never-coming second count, or the
    // handle would wait forever.
    //
    if (cqe->flags & IORING_CQE_F_NOTIF)
    {
        m_expectNotif = false;
    }
    else
    {
        m_result = cqe->res;
        if (m_expectNotif && !(cqe->flags & IORING_CQE_F_MORE))
        {
            m_expectNotif = false;
            m_pendingCqes--;
        }
    }
    SPDLOG_TRACE("handle complete result={}", m_result);
    Finalize(cqe->res, reinterpret_cast<uintptr_t>(io_uring_cqe_get_data(cqe)));
}

void Handle::OnSecondaryComplete(struct io_uring_cqe* cqe)
{
    SPDLOG_TRACE("handle secondary complete result={}", cqe->res);
    if (cqe->res == -ETIME)
    {
        m_timedOut = true;
    }
    Finalize(cqe->res, reinterpret_cast<uintptr_t>(io_uring_cqe_get_data(cqe)));
}

void Handle::Callback(struct io_uring_cqe* cqe)
{
    auto data = reinterpret_cast<uintptr_t>(io_uring_cqe_get_data(cqe));
    // Reserved MSG_RING doorbell cookie: notification only, with no Handle ownership.
    if (data == 0)
        return;

    // Bit 1 (0x2) marks a multishot ArmedHandle CQE -- a distinct lifecycle that holds its
    // coordinator across an unbounded CQE stream rather than the one-shot count-to-zero this
    // Handle owns. Route it out before the one-shot decode. Bit 0 (0x1) then disambiguates within
    // each species: linked-timeout/cancel for Handle, recv-vs-cancel-ack for ArmedHandle.
    //
    if (data & 0x2)
    {
        detail::ArmedDispatch(cqe, data);
        return;
    }

    // Bit 2 (0x4) with bit 1 clear partitions into two disjoint encodings:
    //   - Small integer cookies (ptr == 0, i.e. 0x4 or 0x5): the cooperator's single deadline
    //     timer (docs/timer_wheel_001.md). Expiry clears the armed flag so the scheduler re-arms
    //     for the next nearest deadline; an IORING_TIMEOUT_UPDATE ack (bit 0 also set) is dropped.
    //   - Non-null 8-byte-aligned pointer (ptr != 0): an io::BatchItem CQE (bit 0 = cancel ack).
    //
    if (data & coop::detail::kTimerTag)
    {
        if ((data & ~uintptr_t(0x7)) == 0)
        {
            if (!(data & 0x1))
            {
                Cooperator::thread_cooperator->OnTimerExpired();
            }
            return;
        }
        detail::BatchDispatch(cqe, data);
        return;
    }

    auto* handle = reinterpret_cast<Handle*>(data & ~uintptr_t(0x7));

    if (data & 1)
    {
        handle->OnSecondaryComplete(cqe);
    }
    else
    {
        handle->Complete(cqe);
    }
}

} // end namespace coop::io
} // end namespace coop
