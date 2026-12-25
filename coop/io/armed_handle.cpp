#include <cassert>
#include <cerrno>
#include <cstdint>
#include <liburing.h>

#include "armed_handle.h"
#include "armed_accept.h"
#include "detail/armed_handle_impl.hpp"

#include "buffer_ring.h"
#include "descriptor.h"
#include "uring.h"

namespace coop
{

namespace io
{

namespace detail
{

void ArmedDispatch(struct io_uring_cqe* cqe, uintptr_t data)
{
    if (data & kSpeciesTag)
    {
        ArmedAccept::Dispatch(cqe, data);
    }
    else
    {
        ArmedHandle::Dispatch(cqe, data);
    }
}

} // end namespace coop::io::detail

template struct ArmedHandleImpl<ArmedHandle, ArmedRecvEntry>;

ArmedHandle::ArmedHandle(
    Context* context,
    Descriptor& descriptor,
    BufferRing* bufferRing,
    Coordinator* coordinator,
    bool bundle /* = false */)
: ArmedHandleImpl<ArmedHandle, ArmedRecvEntry>(context, descriptor, coordinator)
, m_bufferRing(bufferRing)
{
    SetBundle(bundle);
}

ArmedHandle::~ArmedHandle()
{
    TeardownDrain();

    bool returnedBuffer = false;
    if (m_returnBid >= 0)
    {
        returnedBuffer |= m_bufferRing->ReleaseSlice(static_cast<uint32_t>(m_returnBid));
        m_returnBid = -1;
        m_currentData = nullptr;
        m_currentLen = 0;
    }

    // Unread chunks still own pool slice references. The pool can serve other connections
    // after this handle is gone, so release queued slices as well as the last consumed
    // chunk. Under IOU_PBUF_RING_INC, ReleaseSlice returns a slot only when both kernel
    // retirement (F_BUF_MORE == 0) and all detached BufLeases have completed.
    //
    while (m_qCount > 0)
    {
        Slot s = DequeueSlot();
        if (s.entry.bid >= 0)
        {
            returnedBuffer |= m_bufferRing->ReleaseSlice(static_cast<uint32_t>(s.entry.bid));
        }
    }
    if (returnedBuffer)
    {
        m_bufferRing->Publish();
    }
}

void ArmedHandle::SetBundle(bool enable /* = true */)
{
    // Linux 6.10+ IORING_RECVSEND_BUNDLE operates over fixed-size classic provided-buffer
    // slots; automatically keep bundle off when the attached ring is incremental.
    //
    m_bundle = enable && m_bufferRing && !m_bufferRing->IsIncremental();
}

void ArmedHandle::PrepSqe(struct io_uring_sqe* sqe)
{
    // A multishot recv that names only the buffer group: the kernel selects a pool
    // buffer per delivery and reports its id in cqe->flags. No userspace recv buffer is
    // pinned.
    //
    io_uring_prep_recv_multishot(sqe, m_descriptor->m_fd, nullptr, 0, 0);
    sqe->flags |= IOSQE_BUFFER_SELECT;
    sqe->buf_group = m_bufferRing->Group();
    if (m_bundle && !m_bufferRing->IsIncremental())
    {
        sqe->ioprio |= IORING_RECVSEND_BUNDLE;
    }
}

uint32_t ArmedHandle::QueueBound() const
{
    return m_bufferRing->Entries();
}

void ArmedHandle::Dispatch(struct io_uring_cqe* cqe, uintptr_t data)
{
    auto* self = reinterpret_cast<ArmedHandle*>(data & ~uintptr_t(0x7));
    if (data & kCancelTag)
    {
        self->OnCancelAck(cqe);
    }
    else
    {
        self->OnCqe(cqe);
    }
}

void ArmedHandle::DiscardCqeBuffers(uint32_t bid, uint32_t bytes, bool bufMore)
{
    uint32_t const bufSize = m_bufferRing->BufSize();
    if (!m_bufferRing->IsIncremental() && bytes > bufSize)
    {
        m_bufferRing->SyncKernelHead(bid);
        uint32_t remaining = bytes;
        bool returned = false;
        while (remaining > 0)
        {
            uint32_t slotBid = 0;
            char* slotData = nullptr;
            uint32_t const cap = m_bufferRing->AcquireNextBundleSlot(&slotBid, &slotData);
            uint32_t const chunkLen = remaining < cap ? remaining : cap;
            returned |= m_bufferRing->ReleaseSlice(slotBid);
            remaining -= chunkLen;
        }
        if (returned)
        {
            m_bufferRing->Publish();
        }
        return;
    }

    (void)m_bufferRing->AcquireSlice(bid, bytes, bufMore);
    m_bufferRing->ReleaseSliceAndPublish(bid);
}

void ArmedHandle::OnCqe(struct io_uring_cqe* cqe)
{
    int res = cqe->res;
    bool more = (cqe->flags & IORING_CQE_F_MORE) != 0;
    bool bufMore = BufferRing::BufferHasMore(cqe);
    uint32_t bid = 0;
    bool hasBuf = BufferRing::SelectedBuffer(cqe, &bid);

    // The CQ head is not advanced here. Uring::Poll reaps the whole ready batch and
    // issues a single io_uring_cq_advance after the last callback returns; a per-CQE
    // io_uring_cqe_seen would double-advance the kernel head. cqe stays valid for the
    // duration of this callback, which is all the buffer-id and result reads require.
    //

    if (!more)
    {
        // This multishot will produce no further CQEs.
        //
        m_armed = false;
        m_ring->m_pendingOps--;
    }

    if (m_tearingDown)
    {
        // Draining toward destruction: surface nothing, release any CQE-attached slice(s)
        // through BufferRing's ref/retirement accounting, and wake the destructor's Flash
        // once everything outstanding has drained.
        //
        if (hasBuf)
        {
            DiscardCqeBuffers(bid, res > 0 ? static_cast<uint32_t>(res) : 0u, bufMore);
        }
        MaybeReleaseForTeardown();
        return;
    }

    // Pre-6.10 kernels reject IORING_RECVSEND_BUNDLE on the initial multishot SQE with
    // -EINVAL. Fall back to standard multishot recv transparently without surfacing an
    // error to the consumer.
    //
    if (res == -EINVAL && m_bundle && m_delivered == 0)
    {
        if (hasBuf)
        {
            DiscardCqeBuffers(bid, 0u, bufMore);
        }
        m_bundle = false;
        Arm();
        return;
    }

    if (res == -ENOBUFS)
    {
        // The pool drained and the kernel disarmed the multishot. Surface a terminal so
        // the caller recycles consumed buffers and calls Arm() to resume.
        //
        if (hasBuf)
        {
            DiscardCqeBuffers(bid, 0u, bufMore);
        }
        m_enobufs++;
        m_finalResult = res;
        EnqueueSlot(Entry{nullptr, -1}, res);
        WakeConsumer();
        return;
    }

    if (res < 0)
    {
        if (hasBuf)
        {
            DiscardCqeBuffers(bid, 0u, bufMore);
        }
        m_finalResult = res;
        EnqueueSlot(Entry{nullptr, -1}, res);
        WakeConsumer();
        return;
    }

    if (res == 0)
    {
        // Peer closed (EOF). Release any zero-byte buffer attached by the kernel right
        // away so a finished handle does not pin a pool buffer until destruction.
        //
        if (hasBuf)
        {
            DiscardCqeBuffers(bid, 0u, bufMore);
        }
        m_finalResult = 0;
        EnqueueSlot(Entry{nullptr, -1}, 0);
        WakeConsumer();
        return;
    }

    // res > 0: data chunk(s). Under IORING_RECVSEND_BUNDLE on a classic fixed-slot ring,
    // a single CQE with res > bufSize spans multiple ring buffers in ring-push order.
    //
    uint32_t const totalBytes = static_cast<uint32_t>(res);
    uint32_t const bufSize = m_bufferRing->BufSize();

    if (hasBuf && !m_bufferRing->IsIncremental() && totalBytes > bufSize)
    {
        m_bufferRing->SyncKernelHead(bid);
        uint32_t remaining = totalBytes;
        while (remaining > 0)
        {
            uint32_t slotBid = 0;
            char* slotData = nullptr;
            uint32_t const cap = m_bufferRing->AcquireNextBundleSlot(&slotBid, &slotData);
            uint32_t const chunkLen = remaining < cap ? remaining : cap;
            EnqueueSlot(Entry{slotData, static_cast<int32_t>(slotBid)},
                        static_cast<int32_t>(chunkLen));
            remaining -= chunkLen;
        }
    }
    else
    {
        char* data = hasBuf ? m_bufferRing->AcquireSlice(bid, totalBytes, bufMore) : nullptr;
        EnqueueSlot(Entry{data, hasBuf ? static_cast<int32_t>(bid) : -1}, res);
    }

    m_delivered++;
    if (!more)
    {
        // Benign multishot termination with data still flowing — re-arm transparently so
        // the connection keeps receiving.
        //
        Arm();
    }

    WakeConsumer();
}

void ArmedHandle::OnCancelAck(struct io_uring_cqe* cqe)
{
    // CQ-head advance is deferred to Uring::Poll's batch io_uring_cq_advance (see
    // OnCqe); this callback only acknowledges the cancel and drains toward teardown.
    //
    (void)cqe;
    m_cancelPending = false;
    m_ring->m_pendingOps--;
    MaybeReleaseForTeardown();
}

void ArmedHandle::RecycleCurrent()
{
    if (m_returnBid >= 0)
    {
        m_bufferRing->ReleaseSliceAndPublish(static_cast<uint32_t>(m_returnBid));
        m_returnBid = -1;
        m_currentData = nullptr;
        m_currentLen = 0;
    }
}

BufLease ArmedHandle::DetachCurrent() noexcept
{
    if (m_returnBid < 0)
    {
        return BufLease{};
    }
    BufLease lease(m_bufferRing, m_currentData, m_currentLen, m_returnBid);
    m_returnBid = -1;
    m_currentData = nullptr;
    m_currentLen = 0;
    return lease;
}

int ArmedHandle::Next(Chunk* out)
{
    RecycleCurrent();

    Entry entry;
    int res = NextSlot(&entry, /*killAware=*/false);

    if (res > 0 && entry.bid >= 0)
    {
        m_returnBid = entry.bid;
        m_currentData = entry.data;
        m_currentLen = static_cast<uint32_t>(res);
    }
    *out = Chunk{entry.data, res, entry.bid};
    return res;
}

int ArmedHandle::Next(Chunk* out, time::Interval timeout)
{
    RecycleCurrent();

    Entry entry;
    int res = NextSlotTimed(&entry, timeout, /*killAware=*/false);

    if (res > 0 && entry.bid >= 0)
    {
        m_returnBid = entry.bid;
        m_currentData = entry.data;
        m_currentLen = static_cast<uint32_t>(res);
    }
    *out = Chunk{entry.data, res, entry.bid};
    return res;
}

int ArmedHandle::NextKill(Chunk* out)
{
    if (coop::detail::KillAwareWaitCancelled(m_context))
    {
        *out = Chunk{nullptr, -ECANCELED, -1};
        return -ECANCELED;
    }

    RecycleCurrent();

    Entry entry;
    int res = NextSlot(&entry, /*killAware=*/true);

    if (res > 0 && entry.bid >= 0)
    {
        m_returnBid = entry.bid;
        m_currentData = entry.data;
        m_currentLen = static_cast<uint32_t>(res);
    }
    *out = Chunk{entry.data, res, entry.bid};
    return res;
}

int ArmedHandle::NextKill(Chunk* out, time::Interval timeout)
{
    if (coop::detail::KillAwareWaitCancelled(m_context))
    {
        *out = Chunk{nullptr, -ECANCELED, -1};
        return -ECANCELED;
    }

    RecycleCurrent();

    Entry entry;
    int res = NextSlotTimed(&entry, timeout, /*killAware=*/true);

    if (res > 0 && entry.bid >= 0)
    {
        m_returnBid = entry.bid;
        m_currentData = entry.data;
        m_currentLen = static_cast<uint32_t>(res);
    }
    *out = Chunk{entry.data, res, entry.bid};
    return res;
}

int ArmedHandle::Next(BufLease* out)
{
    out->Reset();
    RecycleCurrent();

    Entry entry;
    int res = NextSlot(&entry, /*killAware=*/false);

    if (res > 0 && entry.bid >= 0)
    {
        *out = BufLease(m_bufferRing, entry.data, static_cast<uint32_t>(res), entry.bid);
    }
    return res;
}

int ArmedHandle::Next(BufLease* out, time::Interval timeout)
{
    out->Reset();
    RecycleCurrent();

    Entry entry;
    int res = NextSlotTimed(&entry, timeout, /*killAware=*/false);

    if (res > 0 && entry.bid >= 0)
    {
        *out = BufLease(m_bufferRing, entry.data, static_cast<uint32_t>(res), entry.bid);
    }
    return res;
}

int ArmedHandle::NextKill(BufLease* out)
{
    if (coop::detail::KillAwareWaitCancelled(m_context))
    {
        out->Reset();
        return -ECANCELED;
    }

    out->Reset();
    RecycleCurrent();

    Entry entry;
    int res = NextSlot(&entry, /*killAware=*/true);

    if (res > 0 && entry.bid >= 0)
    {
        *out = BufLease(m_bufferRing, entry.data, static_cast<uint32_t>(res), entry.bid);
    }
    return res;
}

int ArmedHandle::NextKill(BufLease* out, time::Interval timeout)
{
    if (coop::detail::KillAwareWaitCancelled(m_context))
    {
        out->Reset();
        return -ECANCELED;
    }

    out->Reset();
    RecycleCurrent();

    Entry entry;
    int res = NextSlotTimed(&entry, timeout, /*killAware=*/true);

    if (res > 0 && entry.bid >= 0)
    {
        *out = BufLease(m_bufferRing, entry.data, static_cast<uint32_t>(res), entry.bid);
    }
    return res;
}

} // end namespace io
} // end namespace coop
