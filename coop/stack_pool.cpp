#include <cassert>
#include <cstdlib>
#include <cerrno>

#ifndef NDEBUG
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "stack_pool.h"
#include "context.h"
#include "detail/asan_fiber.h"

namespace coop
{

StackPool::~StackPool()
{
    Drain();
}

size_t StackPool::RoundUpStackSize(size_t stackSize)
{
    if (stackSize <= MIN_STACK_SIZE) return MIN_STACK_SIZE;
    if (stackSize > MAX_POOLED_STACK) return stackSize;

    // Round up to next power of 2
    //
    stackSize--;
    stackSize |= stackSize >> 1;
    stackSize |= stackSize >> 2;
    stackSize |= stackSize >> 4;
    stackSize |= stackSize >> 8;
    stackSize |= stackSize >> 16;
    stackSize |= stackSize >> 32;
    stackSize++;
    return stackSize;
}

void* StackPool::Allocate(size_t stackSize)
{
    if (m_failNextAllocation)
    {
        m_failNextAllocation = false;
        errno = ENOMEM;
        return nullptr;
    }

    if (stackSize > MAX_POOLED_STACK)
    {
        m_misses++;
        return RawAllocate(stackSize);
    }

    int const idx = BucketIndex(stackSize);
    auto& bucket = m_buckets[idx];

    if (bucket.count > 0)
    {
        // Pop the most recently freed segment (LIFO) so steady spawn/exit traffic keeps
        // reusing the hottest stack in cache and TLB.
        //
        bucket.count--;
        uint32_t const top = (bucket.head + bucket.count) & RING_MASK;
        void* ptr = bucket.slots[top];
        m_cachedBytes -= sizeof(Context) + stackSize;
        m_hits++;

        // A recycled segment carries whatever shadow state its last tenant left. Freshly mapped or
        // malloc'd memory arrives clean; memory that never went back to the allocator does not, and
        // the pool exists precisely so that it does not. Hand it over clean.
        //
        COOP_ASAN_UNPOISON(ptr, sizeof(Context) + stackSize);
        return ptr;
    }

    m_misses++;
    return RawAllocate(stackSize);
}

void StackPool::Free(void* ptr, size_t stackSize)
{
    if (stackSize > MAX_POOLED_STACK)
    {
        RawFree(ptr, stackSize);
        return;
    }

    int const idx = BucketIndex(stackSize);
    auto& bucket = m_buckets[idx];
    uint32_t const cap = BucketCap(idx);

    if (bucket.count >= cap)
    {
        // Evict the oldest entry at head (FIFO) so warm recent stacks stay cached while
        // cold excess segments return to the OS or heap.
        //
        void* evict = bucket.slots[bucket.head];
        bucket.head = (bucket.head + 1) & RING_MASK;
        bucket.count--;
        m_cachedBytes -= sizeof(Context) + stackSize;
        RawFree(evict, stackSize);
    }

    uint32_t const tail = (bucket.head + bucket.count) & RING_MASK;
    bucket.slots[tail] = ptr;
    bucket.count++;
    m_cachedBytes += sizeof(Context) + stackSize;
}

void StackPool::Drain()
{
    for (int i = 0; i < NUM_BUCKETS; i++)
    {
        auto& bucket = m_buckets[i];
        size_t const size = BucketSize(i);
        for (uint32_t k = 0; k < bucket.count; k++)
        {
            uint32_t const slot = (bucket.head + k) & RING_MASK;
            RawFree(bucket.slots[slot], size);
        }
        bucket.head = 0;
        bucket.count = 0;
    }
    m_cachedBytes = 0;
}

StackPool::Stats StackPool::GetStats() const
{
    size_t cached = 0;
    for (int i = 0; i < NUM_BUCKETS; i++)
    {
        cached += m_buckets[i].count;
    }
    return Stats{cached, m_cachedBytes, m_hits, m_misses};
}

int StackPool::BucketIndex(size_t stackSize)
{
    // stackSize must be a power of 2 in [MIN_STACK_SIZE, MAX_POOLED_STACK]
    //
    assert(stackSize >= MIN_STACK_SIZE && stackSize <= MAX_POOLED_STACK);
    assert((stackSize & (stackSize - 1)) == 0);
    int bits = __builtin_ctzl(stackSize);
    int idx = bits - 12;  // 12 = log2(4096)
    assert(idx >= 0 && idx < NUM_BUCKETS);
    return idx;
}

size_t StackPool::BucketSize(int index)
{
    return MIN_STACK_SIZE << index;
}

uint32_t StackPool::BucketCap(int index)
{
    assert(index >= 0 && index < NUM_BUCKETS);

    // Caps scale so no bucket holds more than 32 segments or 4MB of idle stack memory
    // per cooperator: 32 for 4KB..128KB, 16 for 256KB, 8 for 512KB, and 4 for 1MB.
    //
    return index <= 5 ? MAX_PER_BUCKET : (MAX_PER_BUCKET >> (index - 5));
}

// ---------------------------------------------------------------------------
// Raw allocation — extracted from the original AllocateContext/FreeContext
// ---------------------------------------------------------------------------

#ifndef NDEBUG

void* StackPool::RawAllocate(size_t stackSize)
{
    assert((stackSize & 127) == 0);

    static const size_t kPageSize = static_cast<size_t>(sysconf(_SC_PAGESIZE));

    // Guard-page offsets must preserve the declared Context alignment.
    //
    if (kPageSize % alignof(Context) != 0)
        return nullptr;

    size_t usable = sizeof(Context) + stackSize;
    size_t usableAligned = (usable + kPageSize - 1) & ~(kPageSize - 1);
    size_t total = kPageSize + usableAligned + kPageSize;

    void* base = mmap(nullptr, total, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) return nullptr;

    mprotect(base, kPageSize, PROT_NONE);
    mprotect(static_cast<uint8_t*>(base) + kPageSize + usableAligned, kPageSize, PROT_NONE);

    return static_cast<uint8_t*>(base) + kPageSize;
}

void StackPool::RawFree(void* ptr, size_t stackSize)
{
    // Clear any leftover fiber shadow state before unmapping so the kernel can recycle the
    // virtual address range cleanly under AddressSanitizer.
    //
    COOP_ASAN_UNPOISON(ptr, sizeof(Context) + stackSize);

    static const size_t kPageSize = static_cast<size_t>(sysconf(_SC_PAGESIZE));

    size_t usable = sizeof(Context) + stackSize;
    size_t usableAligned = (usable + kPageSize - 1) & ~(kPageSize - 1);
    size_t total = kPageSize + usableAligned + kPageSize;

    void* base = static_cast<uint8_t*>(ptr) - kPageSize;
    munmap(base, total);
}

#else

void* StackPool::RawAllocate(size_t stackSize)
{
    assert((stackSize & 127) == 0);
    void* storage = nullptr;
    if (posix_memalign(&storage, alignof(Context), sizeof(Context) + stackSize) != 0)
    {
        return nullptr;
    }
    return storage;
}

void StackPool::RawFree(void* ptr, size_t stackSize)
{
    COOP_ASAN_UNPOISON(ptr, sizeof(Context) + stackSize);
    (void)stackSize;
    free(ptr);
}

#endif

} // end namespace coop
