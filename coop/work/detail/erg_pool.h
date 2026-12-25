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
// with a lock-free MPSC return list for Ergs stolen and retired on peer cores.
//
// Only the owning cooperator's thread allocates from an ErgPool (via MakeErg). When the local
// stealer retires an Erg on that same cooperator, FreeLocal pushes straight onto m_localFree with
// no atomics. When a peer stealer retires a stolen Erg on another core, FreeRemote pushes onto
// m_remoteFree (a cache-line-isolated Treiber stack) rather than contending on the system
// allocator's cross-arena lock. Once m_localFree for a class runs empty, Allocate claims the
// entire m_remoteFree chain in a single atomic exchange.
//
// Each slab slot is a cache-line multiple (64..512 bytes) whose trailing 8 bytes permanently
// record the owning ErgPool*. Erg itself carries only a 1-byte size-class tag in its existing
// padding after m_stealerOwned, so sizeof(Erg) stays 16 bytes (zero growth for unpooled or
// caller-owned Ergs) and recycled slots never rewrite the owner back-pointer.
//
class alignas(64) ErgPool
{
  public:
    static constexpr size_t   kClasses = 4;
    static constexpr size_t   kSlotBytes[kClasses] = {64, 128, 256, 512};
    static constexpr size_t   kSizes[kClasses] = {
        kSlotBytes[0] - sizeof(ErgPool*),
        kSlotBytes[1] - sizeof(ErgPool*),
        kSlotBytes[2] - sizeof(ErgPool*),
        kSlotBytes[3] - sizeof(ErgPool*),
    };
    static constexpr size_t   kMaxSize = kSizes[kClasses - 1];
    static constexpr uint32_t kCaps[kClasses] = {4096, 2048, 1024, 512};

    ErgPool() = default;
    ErgPool(const ErgPool&) = delete;
    ErgPool& operator=(const ErgPool&) = delete;

    ~ErgPool()
    {
        for (size_t c = 0; c < kClasses; ++c)
        {
            FreeList(m_localFree[c]);
            FreeList(m_remoteFree[c].exchange(nullptr, std::memory_order_acquire));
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
        return *reinterpret_cast<ErgPool* const*>(slot);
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

        void* raw = ::operator new(kSlotBytes[c]);
        *reinterpret_cast<ErgPool**>(static_cast<char*>(raw) + kSizes[c]) = this;
        return raw;
    }

    // Owner cooperator thread only.
    //
    void FreeLocal(void* p, size_t c) noexcept
    {
        assert(c < kClasses);
        if (m_localCount[c] >= kCaps[c]) [[unlikely]]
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
    struct FreeNode
    {
        FreeNode* next;
    };

    void* AdoptRemoteBatch(FreeNode* remote, size_t c) noexcept
    {
        FreeNode* first = remote->next;
        if (!first)
        {
            return remote;
        }

        const uint32_t cap = kCaps[c];
        uint32_t kept = 1;
        FreeNode* cursor = first;
        while (cursor->next && kept < cap)
        {
            cursor = cursor->next;
            ++kept;
        }

        if (FreeNode* excess = cursor->next) [[unlikely]]
        {
            cursor->next = nullptr;
            FreeList(excess);
        }

        m_localFree[c] = first;
        m_localCount[c] = kept;
        return remote;
    }

    static void FreeList(FreeNode* node) noexcept
    {
        while (node)
        {
            FreeNode* next = node->next;
            ::operator delete(node);
            node = next;
        }
    }

    // Owner-only cache line: MakeErg and same-cooperator RunErg operate here without
    // false-sharing against peer stealers returning blocks to m_remoteFree.
    //
    alignas(64) FreeNode* m_localFree[kClasses] = {};
    uint32_t              m_localCount[kClasses] = {};

    // Peer-stealer return cache line: isolated so cross-core CAS traffic never dirties
    // m_localFree or sibling Participation fields.
    //
    alignas(64) std::atomic<FreeNode*> m_remoteFree[kClasses]{};
};

} // end namespace detail
} // end namespace work
} // end namespace coop
