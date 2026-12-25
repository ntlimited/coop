#pragma once

#include <cassert>
#include <cstdint>
#include <liburing.h>
#include <vector>

#include "uring.h"

// Linux 6.12+ incremental provided-buffer consumption (IOU_PBUF_RING_INC / IORING_CQE_F_BUF_MORE)
// and Linux 6.10+ recv/send bundles (IORING_RECVSEND_BUNDLE). Guarded for older liburing headers;
// in liburing 2.8+, IORING_CQE_F_BUF_MORE is a macro and IOU_PBUF_RING_INC is an enumerator.
//
#ifndef IORING_CQE_F_BUF_MORE
#define IORING_CQE_F_BUF_MORE (1U << 4)
#ifndef IOU_PBUF_RING_INC
#define IOU_PBUF_RING_INC 2
#endif
#endif

#ifndef IORING_RECVSEND_BUNDLE
#define IORING_RECVSEND_BUNDLE (1U << 4)
#endif

static_assert(IOU_PBUF_RING_INC == 2, "IOU_PBUF_RING_INC UAPI value mismatch");
static_assert(IORING_CQE_F_BUF_MORE == (1U << 4), "IORING_CQE_F_BUF_MORE UAPI value mismatch");
static_assert(IORING_RECVSEND_BUNDLE == (1U << 4), "IORING_RECVSEND_BUNDLE UAPI value mismatch");

namespace coop
{

namespace io
{

// A provided buffer ring (IORING_REGISTER_PBUF_RING, kernel 5.19+): a pool of recv buffers the
// kernel draws from on its own schedule instead of the caller pinning one buffer per submitted
// recv.
//
// Why this exists
// ---------------
//
// coop's recv model is caller-owned: every recv names a userspace buffer at submit time, so a
// keep-alive connection that wants to stay armed must reserve a recv buffer for its whole
// lifetime even while idle. At C10K fan-out that is connection-count * bufsize of resident memory
// doing nothing. A buffer ring inverts the ownership: the application hands the kernel a pool
// once, arms recvs that name only the pool (via a group id), and the kernel selects a buffer id
// -- returned in cqe->flags -- only when bytes actually land. Idle connections hold no buffer.
// Resident recv memory tracks in-flight depth, not connection count.
//
// This is also the hard prerequisite for multishot recv and recv bundles, which have nowhere to
// put their data without a kernel-selected buffer.
//
// Incremental mode (IOU_PBUF_RING_INC, Linux 6.12+)
// -------------------------------------------------
//
// In classic mode each CQE consumes an entire slot regardless of how few bytes arrived. When
// `incremental = true`, Register() probes IOU_PBUF_RING_INC (gracefully falling back to classic
// mode on pre-6.12 kernels that reject the flag with -EINVAL). When active, the kernel packs
// successive receives end-to-end into the same slot and sets IORING_CQE_F_BUF_MORE while tail
// room remains. AcquireSlice()/ReleaseSlice() track the per-slot write offset, active userspace
// slice references (Chunk / BufLease), and kernel retirement, returning `bid` to the ring only
// after BOTH the kernel has finished with `bid` (F_BUF_MORE == 0) AND all userspace leases have
// released.
//
struct BufferRing
{
    BufferRing(BufferRing const&) = delete;
    BufferRing& operator=(BufferRing const&) = delete;

    // entries must be a power of two. bufSize is the fixed size of every buffer in the pool.
    // group is the buffer-group id named by recvs that draw from this ring; it must be unique
    // among buffer rings on the same Uring. When incremental is true, Register() requests
    // Linux 6.12+ IOU_PBUF_RING_INC and falls back to classic mode if unsupported.
    //
    BufferRing(uint16_t group, uint32_t entries, uint32_t bufSize, bool incremental = false)
    : m_group(group)
    , m_entries(entries)
    , m_bufSize(bufSize)
    , m_mask(io_uring_buf_ring_mask(entries))
    , m_incrementalRequested(incremental)
    , m_storage(size_t(entries) * bufSize)
    {
    }

