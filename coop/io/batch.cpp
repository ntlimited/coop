#include "batch.h"

#include <cassert>
#include <cerrno>
#include <cstdint>
#include <liburing.h>

#include "descriptor.h"
#include "uring.h"

#include "coop/context.h"
#include "coop/coordinate_with.h"
#include "coop/cooperator.h"
#include "coop/perf/probe.h"
#include "coop/self.h"

namespace coop
{

namespace io
{

Batch::Batch(Context* ctx, BatchItem* items, size_t capacity, Uring* ring)
: m_context(ctx ? ctx : Self())
, m_ring(ring)
, m_items(items)
, m_capacity(capacity)
{
    assert(m_context != nullptr);
    if (!m_ring)
    {
        m_ring = m_context->GetCooperator()->GetUring();
    }
    assert(m_ring != nullptr);
    assert(m_items != nullptr || m_capacity == 0);
}

Batch::Batch(BatchItem* items, size_t capacity)
: Batch(Self(), items, capacity, nullptr)
{
}

Batch::~Batch()
{
    if (m_pendingCqes > 0)
    {
        Cancel();
        m_coord.Flash(m_context);
    }
    assert(m_pendingCqes == 0);
    assert(!m_coord.IsHeld());
}

struct io_uring_sqe* Batch::AcquireSlot(Descriptor& desc, BatchItem** outItem)
{
    assert(desc.m_ring == m_ring && "All descriptors in an io::Batch must belong to one Uring");
    if (m_submitted >= m_capacity)
    {
        return nullptr;
    }

    auto* sqe = m_ring->GetSqe();
    if (!sqe)
    {
        return nullptr;
    }

