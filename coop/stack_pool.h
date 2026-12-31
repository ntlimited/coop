#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>

#include "detail/asan_fiber.h"
#include "storage_allocator.h"

namespace coop
{

// Per-cooperator tuning for context stack allocation, pooling retention, and guard pages.
//
// In uninstrumented debug builds, every stack segment is surrounded by PROT_NONE guard pages
// by default so stack overflow traps at the exact offending instruction. In release and
// AddressSanitizer builds, guard pages default off and unguarded segments allocate via aligned
// heap blocks by default so short-lived Cooperator instances never pay 2 MiB THP page-zeroing
// faults. Long-lived server/engine cooperators can opt into 2 MiB-aligned MADV_HUGEPAGE slabs
// (useHugepageSlabs = true) for DTLB locality without per-segment VMA fragmentation.
// Release deployments with variable or deep call chains can opt all stacks (guardPages = true)
// or only large stacks (guardPageMinStackSize > 0) back into PROT_NONE guard pages, and scale
// per-bucket idle retention up or down to match workload concurrency.
//
struct StackPoolConfiguration
{
#if !defined(NDEBUG) && !COOP_HAVE_ASAN
    static constexpr bool kDefaultGuardPages = true;
#else
    static constexpr bool kDefaultGuardPages = false;
#endif

    // Surround allocated stack segments with PROT_NONE guard pages via mmap/mprotect.
    // When guardPageMinStackSize is also non-zero, only stacks >= guardPageMinStackSize
    // receive guard pages while smaller hot stacks remain slab-allocated.
    //
    bool guardPages = kDefaultGuardPages;

    // Minimum stack size (bytes) that receives PROT_NONE guard pages, even when guardPages
    // is false. 0 disables threshold-based guarding; setting e.g. 262144 guards stacks
    // >= 256 KiB in release builds while keeping smaller hot stacks in 2 MiB hugepage slabs.
    //
    size_t guardPageMinStackSize = 0;

    // Power-of-two multiplier shift applied to both the default per-bucket segment cap (32)
    // and byte ceiling (4 MiB). 0 preserves defaults; 1 doubles (64 / 8 MiB); 2 quadruples
    // (128 / 16 MiB). Clamped to 4.
    //
    uint8_t retentionShift = 0;

    // Explicit per-bucket idle retention byte ceiling (before retentionShift). 0 selects
    // the default 4 MiB ceiling. Non-zero scales each bucket's retained segment cap to fit
    // within (maxRetainedBytesPerBucket << retentionShift), bounded by MAX_RING_CAPACITY.
    //
    size_t maxRetainedBytesPerBucket = 0;

    // Sub-allocate unguarded stack segments (up to 256 KiB) out of lazily-mapped 2 MiB-aligned
    // MADV_HUGEPAGE arena slabs. Opt-in (false by default) so short-lived cooperators avoid
    // 2 MiB THP first-touch page-zeroing latency; enable for long-lived server cooperators.
    //
    bool useHugepageSlabs = false;

    // Optional owner for all out-of-line storage, including retention rings, slab
    // descriptors and stack backing. Must outlive the pool. Slabs request 2 MiB size
    // and alignment (the owner controls hugepage policy). Guarded blocks must support
    // mprotect on their outer pages. No system allocator fallback on refusal.
    //
    StorageAllocator const* storage = nullptr;
};

// A size-class allocator for context stack segments, owned by Cooperator (single-threaded, no
// locking required). Caches freed segments to eliminate mmap/munmap or heap syscalls on the
// spawn/exit hot path, and packs unguarded segments up to 256 KiB into 2 MiB-aligned
// MADV_HUGEPAGE arena slabs so steady-state hot stacks share contiguous hugepage TLB entries.
//
// Size classes are powers of 2 from 4KB to 1MB. Requests round up to the next bucket; requests
// larger than 1MB bypass the pool.
//
// Each bucket stores cached pointers in a circular ring rather than overlaying links onto dead
// stack memory: Allocate pops the newest entry (LIFO) to reuse cache- and TLB-warm stack pages,
// while Free evicts the oldest entry (FIFO) when a bucket reaches its capacity cap without
// touching or unpoisoning the freed segment. Burst allocations above a bucket's slab working-set
// budget spill to posix_memalign/free, and drained slabs unmap once their live count reaches
// zero so transient concurrency spikes never pin hugepage arenas indefinitely.
//
struct StackPool
{
    static constexpr size_t SLAB_SIZE = 2 * 1024 * 1024;
    static constexpr size_t MAX_SLAB_STACK_SIZE = 256 * 1024;
    static constexpr size_t MIN_STACK_SIZE = 4096;
    static constexpr size_t MAX_POOLED_STACK = 1048576;

