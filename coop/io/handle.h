#pragma once

#include <cerrno>
#include <cstdint>
#include <linux/time_types.h>

#include "coop/detail/embedded_list.h"
#include "coop/time/interval.h"

struct io_uring_cqe;
struct io_uring_sqe;

namespace coop
{

struct Context;
struct Coordinator;

namespace io
{

struct Descriptor;
struct Uring;

namespace detail { struct HandleExtension; }

// Handle to an event being processed by io_uring. Each Handle owns exactly one logical operation
// and tracks all CQEs that operation will produce. The address of the Handle is passed to io_uring
// as SQE userdata; CQE callbacks route back through it. This means the Handle MUST remain alive
// and at a stable address until every CQE has been accounted for.
//
// Lifecycle
// ---------
//
//   Submit(sqe)                               CQE arrives (uring Poll)
//       │                                          │
//       ▼                                          ▼
//   ┌─────────┐   Complete/OnSecondary    ┌──────────────┐
//   │SUBMITTED├──────────────────────────►│  Finalize()  │
//   │ cqes=1  │   (each CQE decrements)  │  --cqes > 0? │
//   └────┬────┘                           └──────┬───────┘
//        │                                       │ cqes == 0
//        │ Cancel()                              ▼
//        │ (submits cancel SQE,           ┌────────────┐
//        │  ++cqes)                       │  COMPLETE   │
//        ▼                                │  Pop, Rel.  │
//   ┌──────────┐   cancel + orig CQEs     │  --pending  │
//   │CANCELLING├─────────────────────────►└────────────┘
//   │ cqes=2+  │   (via Finalize)
//   └──────────┘
//
// The coordinator is TryAcquire'd at Submit and Release'd at Finalize(cqes==0). External code
// blocks on the coordinator (via Flash or CoordinateWith) to wait for completion.
//
// Blocking IO (Wait)
//
//   The blocking IO macros call `return handle.Wait()` which blocks via CoordinateWith on
//   the Handle's coordinator. Wait is NOT kill-aware — it blocks until the IO completes
//   regardless of kill state. This allows post-kill cleanup IO (flushing, goodbye messages).
//   Callers that want kill-aware IO use CoordinateWithKill explicitly with async handles.
//   The Handle destructor runs Cancel + Flash to drain any remaining CQEs before the stack
//   unwinds.
//
// Destructor safety
//
//   If pendingCqes > 0 when the Handle is destroyed (typical during shutdown — the context was
//   killed before the IO completed), the destructor submits a cancel and blocks via Flash:
//
//       ~Handle:  Cancel() ──► Flash() ──► [blocked] ──► CQEs arrive ──► [unblocked] ──► done
//
//   Flash blocks the context cooperatively, which preserves the stack frame and therefore the
//   Handle's address. The cooperator loop keeps polling uring (guarded by PendingOps > 0) so
//   the cancel CQE arrives promptly — typically on the very next Poll() cycle. Only after all
//   CQEs have been processed and pendingCqes reaches zero does the destructor return and the
//   stack frame unwind.
//
// Tagged pointer dispatch
//
//   Handle inherits EmbeddedListHookups<Handle> which contains two pointer members (prev, next).
//   This guarantees at least 8-byte alignment, so the low 3 bits of any Handle* are always zero.
//   Bit 0 is stolen to distinguish primary CQEs (the operation itself) from secondary CQEs
//   (cancel acknowledgments, linked timeout completions).
//
struct Handle : EmbeddedListHookups<Handle>
{
    using List = EmbeddedList<Handle>;

    Handle(Handle const&) = delete;
    Handle(Handle&&) = delete;

    Handle(Context*, Descriptor&, Coordinator*);
    Handle(Context*, Uring*, Coordinator*);
    ~Handle();

    // Block until the operation completes. Uses CoordinateWith on the Handle's coordinator.
    // Not kill-aware — callers that need kill sensitivity use WaitKill() or the generated
    // blocking *Kill wrappers.
    //
    int Wait();

    // Kill-aware variant of Wait(). A kill or expired deadline requests cancellation, then
    // drains the original operation and every secondary CQE before returning its kernel result.
    // Completion wins a cancellation race: accepted descriptors and transferred byte counts
    // remain visible. Returns -ECANCELED when the operation itself was cancelled. An already
    // completed operation keeps its result while still observing the context's kill/deadline.
    //
    int WaitKill();

