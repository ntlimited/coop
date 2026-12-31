#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

#include "stack_pool.h"
#include "context.h"
#include "detail/asan_fiber.h"

namespace coop
{

namespace
{

template<typename T>
void FreeArray(StorageAllocator const* storage, T* ptr, size_t count)
{
    if (storage)
        storage->Deallocate(ptr, count * sizeof(T), alignof(T));
    else
        std::free(ptr);
}

size_t SystemPageSize()
{
    static size_t const kPageSize = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    return kPageSize;
}

uint32_t RoundUpPowerOfTwoU32(uint32_t v)
{
    if (v <= 1) return 1;
    v--;
    v |= v >> 1;
    v |= v >> 2;
    v |= v >> 4;
    v |= v >> 8;
    v |= v >> 16;
    return v + 1;
}

} // end anonymous namespace

StackPool::StackPool(StackPoolConfiguration const& config)
: m_config(config)
, m_slabs(m_inlineSlabs)
{
    for (int i = 0; i < NUM_BUCKETS; i++)
    {
        auto& bucket = m_buckets[i];
        uint32_t const cap = ComputeBucketCap(i);
        if (cap <= DEFAULT_MAX_PER_BUCKET)
        {
            bucket.slots = bucket.inlineSlots;
            bucket.mask = DEFAULT_RING_MASK;
            bucket.cap = cap;
        }
        else
        {
            uint32_t const ringSize = RoundUpPowerOfTwoU32(cap);
            // Only occupied slots are read. On refusal retain the smaller inline ring.
            auto** dynamicSlots = static_cast<void**>(config.storage
                ? config.storage->Allocate(ringSize * sizeof(void*), alignof(void*))
                : std::calloc(ringSize, sizeof(void*)));
            if (dynamicSlots)
            {
                bucket.slots = dynamicSlots;
                bucket.mask = ringSize - 1;
                bucket.cap = cap;
            }
            else
            {
                bucket.slots = bucket.inlineSlots;
                bucket.mask = DEFAULT_RING_MASK;
                bucket.cap = DEFAULT_MAX_PER_BUCKET;
            }
        }
    }
}

StackPool::~StackPool()
{
    Drain();

    for (uint32_t i = 0; i < m_slabCount; i++)
    {
        FreeSlab(m_slabs[i].base);
    }
    m_slabCount = 0;
    m_liveSlabSegments = 0;

    if (m_slabs != m_inlineSlabs)
    {
        FreeArray(m_config.storage, m_slabs, m_slabCapacity);
        m_slabs = m_inlineSlabs;
    }

    for (int i = 0; i < NUM_BUCKETS; i++)
    {
        if (m_buckets[i].slots != m_buckets[i].inlineSlots)
        {
            FreeArray(m_config.storage, m_buckets[i].slots, m_buckets[i].mask + 1);
            m_buckets[i].slots = m_buckets[i].inlineSlots;
        }
    }
}

void* StackPool::AllocateSlow(size_t stackSize)
{
    stackSize = RoundUpStackSize(stackSize);
    if (m_failNextAllocation)
    {
        m_failNextAllocation = false;
        errno = ENOMEM;
        return nullptr;
    }

    if (stackSize > MAX_POOLED_STACK)
    {
        m_misses++;
        return RawAllocate(-1, stackSize);
    }

    int const idx = BucketIndex(stackSize);
    auto& bucket = m_buckets[idx];

    if (bucket.count > 0)
    {
        // Pop the most recently freed segment (LIFO) so steady spawn/exit traffic keeps
        // reusing the hottest stack in cache and TLB.
        //
        bucket.count--;
        uint32_t const top = (bucket.head + bucket.count) & bucket.mask;
        void* ptr = bucket.slots[top];
        m_hits++;

        // A recycled segment carries whatever shadow state its last tenant left. Freshly mapped or
        // malloc'd memory arrives clean; memory that never went back to the allocator does not, and
        // the pool exists precisely so that it does not. Hand it over clean.
        //
        COOP_ASAN_UNPOISON(ptr, sizeof(Context) + stackSize);
        return ptr;
    }

    m_misses++;
    return RawAllocate(idx, stackSize);
}

void StackPool::FreeSlow(void* ptr, size_t stackSize)
{
    stackSize = RoundUpStackSize(stackSize);
    if (stackSize > MAX_POOLED_STACK)
    {
        RawFree(ptr, -1, stackSize);
        return;
    }

    int const idx = BucketIndex(stackSize);
    auto& bucket = m_buckets[idx];

    if (bucket.cap == 0)
    {
        RawFree(ptr, idx, stackSize);
        return;
    }

    if (bucket.count >= bucket.cap)
    {
        // Evict the oldest entry at head (FIFO) so warm recent stacks stay cached while
        // cold excess segments return to the OS or heap.
        //
        void* evict = bucket.slots[bucket.head];
        bucket.head = (bucket.head + 1) & bucket.mask;
        bucket.count--;
        RawFree(evict, idx, stackSize);
    }

    uint32_t const tail = (bucket.head + bucket.count) & bucket.mask;
    bucket.slots[tail] = ptr;
    bucket.count++;
}

void StackPool::Drain()
{
    for (int i = 0; i < NUM_BUCKETS; i++)
    {
        auto& bucket = m_buckets[i];
        size_t const size = BucketSize(i);
        for (uint32_t k = 0; k < bucket.count; k++)
        {
            uint32_t const slot = (bucket.head + k) & bucket.mask;
            RawFree(bucket.slots[slot], i, size);
        }
        bucket.head = 0;
        bucket.count = 0;
    }
}

StackPool::Stats StackPool::GetStats() const
{
    size_t cached = 0;
    size_t totalBytes = 0;
    for (int i = 0; i < NUM_BUCKETS; i++)
    {
        size_t const count = m_buckets[i].count;
        cached += count;
        totalBytes += count * (sizeof(Context) + BucketSize(i));
    }
    return Stats{cached, totalBytes, m_hits, m_misses, m_slabCount, m_liveSlabSegments};
}

bool StackPool::UsesGuardPages(size_t stackSize) const
{
    if (m_config.guardPages)
    {
        return stackSize >= m_config.guardPageMinStackSize;
    }
    return m_config.guardPageMinStackSize != 0 && stackSize >= m_config.guardPageMinStackSize;
}

uint32_t StackPool::GetBucketCap(size_t stackSize) const
{
    size_t const rounded = RoundUpStackSize(stackSize);
    if (rounded > MAX_POOLED_STACK)
    {
        return 0;
    }
    return m_buckets[BucketIndex(rounded)].cap;
}

void const* StackPool::FindSlabBase(void const* ptr) const
{
    uintptr_t const addr = reinterpret_cast<uintptr_t>(ptr);
    for (uint32_t i = 0; i < m_slabCount; i++)
    {
        uintptr_t const base = reinterpret_cast<uintptr_t>(m_slabs[i].base);
        if (addr - base < SLAB_SIZE)
        {
            return m_slabs[i].base;
        }
    }
    return nullptr;
}

uint32_t StackPool::ComputeBucketCap(int index) const
{
    assert(index >= 0 && index < NUM_BUCKETS);

    // Default caps hold at most 32 segments or 4 MiB of idle stack memory per bucket:
    // 32 for 4KB..128KB, 16 for 256KB, 8 for 512KB, and 4 for 1MB. Optional configuration
    // scales both the byte ceiling and segment ceiling smoothly within MAX_RING_CAPACITY.
    //
    uint32_t const shift = m_config.retentionShift > 4 ? 4 : m_config.retentionShift;
    size_t const baseBytes = m_config.maxRetainedBytesPerBucket != 0
        ? m_config.maxRetainedBytesPerBucket
        : DEFAULT_MAX_BYTES_PER_BUCKET;
    size_t const byteBudget = baseBytes << shift;

    size_t segLimit = static_cast<size_t>(DEFAULT_MAX_PER_BUCKET) << shift;
    if (byteBudget > (DEFAULT_MAX_BYTES_PER_BUCKET << shift))
    {
        size_t const ratio = byteBudget / DEFAULT_MAX_BYTES_PER_BUCKET;
        size_t const scaled = static_cast<size_t>(DEFAULT_MAX_PER_BUCKET) * ratio;
        if (scaled > segLimit)
        {
            segLimit = scaled;
        }
    }
    if (segLimit > MAX_RING_CAPACITY)
    {
        segLimit = MAX_RING_CAPACITY;
    }

    size_t const byBytes = byteBudget / BucketSize(index);
    size_t const cap = byBytes < segLimit ? byBytes : segLimit;
    return static_cast<uint32_t>(cap);
}

// ---------------------------------------------------------------------------
// 2 MiB hugepage arena slabs, guard-page mappings, and heap overflow fallback
// ---------------------------------------------------------------------------

bool StackPool::EnsureSlabSlot()
{
    if (m_slabCount < m_slabCapacity)
    {
        return true;
    }

    uint32_t const nextCap = m_slabCapacity * 2;
    auto* next = static_cast<Slab*>(m_config.storage
        ? m_config.storage->Allocate(nextCap * sizeof(Slab), alignof(Slab))
        : std::malloc(nextCap * sizeof(Slab)));
    if (!next)
    {
        return false;
    }

    std::memcpy(next, m_slabs, m_slabCount * sizeof(Slab));
    if (m_slabs != m_inlineSlabs)
    {
        FreeArray(m_config.storage, m_slabs, m_slabCapacity);
    }
    m_slabs = next;
    m_slabCapacity = nextCap;
    return true;
}

uint8_t* StackPool::MapHugeSlab()
{
    if (m_config.storage)
        return static_cast<uint8_t*>(m_config.storage->Allocate(SLAB_SIZE, SLAB_SIZE));

    // Over-allocate 4 MiB and trim prefix/suffix so the retained 2 MiB arena starts on an
    // exact 2 MiB boundary regardless of ASLR. MADV_HUGEPAGE then allows the kernel to back
    // the entire arena with a single PMD hugepage when THP is enabled, while remaining purely
    // advisory (never failing) when THP is disabled or physical memory is fragmented.
    //
    void* raw = mmap(nullptr, 2 * SLAB_SIZE, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED)
    {
        return nullptr;
    }

    uintptr_t const rawAddr = reinterpret_cast<uintptr_t>(raw);
    uintptr_t const alignedAddr = (rawAddr + (SLAB_SIZE - 1)) & ~(SLAB_SIZE - 1);
    size_t const prefix = alignedAddr - rawAddr;
    size_t const suffix = (2 * SLAB_SIZE) - prefix - SLAB_SIZE;

    if (prefix > 0)
    {
        munmap(raw, prefix);
    }
    if (suffix > 0)
    {
        munmap(reinterpret_cast<void*>(alignedAddr + SLAB_SIZE), suffix);
    }

    auto* base = reinterpret_cast<uint8_t*>(alignedAddr);
#ifdef MADV_HUGEPAGE
    madvise(base, SLAB_SIZE, MADV_HUGEPAGE);
#endif
    return base;
}

void StackPool::FreeSlab(void* base)
{
    COOP_ASAN_UNPOISON(base, SLAB_SIZE);
    if (m_config.storage)
        m_config.storage->Deallocate(base, SLAB_SIZE, SLAB_SIZE);
    else
        munmap(base, SLAB_SIZE);
}

void* StackPool::AllocateFromSlab(int bucketIdx, size_t stackSize)
{
    auto& bucket = m_buckets[bucketIdx];

    size_t const usable = (sizeof(Context) + stackSize + alignof(Context) - 1)
                        & ~(alignof(Context) - 1);
    assert(usable <= SLAB_SIZE);

    for (uint32_t i = m_slabCount; i-- > 0;)
    {
        auto& slab = m_slabs[i];
        if (SLAB_SIZE - slab.bumpOffset >= usable)
        {
            void* ptr = slab.base + slab.bumpOffset;
            slab.bumpOffset += static_cast<uint32_t>(usable);
            slab.liveCount++;
            bucket.liveSlabSegments++;
            m_liveSlabSegments++;
            return ptr;
        }
    }

    if (!EnsureSlabSlot())
    {
        return nullptr;
    }

    uint8_t* base = MapHugeSlab();
    if (!base)
    {
        return nullptr;
    }

    auto& slab = m_slabs[m_slabCount++];
    slab.base = base;
    slab.bumpOffset = static_cast<uint32_t>(usable);
    slab.liveCount = 1;

    bucket.liveSlabSegments++;
    m_liveSlabSegments++;
    return base;
}

bool StackPool::FreeToSlab(void* ptr, int bucketIdx)
{
    uintptr_t const addr = reinterpret_cast<uintptr_t>(ptr);
    for (uint32_t i = 0; i < m_slabCount; i++)
    {
        uintptr_t const base = reinterpret_cast<uintptr_t>(m_slabs[i].base);
        if (addr - base < SLAB_SIZE)
        {
            assert(m_slabs[i].liveCount > 0);
            assert(m_buckets[bucketIdx].liveSlabSegments > 0);
            assert(m_liveSlabSegments > 0);

            m_buckets[bucketIdx].liveSlabSegments--;
            m_liveSlabSegments--;
            m_slabs[i].liveCount--;

            if (m_slabs[i].liveCount == 0)
            {
                FreeSlab(m_slabs[i].base);
                for (uint32_t j = i + 1; j < m_slabCount; j++)
                {
                    m_slabs[j - 1] = m_slabs[j];
                }
                m_slabCount--;
            }
            return true;
        }
    }
    return false;
}

void* StackPool::AllocateGuarded(size_t stackSize)
{
    size_t const pageSize = SystemPageSize();

    // Guard-page offsets must preserve the declared Context alignment.
    //
    if (pageSize % alignof(Context) != 0)
    {
        return nullptr;
    }

    size_t const usable = sizeof(Context) + stackSize;
    size_t const usableAligned = (usable + pageSize - 1) & ~(pageSize - 1);
    size_t const total = pageSize + usableAligned + pageSize;

    void* base = m_config.storage
        ? m_config.storage->Allocate(total, pageSize)
        : mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m_config.storage ? !base : base == MAP_FAILED)
    {
        return nullptr;
    }

