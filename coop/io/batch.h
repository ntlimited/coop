#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <sys/types.h>

#include "coop/coordinator.h"
#include "coop/io/fixed_buffer.h"
#include "coop/io/rw_flags.h"

struct io_uring_cqe;
struct io_uring_sqe;

namespace coop
{

struct Context;

namespace io
{

struct Batch;
struct Descriptor;
struct Uring;

namespace detail
{

// Tagged userdata encoding for BatchItem CQEs in Handle::Callback.
//
// Low 3 bits of io_uring CQE user_data across coop::io:
//   0b000 : data == 0 -> MSG_RING doorbell; data != 0 -> Handle* primary CQE
//   0b001 : Handle* secondary CQE (linked timeout or cancel ack)
//   0b010 : ArmedHandle* primary CQE
//   0b011 : ArmedHandle* cancel ack
//   0b100 : ptr == 0 -> kTimerTag (0x4); ptr != 0 -> BatchItem* primary CQE
//   0b101 : ptr == 0 -> kTimerAckTag (0x5); ptr != 0 -> BatchItem* cancel ack
//   0b110 : ArmedAccept* primary CQE
//   0b111 : ArmedAccept* cancel ack
//
inline constexpr uintptr_t kBatchTag       = 0x4;
inline constexpr uintptr_t kBatchCancelTag = 0x1;

void BatchDispatch(struct io_uring_cqe* cqe, uintptr_t data);

} // end namespace detail

// Per-operation state slot owned by a caller-provided array or StaticBatch<MaxOps>.
//
// Each submitted SQE carries `reinterpret_cast<uintptr_t>(&item) | detail::kBatchTag` as its
// userdata, allowing CQE dispatch to record the slot's result in O(1) and decrement the owning
// Batch's pending CQE countdown without per-operation Coordinators or descriptor-list splices.
// Kept at 16 bytes so a 64-way scatter batch occupies only 1 KiB of a 16 KiB fiber stack.
//
struct alignas(8) BatchItem
{
    static constexpr uint16_t kCancelIssued = 0x1;

    Batch*   m_batch{nullptr};
    int32_t  m_result{0};
    uint16_t m_pendingCqes{0};
    uint16_t m_flags{0};
};

static_assert(alignof(BatchItem) >= 8,
              "BatchItem must be 8-byte aligned so low 3 userdata bits are free for tags");
static_assert(sizeof(BatchItem) == 16,
              "BatchItem stays 16 bytes to keep StaticBatch stack footprint compact");

// Single-suspension multi-SQE scatter I/O group.
//
// Issuing K independent positional reads or writes from one Context via K individual io::Handle
// instances requires K Coordinators, K intrusive descriptor-list Push/Pop splices, and K Wait()
// calls. Batch collapses all K operations onto a single stack-resident Coordinator and a single
// Uring::Poll() submission:
//   - All K SQEs enter the kernel in one io_uring_enter() call.
//   - If all K complete inline during Poll(), Wait() returns with zero context switches.
//   - Otherwise the calling Context suspends at most once until the last CQE drains.
//
// Lifetime and cancellation mirror io::Handle's sacred teardown guarantee: neither WaitKill()
// nor ~Batch() ever returns while kernel DMA into caller buffers remains in flight. On kill,
// deadline expiry, or scope exit with pending CQEs, Cancel() issues IORING_OP_ASYNC_CANCEL for
// every uncompleted slot and Flash() drains all primary and cancel-ack CQEs unconditionally.
//
struct Batch
{
    Batch(Batch const&) = delete;
    Batch& operator=(Batch const&) = delete;
    Batch(Batch&&) = delete;
    Batch& operator=(Batch&&) = delete;

    Batch(Context* ctx, BatchItem* items, size_t capacity, Uring* ring = nullptr);
    Batch(BatchItem* items, size_t capacity);
    ~Batch();