    explicit StackPool(StackPoolConfiguration const& config = {});
    ~StackPool();

    StackPool(StackPool const&) = delete;
    StackPool& operator=(StackPool const&) = delete;

    // Round a requested stack size up to the nearest pool bucket boundary (power of 2,
    // minimum 4KB). Sizes above MAX_POOLED_STACK round up to a 128-byte boundary so segment
    // alignment and initial stack-pointer alignment invariants hold for unpooled allocations.
    //
    static constexpr size_t RoundUpStackSize(size_t stackSize) noexcept
    {
        static_assert(sizeof(unsigned long long) == 8);
        if (stackSize <= MIN_STACK_SIZE) return MIN_STACK_SIZE;
        if (stackSize > MAX_POOLED_STACK)
        {
            return stackSize <= (static_cast<size_t>(-1) - 127)
                ? ((stackSize + 127) & ~size_t{127})
                : stackSize;
        }
        return size_t{1} << (64 - __builtin_clzll(stackSize - 1));
    }

    // Allocate or recycle a stack segment. Callers should pass a size normalized through
    // RoundUpStackSize() so the matching size is handed back to Free(); arbitrary unrounded
    // inputs are normalized defensively.
    //
    void* Allocate(size_t stackSize)
    {
        stackSize = RoundUpStackSize(stackSize);
#if !COOP_HAVE_ASAN && !defined(COOP_ASAN_CONFIGURED)
        if (!m_failNextAllocation && stackSize <= MAX_POOLED_STACK) [[likely]]
        {
            int const idx = BucketIndex(stackSize);
            auto& bucket = m_buckets[idx];
            if (bucket.count > 0) [[likely]]
            {
                uint32_t const count = --bucket.count;
                uint32_t const top = (bucket.head + count) & bucket.mask;
                void* const ptr = (bucket.mask == DEFAULT_RING_MASK)
                    ? bucket.inlineSlots[top]
                    : bucket.slots[top];
                m_hits++;
                return ptr;
            }
        }
#endif
        return AllocateSlow(stackSize);
    }

    void Free(void* ptr, size_t stackSize)
    {
        stackSize = RoundUpStackSize(stackSize);
        if (stackSize <= MAX_POOLED_STACK) [[likely]]
        {
            int const idx = BucketIndex(stackSize);
            auto& bucket = m_buckets[idx];
            if (bucket.count < bucket.cap) [[likely]]
            {
                uint32_t const tail = (bucket.head + bucket.count) & bucket.mask;
                if (bucket.mask == DEFAULT_RING_MASK) [[likely]]
                {
                    bucket.inlineSlots[tail] = ptr;
                }
                else
                {
                    bucket.slots[tail] = ptr;
                }
                bucket.count++;
                return;
            }
        }
        FreeSlow(ptr, stackSize);
    }

    void Drain();

    struct Stats
    {
        size_t cached = 0;
        size_t totalBytes = 0;
        size_t hits = 0;
        size_t misses = 0;
        size_t activeSlabs = 0;
        size_t liveSlabSegments = 0;
    };

    Stats GetStats() const;