    if (mprotect(base, pageSize, PROT_NONE) != 0 ||
        mprotect(static_cast<uint8_t*>(base) + pageSize + usableAligned, pageSize, PROT_NONE) != 0)
    {
        FreeGuarded(static_cast<uint8_t*>(base) + pageSize, stackSize);
        return nullptr;
    }

    return static_cast<uint8_t*>(base) + pageSize;
}

void StackPool::FreeGuarded(void* ptr, size_t stackSize)
{
    size_t const pageSize = SystemPageSize();
    size_t const usable = sizeof(Context) + stackSize;
    size_t const usableAligned = (usable + pageSize - 1) & ~(pageSize - 1);
    size_t const total = pageSize + usableAligned + pageSize;

    void* base = static_cast<uint8_t*>(ptr) - pageSize;
    if (!m_config.storage)
    {
        munmap(base, total);
        return;
    }

    // Return the entire allocation writable, including after partial guard setup.
    if (mprotect(base, total, PROT_READ | PROT_WRITE) != 0)
    {
        std::fputs("cannot restore guarded stack storage for deallocation\n", stderr);
        std::abort();
    }
    m_config.storage->Deallocate(base, total, pageSize);
}

void* StackPool::RawAllocate(int bucketIdx, size_t stackSize)
{
    assert((stackSize & 127) == 0);

    if (stackSize > (static_cast<size_t>(-1) >> 1))
    {
        errno = ENOMEM;
        return nullptr;
    }

    if (UsesGuardPages(stackSize))
    {
        return AllocateGuarded(stackSize);
    }

    // Bound slab carving to twice the retention cap. Bursts beyond the cap use
    // individual segments. A failed slab or metadata charge must respect the owner's
    // refusal, even if a smaller individual allocation might succeed.
    //
    if (m_config.useHugepageSlabs && bucketIdx >= 0 && stackSize <= MAX_SLAB_STACK_SIZE &&
        m_buckets[bucketIdx].liveSlabSegments < m_buckets[bucketIdx].cap * 2)
    {
        void* slabPtr = AllocateFromSlab(bucketIdx, stackSize);
        if (slabPtr || m_config.storage)
            return slabPtr;
    }

#if COOP_HAVE_ASAN || COOP_HAVE_TSAN
    // Sanitizer allocators abort on requests >= 1 TiB by default rather than returning ENOMEM.
    // Refuse impossible sizes cleanly so spawn-failure paths work under ASan and TSan.
    //
    if (stackSize >= (static_cast<size_t>(1) << 40))
    {
        errno = ENOMEM;
        return nullptr;
    }
#endif

    if (m_config.storage)
        return m_config.storage->Allocate(sizeof(Context) + stackSize, alignof(Context));

    void* storage = nullptr;
    int const err = posix_memalign(&storage, alignof(Context), sizeof(Context) + stackSize);
    if (err != 0)
    {
        errno = err;
        return nullptr;
    }
    return storage;
}

void StackPool::RawFree(void* ptr, int bucketIdx, size_t stackSize)
{
    // Clear any leftover fiber shadow state before unmapping or freeing so recycled virtual
    // address ranges never carry stale stack redzone poison under AddressSanitizer.
    //
    COOP_ASAN_UNPOISON(ptr, sizeof(Context) + stackSize);

    if (UsesGuardPages(stackSize))
    {
        FreeGuarded(ptr, stackSize);
        return;
    }

    if (bucketIdx >= 0 && stackSize <= MAX_SLAB_STACK_SIZE && FreeToSlab(ptr, bucketIdx))
    {
        return;
    }

    if (m_config.storage)
        m_config.storage->Deallocate(ptr, sizeof(Context) + stackSize, alignof(Context));
    else
        free(ptr);
}

} // end namespace coop
