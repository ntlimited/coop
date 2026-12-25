#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace coop
{
namespace work
{
namespace detail
{

// Bounded single-owner / multi-thief work-stealing deque (Chase-Lev, with the Le, Pop, Cohen &
// Nardelli 2013 memory ordering for weak memory models -- correct on aarch64, not just x86 TSO).
//
// The owner pushes and pops its own end (the bottom): LIFO, so recently-shed work is cache-hot and
// the owner's path is uncontended in the common case. Thieves steal the far end (the top): FIFO, so
// they take the oldest task (likely the largest remaining unit of work). Exactly one consumer ever
// receives a given item -- the last-element race between the owner's pop and a thief's steal is
// resolved by a CAS on the top index that only one side can win.
//
// Bounded (no growth): PushBottom returns false when full. Callers handle overflow out of band
// (run the task inline, or push to a shared injector) rather than the deque reallocating. T must be
// trivially copyable -- a task pointer.
//
template<typename T, size_t CAP = 256>
class Deque
{
    static_assert((CAP & (CAP - 1)) == 0, "CAP must be a power of two");
    static_assert(std::is_trivially_copyable_v<T>, "T must be trivially copyable");
    static constexpr int64_t kMask = (int64_t)CAP - 1;

  public:
    Deque() : m_top(0), m_bottom(0) {}
    Deque(const Deque&) = delete;
    Deque& operator=(const Deque&) = delete;

    // Owner only. Append to the bottom. Returns false if the deque is full.
    //
    bool PushBottom(T v)
    {
        const int64_t b = m_bottom.load(std::memory_order_relaxed);
        const int64_t t = m_top.load(std::memory_order_acquire);
        if (b - t >= (int64_t)CAP)
        {
            return false;                                       // full
        }
        m_buf[b & kMask].store(v, std::memory_order_relaxed);
        m_bottom.store(b + 1, std::memory_order_release);       // publish the slot before bottom
        return true;
    }

    // Owner only. Take from the bottom (LIFO). Returns false if empty or if the last element was
    // stolen out from under us in the race.
    //
    bool PopBottom(T& out)
    {
        const int64_t b = m_bottom.load(std::memory_order_relaxed) - 1;
        m_bottom.store(b, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);    // order bottom store vs top load
        int64_t t = m_top.load(std::memory_order_relaxed);

        if (t > b)
        {
            m_bottom.store(b + 1, std::memory_order_relaxed);   // empty: restore
            return false;
        }

        T v = m_buf[b & kMask].load(std::memory_order_relaxed);
        if (t == b)
        {
            // Last element: a thief may be reading the same slot. Whoever wins the CAS on top
            // takes it.
            //
            const bool won = m_top.compare_exchange_strong(
                t, t + 1, std::memory_order_seq_cst, std::memory_order_relaxed);
            m_bottom.store(b + 1, std::memory_order_relaxed);
            if (!won)
            {
                return false;                                   // a thief took it
            }
        }
        out = v;
        return true;
    }

    // Any thief. Take from the top (FIFO). Returns false on empty or on losing the steal race; the
    // caller simply tries another victim -- the item is not lost, another consumer has it.
    //
    bool Steal(T& out)
    {
        int64_t t = m_top.load(std::memory_order_acquire);
        std::atomic_thread_fence(std::memory_order_seq_cst);    // order top load vs bottom load
        const int64_t b = m_bottom.load(std::memory_order_acquire);
        if (t >= b)
        {
            return false;                                       // empty
        }
        T v = m_buf[t & kMask].load(std::memory_order_relaxed);
        if (!m_top.compare_exchange_strong(
                t, t + 1, std::memory_order_seq_cst, std::memory_order_relaxed))
        {
            return false;                                       // lost the race
        }
        out = v;
        return true;
    }

    // Batch claim from the top (FIFO) under a monotonic-bottom discipline (owner pushes via
    // PushBottom and drains oldest-first via Steal/StealBatch without calling PopBottom, as in
    // Grid). Amortizes the seq_cst fence and locked m_top CAS across up to maxBatch items. When
    // takeHalf is true, claims at most ceil(avail / 2) items so remaining work stays available for
    // sibling thieves; when false, claims up to avail items.
    //
    // Slots are copied into out[0..claim-1] before advancing m_top: once the CAS publishes
    // t + claim, a concurrent PushBottom on the owner can wrap around and reuse those ring slots.
    // Returns 0 if empty or if another consumer won the m_top CAS race.
    //
    size_t StealBatch(T* out, size_t maxBatch, bool takeHalf = true)
    {
        if (maxBatch == 0)
        {
            return 0;
        }
        int64_t t = m_top.load(std::memory_order_acquire);
        std::atomic_thread_fence(std::memory_order_seq_cst);    // order top load vs bottom load
        const int64_t b = m_bottom.load(std::memory_order_acquire);
        if (t >= b)
        {
            return 0;                                           // empty
        }
        const size_t avail = static_cast<size_t>(b - t);
        if (avail > CAP) [[unlikely]]
        {
            // m_top advanced and PushBottom wrapped while preempted between the two loads; the
            // CAS against stale t cannot succeed.
            //
            return 0;
        }
        const size_t limit = takeHalf ? std::max<size_t>(1, (avail + 1) / 2) : avail;
        const size_t claim = std::min(maxBatch, limit);
        for (size_t i = 0; i < claim; ++i)
        {
            out[i] = m_buf[(t + static_cast<int64_t>(i)) & kMask].load(std::memory_order_relaxed);
        }
        if (!m_top.compare_exchange_strong(
                t, t + static_cast<int64_t>(claim),
                std::memory_order_seq_cst, std::memory_order_relaxed))
        {
            return 0;                                           // lost the race
        }
        return claim;
    }

    // Fast fence-free emptiness check so shard scans do not execute Steal's seq_cst barrier on
    // idle victims. Acquire on bottom pairs with PushBottom's release fence and orders the
    // subsequent top load on weak memory models so a drained deque cannot combine an older bottom
    // with a newer top. On the owner thread bottom is exact and top only grows, so false proves
    // the deque is empty; on a thief thread a concurrent push not yet visible here is picked up on
    // a subsequent scan.
    //
    bool MayHaveWork() const
    {
        const int64_t b = m_bottom.load(std::memory_order_acquire);
        const int64_t t = m_top.load(std::memory_order_relaxed);
        return b > t;
    }

    // Owner's approximate view of the size. Exact when no steal is in flight; for idle/steal
    // heuristics only, never for correctness.
    //
    int64_t SizeApprox() const
    {
        const int64_t b = m_bottom.load(std::memory_order_relaxed);
        const int64_t t = m_top.load(std::memory_order_relaxed);
        const int64_t n = b - t;
        return n < 0 ? 0 : n;
    }

    bool IsEmptyApprox() const { return SizeApprox() == 0; }

  private:
    // top and bottom on separate cache lines so the owner's bottom writes do not false-share with
    // the thieves' top CAS.
    //
    alignas(64) std::atomic<int64_t> m_top;
    alignas(64) std::atomic<int64_t> m_bottom;
    alignas(64) std::atomic<T>       m_buf[CAP];
};

} // end namespace detail
} // end namespace work
} // end namespace coop