    // Register the ring with the kernel and seed every slot. Returns 0 on success or a negative
    // errno. Call once, after the owning Uring has been Init()'d.
    //
    int Register(Uring& uring);

    ~BufferRing();

    uint16_t Group() const { return m_group; }
    uint32_t Entries() const { return m_entries; }
    uint32_t BufSize() const { return m_bufSize; }
    bool IsIncremental() const { return m_incrementalActive; }
    bool IncrementalRequested() const { return m_incrementalRequested; }

    uint32_t SlotRefs(uint32_t bid) const
    {
        assert(bid < m_slots.size());
        return m_slots[bid].refs;
    }

    uint32_t SlotOffset(uint32_t bid) const
    {
        assert(bid < m_slots.size());
        return m_slots[bid].offset;
    }

    bool SlotKernelDone(uint32_t bid) const
    {
        assert(bid < m_slots.size());
        return m_slots[bid].kernelDone;
    }

    // Enable or disable incremental CQE slice accounting in deterministic unit tests running on
    // pre-6.12 host kernels.
    //
    void SetIncrementalForTest(bool active) { m_incrementalActive = active; }

    // Base pointer of slot `bid`. Under incremental mode prefer AcquireSlice(), which computes
    // the exact sub-slot slice offset for each CQE.
    //
    char* Buffer(uint32_t bid) { return Slot(bid); }

    // Claim a delivered CQE slice from `bid` of `bytes` length. `bufMore` reflects
    // (cqe->flags & IORING_CQE_F_BUF_MORE) != 0. Increments the slot's reference count and
    // advances the incremental offset when IsIncremental() is active.
    //
    char* AcquireSlice(uint32_t bid, uint32_t bytes, bool bufMore = false)
    {
        assert(bid < m_slots.size());
        SlotState& s = m_slots[bid];
        if (m_incrementalActive)
        {
            assert(s.offset + bytes <= m_bufSize);
            char* ptr = Slot(bid) + s.offset;
            s.offset += bytes;
            s.refs++;
            if (!bufMore)
            {
                s.kernelDone = true;
                AdvanceKernelHead(bid);
            }
            else
            {
                s.kernelDone = false;
            }
            return ptr;
        }

        s.offset = 0;
        s.refs++;
        s.kernelDone = true;
        AdvanceKernelHead(bid);
        return Slot(bid);
    }

    // Synchronize the tracked kernel consumption cursor to `firstBid` at the start of a
    // multi-buffer IORING_RECVSEND_BUNDLE CQE, then claim consecutive ring-ordered slots via
    // AcquireNextBundleSlot(). Because Return() records the exact bid written to each ring slot
    // (even after arbitrary out-of-order BufLease drops), this reconstructs the exact sequence
    // of buffer IDs the kernel consumed from its ring head.
    //
    void SyncKernelHead(uint32_t firstBid)
    {
        assert(!m_ringOrder.empty());
        uint32_t const mask = static_cast<uint32_t>(m_mask);
        if (m_ringOrder[m_kernelHead & mask] == firstBid)
        {
            return;
        }
        for (uint32_t step = 1; step < m_entries; ++step)
        {
            if (m_ringOrder[(m_kernelHead + step) & mask] == firstBid)
            {
                m_kernelHead += step;
                return;
            }
        }
    }

    uint32_t AcquireNextBundleSlot(uint32_t* bidOut, char** dataOut)
    {
        assert(!m_ringOrder.empty());
        assert(!m_incrementalActive);
        uint32_t const mask = static_cast<uint32_t>(m_mask);
        uint32_t const bid = m_ringOrder[m_kernelHead & mask];
        m_kernelHead++;

        assert(bid < m_slots.size());
        SlotState& s = m_slots[bid];
        s.offset = 0;
        s.refs++;
        s.kernelDone = true;

        *bidOut = bid;
        *dataOut = Slot(bid);
        return m_bufSize;
    }