    // Queue positional or stream operations into the submission ring. Returns true when queued
    // into slot `Count() - 1`, or false if batch capacity or the submission ring is exhausted.
    //
    bool AddRead(Descriptor& desc, void* buf, size_t size, off_t offset = 0, int rwFlags = 0);
    bool AddWrite(Descriptor& desc, void const* buf, size_t size, off_t offset = 0,
                  int rwFlags = 0);
    bool AddReadFixed(Descriptor& desc, FixedBuffer buf, size_t size, off_t offset = 0,
                      int rwFlags = 0);
    bool AddWriteFixed(Descriptor& desc, FixedBuffer buf, size_t size, off_t offset = 0,
                       int rwFlags = 0);
    bool AddFsync(Descriptor& desc, unsigned fsyncFlags = 0);

    // Flush all queued SQEs and block unconditionally until every CQE drains. Not kill-aware,
    // making it safe for post-kill cleanup and flush paths. Returns the number of items whose
    // CQE result was negative (0 when every operation succeeded).
    //
    int Wait();

    // Kill-aware sibling of Wait(). On kill or expired context deadline while CQEs remain in
    // flight, cancels every pending slot and drains all primary and cancel-ack CQEs before
    // returning the count of items with negative results (including -ECANCELED slots). Slots
    // whose completion beat cancellation retain their transferred byte counts in Result(i).
    //
    int WaitKill();

    // Issue IORING_OP_ASYNC_CANCEL for every slot that still has an in-flight primary CQE and
    // has not yet been cancelled. Safe to call repeatedly; no-op when m_pendingCqes == 0.
    //
    void Cancel();

    // Reset submission count to zero so the same stack-allocated Batch / StaticBatch can be
    // reused across consecutive waves. All CQEs from the prior wave must already be drained.
    //
    void Reset()
    {
        assert(m_pendingCqes == 0 && "Batch::Reset requires all prior CQEs to be drained");
        assert(!m_coord.IsHeld());
        m_submitted = 0;
    }

    // Per-slot CQE result (byte count or negative errno). Valid once all CQEs have drained.
    //
    int Result(size_t index) const
    {
        assert(m_pendingCqes == 0);
        assert(index < m_submitted);
        return m_items[index].m_result;
    }

    size_t Count() const { return m_submitted; }
    size_t Capacity() const { return m_capacity; }
    bool Empty() const { return m_submitted == 0; }
    bool Full() const { return m_submitted == m_capacity; }
    int PendingCqes() const { return m_pendingCqes; }

private:
    friend void detail::BatchDispatch(struct io_uring_cqe* cqe, uintptr_t data);

    struct io_uring_sqe* AcquireSlot(Descriptor& desc, BatchItem** outItem);
    void CommitSlot(Descriptor& desc, struct io_uring_sqe* sqe, BatchItem* item);
    int CountErrors() const noexcept;

    Context*    m_context;
    Uring*      m_ring;
    BatchItem*  m_items;
    size_t      m_capacity;
    size_t      m_submitted{0};
    int         m_pendingCqes{0};
    Coordinator m_coord;
};

namespace detail
{

// Base-from-member storage so m_storage is constructed before Batch and outlives ~Batch()'s
// CQE drain on scope exit.
//
template<size_t MaxOps>
struct StaticBatchStorage
{
    BatchItem m_storage[MaxOps];
};

} // end namespace detail

// Zero-heap-allocation stack convenience owning MaxOps inline BatchItem slots.
//
template<size_t MaxOps>
struct StaticBatch final : private detail::StaticBatchStorage<MaxOps>, public Batch
{
    static_assert(MaxOps > 0, "StaticBatch capacity must be greater than zero");

    StaticBatch()
    : detail::StaticBatchStorage<MaxOps>{}
    , Batch(this->m_storage, MaxOps)
    {
    }

    explicit StaticBatch(Context* ctx, Uring* ring = nullptr)
    : detail::StaticBatchStorage<MaxOps>{}
    , Batch(ctx, this->m_storage, MaxOps, ring)
    {
    }
};

} // end namespace io
} // end namespace coop
