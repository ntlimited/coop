#pragma once

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <new>

namespace coop
{
namespace work
{
namespace detail
{

// Per-shard size-class slab pool for transient Ergs, combining zero-atomic owner-local recycling
// with a lock-free MPSC return list for Ergs stolen and retired on peer cores, backed by lazily
// allocated 64 KiB contiguous slabs.
//
// Only the owning cooperator's thread allocates from an ErgPool (via MakeErg). When the local
// stealer retires an Erg on that same cooperator, FreeLocal pushes straight onto m_localFree with
// no atomics. When a peer stealer retires a stolen Erg on another core, FreeRemote pushes onto
// m_remoteFree (a cache-line-isolated Treiber stack) rather than contending on the system
// allocator's cross-arena lock. Once m_localFree for a class runs empty, Allocate claims the
// entire m_remoteFree chain in a single atomic exchange before carving new slots from the class's
// active 64 KiB slab.
//
// Up to kMaxSlabsPerClass 64 KiB slabs per class (256 KiB = kCaps[c] slots per class) are
// bump-carved sequentially on cold misses so steady-state Erg closures share tight cache and dTLB
// locality without per-slot malloc lock traffic on warmup. Unbounded spikes above the slab budget
// fall back to individual operator new allocations and return directly to the OS when trimmed.
//
// Each slot is a cache-line multiple (64..512 bytes) whose trailing 8 bytes permanently record the
// 64-byte-aligned owning ErgPool* OR'd with bit 0 (kSlabSlotTag) when carved from a contiguous
// slab. Erg itself carries only a 1-byte size-class tag in its existing padding after
// m_stealerOwned, so sizeof(Erg) stays 16 bytes and recycled slots never rewrite the trailer.
//
class alignas(64) ErgPool
{
  public:
    static constexpr size_t   kClasses = 4;
    static constexpr size_t   kSlotBytes[kClasses] = {64, 128, 256, 512};
    static constexpr size_t   kSizes[kClasses] = {
        kSlotBytes[0] - sizeof(uintptr_t),
        kSlotBytes[1] - sizeof(uintptr_t),
        kSlotBytes[2] - sizeof(uintptr_t),
        kSlotBytes[3] - sizeof(uintptr_t),
    };
    static constexpr size_t   kMaxSize = kSizes[kClasses - 1];
    static constexpr uint32_t kCaps[kClasses] = {4096, 2048, 1024, 512};
    static constexpr size_t   kSlabBytes = 65536;
    static constexpr size_t   kMaxSlabsPerClass = 4;

    ErgPool() = default;
    ErgPool(const ErgPool&) = delete;
    ErgPool& operator=(const ErgPool&) = delete;

    ~ErgPool()
    {
        for (size_t c = 0; c < kClasses; ++c)
        {
            FreeOverflowList(m_localFree[c], c);
            FreeOverflowList(m_remoteFree[c].exchange(nullptr, std::memory_order_acquire), c);
            for (size_t s = 0; s < m_slabCount[c]; ++s)
            {
                ::operator delete(m_slabs[c][s], std::align_val_t{64});
            }
        }
    }

    static constexpr size_t ClassFor(size_t n) noexcept
    {
        for (size_t i = 0; i < kClasses; ++i)
        {
            if (n <= kSizes[i])
            {
                return i;
            }
        }
        return kClasses;
    }

    static ErgPool* OwnerOf(void const* raw, size_t c) noexcept
    {
        assert(c < kClasses);
        auto const* slot = static_cast<char const*>(raw) + kSizes[c];
        const uintptr_t tagged = *reinterpret_cast<uintptr_t const*>(slot);
        return reinterpret_cast<ErgPool*>(tagged & ~kSlabSlotTag);
    }