    // CONTRACT(non-yielding-completion): block the owning cooperator's OS thread while driving
    // this Handle's native ring until every CQE for the submitted operation has drained. The
    // caller must be a running application context on that cooperator, either the issuer or a
    // sibling. Cross-thread, non-native-ring, scheduler-thunk and recursive CQE-dispatch use are
    // outside the contract. The Handle must have been submitted; it, its issuer, coordinator,
    // descriptor and referenced buffers must remain alive at stable addresses through completion.
    // Progress must not require another context or continuation on this cooperator to run.
    // This does not yield, acquire the coordinator, cancel the operation, or guarantee a deadline.
    // Negative operation results return normally. Queued contexts and continuations may still hold
    // captured objects after return; their owners must keep those objects alive until they retire.
    //
    int WaitWithoutYield();

    // Return the cached result. Only valid after all CQEs have been accounted for (asserts
    // m_pendingCqes == 0).
    //
    int Result() const;

    bool TimedOut() const { return m_timedOut; }

    // Mark this submission as the io_uring fallback of a speculative nonblocking syscall that
    // just returned EAGAIN/EWOULDBLOCK. Wait()/WaitKill() then skip their eager inline-completion
    // Poll() and let the SQE accumulate for the scheduler's batch-boundary Poll(), avoiding a
    // guaranteed-empty per-op io_uring_submit(). Reset on Submit()/SubmitWithTimeout() and when
    // consumed by Wait()/WaitKill().
    //
    void MarkFastPathArmed() { m_fastPathArmed = true; }

    void Submit(struct io_uring_sqe*);

    // Multi-CQE submission for operations that complete in a fixed number of CQEs
    // (SEND_ZC: the result CQE plus its F_NOTIF buffer-release CQE). The coordinator
    // releases only after all of them drain — a blocking wrapper therefore also
    // guarantees the buffer is kernel-released before the caller regains it.
    //
    void Submit(struct io_uring_sqe*, int pendingCqes);

    // Submit with a linked timeout. Converts the interval to a __kernel_timespec stored in
    // m_timeout, marks the operation SQE with IOSQE_IO_LINK, appends a linked timeout SQE,
    // and sets m_pendingCqes to 2. The SQE must come from Uring::GetLinkedSqe (or
    // HandleExtension::GetLinkedSqe), which reserves the follower's slot.
    //
    void SubmitWithTimeout(struct io_uring_sqe*, time::Interval timeout);

    // Cancel an in-flight operation. Submits an IORING_OP_ASYNC_CANCEL targeting our original
    // SQE's userdata. The cancel acknowledgment CQE is routed to OnSecondaryComplete. No-op if
    // m_pendingCqes == 0.
    //
    void Cancel();

    // Invoked when the primary completion queue event is received (untagged pointer).
    //
    void Complete(struct io_uring_cqe*);

    // Runs in the CQE callback, once, when the last CQE drops pending to zero,
    // before the coordinator is released. Resume order does not decide it.
    using SyncCqeFn = void (*)(void*);
    void SetSyncCqe(SyncCqeFn fn, void* arg)
    {
        m_syncCqe = fn;
        m_syncCqeArg = arg;
    }

    // Invoked for secondary CQEs: cancel acknowledgments and linked timeout completions. Routed
    // here via the tagged pointer (bit 0 set in userdata).
    //
    void OnSecondaryComplete(struct io_uring_cqe*);

    // Dispatches a CQE to the correct Handle method based on the tag bit in the userdata pointer.
    //
    static void Callback(struct io_uring_cqe* cqe);

private:
    friend struct detail::HandleExtension;

    // Submit with a linked timeout using a pre-populated m_timeout. Called by SubmitWithTimeout
    // after converting the interval.
    //
    void SubmitLinked(struct io_uring_sqe*);

    // Shared finalization logic. Decrements m_pendingCqes and only releases the coordinator
    // when it hits zero.
    //
    void Finalize(int cqeResult, uintptr_t cqeUserData);

    // Whether Wait()/WaitKill() should skip the eager submit and let the SQE accumulate for the
    // scheduler's batch-boundary Poll(). True when MarkFastPathArmed() recorded a prior nonblocking
    // EAGAIN, or when both in-flight ring depth exceeds the batching threshold and runnable peers
    // exist on the cooperator to contribute to the batch. See handle.cpp.
    //
    bool DeferSubmit() const;

    Uring*          m_ring;
    Descriptor*     m_descriptor;
    Coordinator*    m_coord;
    Context*        m_context;

    int     m_result;
    int     m_pendingCqes;
    bool    m_expectNotif{false};
    bool    m_timedOut;
    bool    m_fastPathArmed{false};
    SyncCqeFn m_syncCqe{nullptr};
    void* m_syncCqeArg{nullptr};

    struct __kernel_timespec m_timeout;
};

} // end namespace coop::io
} // end namespace coop
