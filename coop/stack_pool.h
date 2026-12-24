#pragma once

#include <cstddef>
#include <cstdint>

namespace coop
{

// A size-class allocator for context stack segments, owned by Cooperator (single-threaded, no
// locking required). Caches freed segments to eliminate mmap/munmap (debug) or
// posix_memalign/free (release) syscalls on the spawn/exit hot path.
//
// Size classes are powers of 2 from 4KB to 1MB, covering both the 16KB/64KB runtime defaults
// and larger consumer-configured default stacks (such as 256KB or 512KB). Requests round up to
// the next bucket; requests larger than 1MB bypass the pool.
//
// Each bucket stores cached pointers in an inline circular ring rather than overlaying links
// onto dead stack memory: Allocate pops the newest entry (LIFO) to reuse cache- and TLB-warm
// stack pages, while Free evicts the oldest entry (FIFO) when a bucket reaches its capacity cap
// without touching or unpoisoning the freed segment.
//
struct StackPool
{
    ~StackPool();

    void* Allocate(size_t stackSize);
    void Free(void* ptr, size_t stackSize);
    void Drain();

    // Round a requested stack size up to the nearest pool bucket boundary (power of 2,
    // minimum 4KB). Sizes above MAX_POOLED_STACK are returned unchanged.
    //
    static size_t RoundUpStackSize(size_t stackSize);

    struct Stats
    {
        size_t cached;
        size_t totalBytes;
        size_t hits;
        size_t misses;
    };

    Stats GetStats() const;

    // Owner-thread fault injection, configured before allocation begins.
    void FailNextAllocationForTesting() { m_failNextAllocation = true; }

  private:
    static constexpr int NUM_BUCKETS = 9;              // 4KB .. 1MB
    static constexpr uint32_t MAX_PER_BUCKET = 32;
    static constexpr uint32_t RING_MASK = MAX_PER_BUCKET - 1;
    static constexpr size_t MIN_STACK_SIZE = 4096;
    static constexpr size_t MAX_POOLED_STACK = 1048576;

    static_assert((MAX_PER_BUCKET & RING_MASK) == 0);
    static_assert((MIN_STACK_SIZE << (NUM_BUCKETS - 1)) == MAX_POOLED_STACK);

    // Circular ring of count cached segments starting at head (oldest) and ending at
    // (head + count - 1) & RING_MASK (newest).
    //
    struct Bucket
    {
        void* slots[MAX_PER_BUCKET]{};
        uint32_t head = 0;
        uint32_t count = 0;
    };

    Bucket m_buckets[NUM_BUCKETS];

    bool m_failNextAllocation = false;

    size_t m_hits = 0;
    size_t m_misses = 0;
    size_t m_cachedBytes = 0;

    static int BucketIndex(size_t stackSize);
    static size_t BucketSize(int index);
    static uint32_t BucketCap(int index);

    // Underlying alloc/free — mmap+guard pages (debug) or posix_memalign (release)
    //
    static void* RawAllocate(size_t stackSize);
    static void RawFree(void* ptr, size_t stackSize);
};

} // end namespace coop