    // Owner cooperator thread only.
    //
    void* Allocate(size_t c)
    {
        assert(c < kClasses);
        if (FreeNode* node = m_localFree[c]) [[likely]]
        {
            m_localFree[c] = node->next;
            --m_localCount[c];
            return node;
        }

        if (FreeNode* remote = m_remoteFree[c].exchange(nullptr, std::memory_order_acquire))
        {
            return AdoptRemoteBatch(remote, c);
        }

        if (m_slabCursor[c] == m_slabEnd[c] && m_slabCount[c] < kMaxSlabsPerClass)
        {
            auto* slab = static_cast<char*>(::operator new(kSlabBytes, std::align_val_t{64}));
            m_slabs[c][m_slabCount[c]++] = slab;
            m_slabCursor[c] = slab;
            m_slabEnd[c] = slab + kSlabBytes;
        }

        if (m_slabCursor[c] != m_slabEnd[c]) [[likely]]
        {
            char* raw = m_slabCursor[c];
            m_slabCursor[c] = raw + kSlotBytes[c];
            *reinterpret_cast<uintptr_t*>(raw + kSizes[c]) =
                reinterpret_cast<uintptr_t>(this) | kSlabSlotTag;
            return raw;
        }

        void* raw = ::operator new(kSlotBytes[c]);
        *reinterpret_cast<uintptr_t*>(static_cast<char*>(raw) + kSizes[c]) =
            reinterpret_cast<uintptr_t>(this);
        return raw;
    }

    // Owner cooperator thread only.
    //
    void FreeLocal(void* p, size_t c) noexcept
    {
        assert(c < kClasses);
        if (m_localCount[c] >= kCaps[c] && !IsSlabSlot(p, c)) [[unlikely]]
        {
            ::operator delete(p);
            return;
        }
        auto* node = static_cast<FreeNode*>(p);
        node->next = m_localFree[c];
        m_localFree[c] = node;
        ++m_localCount[c];
    }

    // Any peer stealer or foreign thread retiring an Erg allocated from this pool.
    //
    void FreeRemote(void* p, size_t c) noexcept
    {
        assert(c < kClasses);
        auto* node = static_cast<FreeNode*>(p);
        FreeNode* head = m_remoteFree[c].load(std::memory_order_relaxed);
        do
        {
            node->next = head;
        }
        while (!m_remoteFree[c].compare_exchange_weak(
            head, node, std::memory_order_release, std::memory_order_relaxed));
    }

  private:
    static constexpr uintptr_t kSlabSlotTag = uintptr_t{1};

    struct FreeNode
    {
        FreeNode* next;
    };

    static bool IsSlabSlot(void const* raw, size_t c) noexcept
    {
        auto const* slot = static_cast<char const*>(raw) + kSizes[c];
        return (*reinterpret_cast<uintptr_t const*>(slot) & kSlabSlotTag) != 0;
    }

    void* AdoptRemoteBatch(FreeNode* remote, size_t c) noexcept
    {
        FreeNode* first = remote->next;
        if (!first)
        {
            return remote;
        }

        const uint32_t cap = kCaps[c];
        FreeNode* keptHead = nullptr;
        uint32_t keptCount = 0;

        FreeNode* node = first;
        while (node)
        {
            FreeNode* next = node->next;
            if (keptCount < cap || IsSlabSlot(node, c))
            {
                node->next = keptHead;
                keptHead = node;
                ++keptCount;
            }
            else
            {
                ::operator delete(node);
            }
            node = next;
        }

        m_localFree[c] = keptHead;
        m_localCount[c] = keptCount;
        return remote;
    }

    static void FreeOverflowList(FreeNode* node, size_t c) noexcept
    {
        while (node)
        {
            FreeNode* next = node->next;
            if (!IsSlabSlot(node, c))
            {
                ::operator delete(node);
            }
            node = next;
        }
    }

    // Owner-only cache lines: MakeErg and same-cooperator RunErg operate here without
    // false-sharing against peer stealers returning blocks to m_remoteFree.
    //
    alignas(64) FreeNode* m_localFree[kClasses] = {};
    uint32_t              m_localCount[kClasses] = {};
    char*                 m_slabCursor[kClasses] = {};
    char*                 m_slabEnd[kClasses] = {};
    void*                 m_slabs[kClasses][kMaxSlabsPerClass] = {};
    uint8_t               m_slabCount[kClasses] = {};

    // Peer-stealer return cache line: isolated so cross-core CAS traffic never dirties
    // m_localFree or sibling Participation fields.
    //
    alignas(64) std::atomic<FreeNode*> m_remoteFree[kClasses]{};
};
static_assert(alignof(ErgPool) >= 8, "ErgPool* low bit tags contiguous slab ownership");

} // end namespace detail
} // end namespace work
} // end namespace coop
