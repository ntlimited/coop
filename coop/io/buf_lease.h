#pragma once

#include <cstdint>
#include <string_view>

namespace coop
{

namespace io
{

struct BufferRing;

// BufLease: a move-only zero-copy RAII lease over a received slice in a BufferRing slot.
//
// Why this exists
// ---------------
//
// ArmedHandle::Next(Chunk*) recycles the previous chunk's buffer on the following Next() call.
// That single-slot retention is ideal for lockstep consume-then-advance loops, but parsers,
// coalescers, and zero-copy forwarding pipelines often need to hold one or more received slices
// across subsequent Next() calls (or attach buffer release directly to a downstream send Handle's
// CQE completion via SetSyncCqe).
//
// BufLease owns one reference count on `m_bid` inside `m_ring`. Under classic provided-buffer
// mode, dropping the lease returns `m_bid` to the ring immediately. Under Linux 6.12+ incremental
// consumption (IOU_PBUF_RING_INC), multiple BufLeases may reference disjoint byte slices within
// the same `m_bid`, and `m_ring` returns `m_bid` to the kernel only once every userspace lease on
// `m_bid` has released AND the kernel has retired the buffer (IORING_CQE_F_BUF_MORE == 0).
//
struct BufLease
{
    BufLease() noexcept = default;

    BufLease(BufferRing* ring, char* data, uint32_t len, int32_t bid) noexcept
    : m_ring(ring)
    , m_data(data)
    , m_len(len)
    , m_bid(bid)
    {
    }

    BufLease(BufLease const&) = delete;
    BufLease& operator=(BufLease const&) = delete;

    BufLease(BufLease&& other) noexcept
    : m_ring(other.m_ring)
    , m_data(other.m_data)
    , m_len(other.m_len)
    , m_bid(other.m_bid)
    {
        other.Disarm();
    }

    BufLease& operator=(BufLease&& other) noexcept
    {
        if (this != &other)
        {
            Reset();
            m_ring = other.m_ring;
            m_data = other.m_data;
            m_len = other.m_len;
            m_bid = other.m_bid;
            other.Disarm();
        }
        return *this;
    }

    ~BufLease()
    {
        Reset();
    }

    explicit operator bool() const noexcept { return m_ring != nullptr && m_bid >= 0; }
    bool Valid() const noexcept { return static_cast<bool>(*this); }

    char* Data() noexcept { return m_data; }
    char const* Data() const noexcept { return m_data; }
    uint32_t Size() const noexcept { return m_len; }
    uint32_t Length() const noexcept { return m_len; }
    int32_t Bid() const noexcept { return m_bid; }
    BufferRing* Ring() const noexcept { return m_ring; }

    std::string_view View() const noexcept
    {
        return m_data ? std::string_view(m_data, m_len) : std::string_view{};
    }

    // Release this lease's slice reference and publish any freed slot to the kernel ring.
    //
    void Reset() noexcept
    {
        if (m_ring && m_bid >= 0)
        {
            ResetSlow();
        }
        else
        {
            Disarm();
        }
    }

    // Release this lease's slice reference without advancing the shared ring tail, allowing a
    // batch of leases to recycle with a single trailing ring->Publish(). Returns true if this
    // release queued a slot onto the ring that now awaits Publish().
    //
    bool ReleaseWithoutPublish() noexcept
    {
        if (m_ring && m_bid >= 0)
        {
            return ReleaseWithoutPublishSlow();
        }
        Disarm();
        return false;
    }

    bool ReleaseBatch() noexcept { return ReleaseWithoutPublish(); }

    // Relinquish RAII tracking without releasing the underlying BufferRing reference.
    //
    void Disarm() noexcept
    {
        m_ring = nullptr;
        m_data = nullptr;
        m_len = 0;
        m_bid = -1;
    }

    // Callback adapter for io::Handle::SetSyncCqe(&BufLease::SyncCqeRelease, &lease): recycles
    // the leased buffer inside the CQE completion hook once a downstream operation finishes.
    //
    static void SyncCqeRelease(void* raw) noexcept
    {
        static_cast<BufLease*>(raw)->Reset();
    }

private:
    void ResetSlow() noexcept;
    bool ReleaseWithoutPublishSlow() noexcept;

    BufferRing* m_ring{nullptr};
    char*       m_data{nullptr};
    uint32_t    m_len{0};
    int32_t     m_bid{-1};
};

static_assert(sizeof(BufLease) <= 24, "BufLease must remain a compact 24-byte token");

} // end namespace io
} // end namespace coop