    bool UsesGuardPages(size_t stackSize) const;
    uint32_t GetBucketCap(size_t stackSize) const;
    void const* FindSlabBase(void const* ptr) const;
    bool IsSlabBacked(void const* ptr) const { return FindSlabBase(ptr) != nullptr; }

    // Owner-thread fault injection, configured before allocation begins.
    //
    void FailNextAllocationForTesting() { m_failNextAllocation = true; }

  private:
    static constexpr int NUM_BUCKETS = 9;              // 4KB .. 1MB
    static constexpr uint32_t DEFAULT_MAX_PER_BUCKET = 32;
    static constexpr uint32_t DEFAULT_RING_MASK = DEFAULT_MAX_PER_BUCKET - 1;
    static constexpr uint32_t MAX_RING_CAPACITY = 512;
    static constexpr size_t DEFAULT_MAX_BYTES_PER_BUCKET = 4 * 1024 * 1024;
    static constexpr uint32_t INLINE_SLAB_CAPACITY = 8;

    static_assert((DEFAULT_MAX_PER_BUCKET & DEFAULT_RING_MASK) == 0);
    static_assert((MIN_STACK_SIZE << (NUM_BUCKETS - 1)) == MAX_POOLED_STACK);

    // Circular ring of count cached segments starting at head (oldest) and ending at
    // (head + count - 1) & mask (newest). Default retention caps (<= 32) use inlineSlots
    // without heap allocation; larger configured caps allocate a power-of-two slots array.
    //
    struct Bucket
    {
        void* inlineSlots[DEFAULT_MAX_PER_BUCKET]{};
        void** slots = nullptr;
        uint32_t mask = DEFAULT_RING_MASK;
        uint32_t cap = 0;
        uint32_t head = 0;
        uint32_t count = 0;
        uint32_t liveSlabSegments = 0;
    };

    // Out-of-line descriptor for a 2 MiB-aligned MADV_HUGEPAGE arena slab so metadata never
    // pollutes or misaligns the hugepage itself. liveCount tracks segments carved from this
    // slab that have not yet been evicted or drained; when liveCount drops to zero, the slab
    // is unmapped back to the OS immediately.
    //
    struct Slab
    {
        uint8_t* base = nullptr;
        uint32_t bumpOffset = 0;
        uint32_t liveCount = 0;
    };

    StackPoolConfiguration m_config;
    Bucket m_buckets[NUM_BUCKETS];

    Slab m_inlineSlabs[INLINE_SLAB_CAPACITY]{};
    Slab* m_slabs = nullptr;
    uint32_t m_slabCount = 0;
    uint32_t m_slabCapacity = INLINE_SLAB_CAPACITY;

    bool m_failNextAllocation = false;

    size_t m_hits = 0;
    size_t m_misses = 0;
    size_t m_liveSlabSegments = 0;

    static constexpr int BucketIndex(size_t stackSize) noexcept
    {
        assert(stackSize >= MIN_STACK_SIZE && stackSize <= MAX_POOLED_STACK);
        assert((stackSize & (stackSize - 1)) == 0);
        int const idx = __builtin_ctzll(stackSize) - 12;
        assert(idx >= 0 && idx < NUM_BUCKETS);
        return idx;
    }

    static constexpr size_t BucketSize(int index) noexcept
    {
        return MIN_STACK_SIZE << index;
    }

    void* AllocateSlow(size_t stackSize);
    void FreeSlow(void* ptr, size_t stackSize);
    uint32_t ComputeBucketCap(int index) const;

    bool EnsureSlabSlot();
    uint8_t* MapHugeSlab();
    void FreeSlab(void* base);
    void* AllocateFromSlab(int bucketIdx, size_t stackSize);
    bool FreeToSlab(void* ptr, int bucketIdx);

    void* AllocateGuarded(size_t stackSize);
    void FreeGuarded(void* ptr, size_t stackSize);

    void* RawAllocate(int bucketIdx, size_t stackSize);
    void RawFree(void* ptr, int bucketIdx, size_t stackSize);
};

} // end namespace coop