    BatchItem& item = m_items[m_submitted];
    item.m_batch = this;
    item.m_result = 0;
    item.m_pendingCqes = 1;
    item.m_flags = 0;
    *outItem = &item;
    return sqe;
}

void Batch::CommitSlot(Descriptor& desc, struct io_uring_sqe* sqe, BatchItem* item)
{
    if (desc.m_registeredIndex >= 0)
    {
        sqe->fd = desc.m_registeredIndex;
        sqe->flags |= IOSQE_FIXED_FILE;
    }

    uintptr_t const userData = reinterpret_cast<uintptr_t>(item) | detail::kBatchTag;
    io_uring_sqe_set_data(sqe, reinterpret_cast<void*>(userData));

    if (m_pendingCqes == 0)
    {
        bool const acquired = m_coord.TryAcquire(m_context);
        assert(acquired);
        (void)acquired;
    }

    ++m_pendingCqes;
    ++m_ring->m_pendingOps;
    ++m_submitted;

    COOP_PERF_INC(m_context->GetCooperator()->GetPerfCounters(), perf::Counter::IoSubmit);
    ++m_context->m_statistics.ioSubmits;
    m_ring->LedgerAccounted("Batch::Submit", sqe, userData);
}

bool Batch::AddRead(Descriptor& desc, void* buf, size_t size, off_t offset, int rwFlags)
{
    assert(size <= UINT32_MAX);
    BatchItem* item = nullptr;
    auto* sqe = AcquireSlot(desc, &item);
    if (!sqe)
    {
        return false;
    }

    io_uring_prep_read(
        sqe, desc.m_fd, buf, static_cast<unsigned>(size), static_cast<uint64_t>(offset));
    sqe->rw_flags = FilterSupportedRwFlags(desc, rwFlags);
    CommitSlot(desc, sqe, item);
    return true;
}

bool Batch::AddWrite(Descriptor& desc, void const* buf, size_t size, off_t offset, int rwFlags)
{
    assert(size <= UINT32_MAX);
    BatchItem* item = nullptr;
    auto* sqe = AcquireSlot(desc, &item);
    if (!sqe)
    {
        return false;
    }

    io_uring_prep_write(
        sqe, desc.m_fd, buf, static_cast<unsigned>(size), static_cast<uint64_t>(offset));
    sqe->rw_flags = FilterSupportedRwFlags(desc, rwFlags);
    CommitSlot(desc, sqe, item);
    return true;
}

bool Batch::AddReadFixed(Descriptor& desc, FixedBuffer buf, size_t size, off_t offset, int rwFlags)
{
    assert(size <= UINT32_MAX);
    BatchItem* item = nullptr;
    auto* sqe = AcquireSlot(desc, &item);
    if (!sqe)
    {
        return false;
    }

    io_uring_prep_read_fixed(sqe, desc.m_fd, buf.data, static_cast<unsigned>(size),
                             static_cast<uint64_t>(offset), buf.index);
    sqe->rw_flags = FilterSupportedRwFlags(desc, rwFlags);
    CommitSlot(desc, sqe, item);
    return true;
}

bool Batch::AddWriteFixed(
    Descriptor& desc, FixedBuffer buf, size_t size, off_t offset, int rwFlags)
{
    assert(size <= UINT32_MAX);
    BatchItem* item = nullptr;
    auto* sqe = AcquireSlot(desc, &item);
    if (!sqe)
    {
        return false;
    }

    io_uring_prep_write_fixed(sqe, desc.m_fd, buf.data, static_cast<unsigned>(size),
                              static_cast<uint64_t>(offset), buf.index);
    sqe->rw_flags = FilterSupportedRwFlags(desc, rwFlags);
    CommitSlot(desc, sqe, item);
    return true;
}

bool Batch::AddFsync(Descriptor& desc, unsigned fsyncFlags)
{
    BatchItem* item = nullptr;
    auto* sqe = AcquireSlot(desc, &item);
    if (!sqe)
    {
        return false;
    }

    io_uring_prep_fsync(sqe, desc.m_fd, fsyncFlags);
    CommitSlot(desc, sqe, item);
    return true;
}

void Batch::Cancel()
{
    if (m_pendingCqes == 0)
    {
        return;
    }

    for (size_t i = 0; i < m_submitted; ++i)
    {
        BatchItem& item = m_items[i];
        if (item.m_pendingCqes == 0 || (item.m_flags & BatchItem::kCancelIssued) != 0)
        {
            continue;
        }

        auto* sqe = m_ring->GetSqe();
        assert(sqe);

        uintptr_t const origData = reinterpret_cast<uintptr_t>(&item) | detail::kBatchTag;
        uintptr_t const cancelData = origData | detail::kBatchCancelTag;

        io_uring_prep_cancel(sqe, reinterpret_cast<void*>(origData), 0);
        io_uring_sqe_set_data(sqe, reinterpret_cast<void*>(cancelData));

        item.m_flags |= BatchItem::kCancelIssued;
        ++item.m_pendingCqes;
        ++m_pendingCqes;
        m_ring->LedgerAccounted("Batch::Cancel", sqe, cancelData);
    }
}

int Batch::CountErrors() const noexcept
{
    int errors = 0;
    for (size_t i = 0; i < m_submitted; ++i)
    {
        if (m_items[i].m_result < 0)
        {
            ++errors;
        }
    }
    return errors;
}

int Batch::Wait()
{
    if (m_pendingCqes > 0)
    {
        // Flush all K queued SQEs in one io_uring_enter() and reap any inline completions.
        // When all K complete synchronously (for example page-cache hits under COOP_TASKRUN),
        // BatchDispatch has already released m_coord and we return with zero context switches.
        //
        m_ring->Poll();
        if (m_pendingCqes > 0)
        {
            CoordinateWith(m_context, &m_coord);
            m_coord.Release(m_context, false);
        }
    }

    assert(m_pendingCqes == 0);
    assert(!m_coord.IsHeld());
    return CountErrors();
}

int Batch::WaitKill()
{
    if (m_pendingCqes == 0)
    {
        (void)coop::detail::KillAwareWaitCancelled(m_context);
        return CountErrors();
    }

    m_ring->Poll();
    if (m_pendingCqes == 0)
    {
        (void)coop::detail::KillAwareWaitCancelled(m_context);
        return CountErrors();
    }

    auto result = CoordinateWithKill(m_context, &m_coord);
    if (result.Killed())
    {
        Cancel();
        m_coord.Flash(m_context);
        assert(m_pendingCqes == 0);
        assert(!m_coord.IsHeld());
        return CountErrors();
    }

    m_coord.Release(m_context, false);
    assert(m_pendingCqes == 0);
    assert(!m_coord.IsHeld());
    return CountErrors();
}

namespace detail
{

void BatchDispatch(struct io_uring_cqe* cqe, uintptr_t data)
{
    auto* item = reinterpret_cast<BatchItem*>(data & ~uintptr_t(0x7));
    assert(item != nullptr);
    Batch* batch = item->m_batch;
    assert(batch != nullptr);

    if ((data & kBatchCancelTag) == 0)
    {
        COOP_PERF_INC(batch->m_context->GetCooperator()->GetPerfCounters(),
                      perf::Counter::IoComplete);
        ++batch->m_context->m_statistics.ioCompletes;
        item->m_result = cqe->res;
    }

    assert(item->m_pendingCqes > 0);
    assert(batch->m_pendingCqes > 0);

    int const pendingBefore = batch->m_pendingCqes;
    int const ringOpsBefore = batch->m_ring->m_pendingOps;

    if (--item->m_pendingCqes == 0)
    {
        --batch->m_ring->m_pendingOps;
    }

    int const pendingAfter = --batch->m_pendingCqes;
    batch->m_ring->LedgerCompleted(
        pendingAfter == 0 ? "Batch::Finalize.final" : "Batch::Finalize.partial",
        data,
        cqe->res,
        pendingBefore,
        pendingAfter,
        ringOpsBefore,
        batch->m_ring->m_pendingOps);

    if (pendingAfter == 0)
    {
        batch->m_coord.Release(batch->m_context, false /* schedule */);
    }
}

} // end namespace detail

} // end namespace io
} // end namespace coop