    // Drop one userspace reference on `bid`. Queues `bid` back onto the kernel ring (without
    // advancing tail yet) ONLY when both all userspace references have dropped AND the kernel
    // has retired `bid`. Returns true if `bid` was queued for Publish().
    //
    bool ReleaseSlice(uint32_t bid)
    {
        assert(bid < m_slots.size());
        SlotState& s = m_slots[bid];
        assert(s.refs > 0);
        if (--s.refs == 0 && s.kernelDone)
        {
            Return(bid);
            return true;
        }
        return false;
    }

    void ReleaseSliceAndPublish(uint32_t bid)
    {
        if (ReleaseSlice(bid))
        {
            Publish();
        }
    }

    // Hand slot `bid` straight back to the kernel ring. Batches: the slot is added to the ring
    // but only becomes visible to the kernel on Publish(). Single-buffer callers can use
    // ReturnAndPublish().
    //
    void Return(uint32_t bid)
    {
        assert(bid < m_entries);
        if (bid < m_slots.size())
        {
            assert(m_slots[bid].refs == 0 && "BufferRing::Return called while BufLease holds slot");
            m_slots[bid].offset = 0;
            m_slots[bid].kernelDone = false;
        }
        if (!m_ringOrder.empty())
        {
            uint32_t const ringIdx =
                (static_cast<uint32_t>(m_ring->tail) + m_pending) & static_cast<uint32_t>(m_mask);
            m_ringOrder[ringIdx] = static_cast<uint16_t>(bid);
        }
        io_uring_buf_ring_add(
            m_ring, Slot(bid), m_bufSize, static_cast<uint16_t>(bid), m_mask, m_pending++);
    }

    void Publish()
    {
        if (m_pending)
        {
            io_uring_buf_ring_advance(m_ring, m_pending);
            m_pending = 0;
        }
    }

    void ReturnAndPublish(uint32_t bid)
    {
        Return(bid);
        Publish();
    }

    // Decode a recv CQE that selected from this ring. Returns false if the CQE carried no buffer
    // (e.g. an -ENOBUFS or error completion), in which case the caller must re-arm.
    //
    static bool SelectedBuffer(struct io_uring_cqe* cqe, uint32_t* bidOut)
    {
        if (!(cqe->flags & IORING_CQE_F_BUFFER))
        {
            return false;
        }
        *bidOut = cqe->flags >> IORING_CQE_BUFFER_SHIFT;
        return true;
    }

    static bool BufferHasMore(struct io_uring_cqe* cqe)
    {
        return (cqe->flags & IORING_CQE_F_BUF_MORE) != 0;
    }

private:
    struct SlotState
    {
        uint32_t offset{0};
        uint32_t refs{0};
        bool     kernelDone{false};
    };

    char* Slot(uint32_t b) { return m_storage.data() + size_t(b) * m_bufSize; }

    void AdvanceKernelHead(uint32_t bid)
    {
        if (m_ringOrder.empty())
        {
            return;
        }
        uint32_t const mask = static_cast<uint32_t>(m_mask);
        if (m_ringOrder[m_kernelHead & mask] == bid)
        {
            m_kernelHead++;
            return;
        }
        for (uint32_t step = 1; step < m_entries; ++step)
        {
            if (m_ringOrder[(m_kernelHead + step) & mask] == bid)
            {
                m_kernelHead += step + 1;
                return;
            }
        }
    }

    Uring* m_uring{nullptr};
    struct io_uring_buf_ring* m_ring{nullptr};
    uint16_t m_group;
    uint32_t m_entries;
    uint32_t m_bufSize;
    int m_mask;
    uint32_t m_pending{0};
    uint32_t m_kernelHead{0};
    bool m_incrementalRequested{false};
    bool m_incrementalActive{false};
    bool m_ubuntuWorkaroundRegistered{false};
    std::vector<SlotState> m_slots;
    std::vector<uint16_t> m_ringOrder;
    std::vector<char> m_storage;
};

} // end namespace io
} // end namespace coop
