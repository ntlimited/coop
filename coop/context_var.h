#pragma once

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <new>

#include "context.h"

namespace coop
{

// ContextVar<T> is TLS wearing a hat. It provides per-context typed storage with the same
// declaration ergonomics as thread_local — declare at file scope, access cheaply — but with
// lifetime tied to the context rather than the OS thread.
//
// Storage lives at a fixed offset from the context's segment base, below the Launchable and
// bump heap. The offset is assigned at static initialization time and never changes. Access
// is: thread-local cooperator → scheduled context → segment base + constant offset. The
// compiler can CSE the first two loads across multiple ContextVar accesses in the same function.
//
// Construction is eager: all registered ContextVars are constructed for every context at
// creation time and destructed at teardown. This avoids a per-access initialization branch.
// Keep ContextVar for pervasive per-context state (epoch participation, transaction state,
// perf counters) — not for niche per-task concerns that belong in explicit plumbing.
//
// ContextVar destructors must not do cooperative work (no yields, no blocks). They run after
// the task and its Launchable have been destructed but before ~Context().
//
// Usage:
//
//   // file scope
//   static ContextVar<EpochState> s_epoch;
//
//   // in any cooperating code
//   s_epoch->currentEpoch = mgr.Enter();
//
//   // with explicit context
//   s_epoch.Get(ctx)->currentEpoch = ...;
//

namespace detail
{

struct ContextVarRegistry
{
    struct Entry
    {
        size_t offset{0};
        size_t size{0};
        size_t align{0};
        void (*construct)(void*){nullptr};
        void (*destruct)(void*){nullptr};
    };

    static ContextVarRegistry& Instance() noexcept
    {
        return s_instance;
    }

    // Register a new ContextVar slot. Returns the assigned byte offset from segment base.
    // Called during static initialization — must not be called after any Context has been created.
    //
    size_t Register(size_t size, size_t align, void (*ctor)(void*), void (*dtor)(void*))
    {
        assert(!m_frozen.load(std::memory_order_relaxed)
               && "ContextVar registered after first Context creation");
        assert(m_count < MAX_VARS);

        // Align the current watermark
        //
        size_t offset = (m_totalSize + align - 1) & ~(align - 1);

        m_entries[m_count++] = Entry{ offset, size, align, ctor, dtor };
        m_totalSize = offset + size;

        return offset;
    }

    // Total reserved bytes at the base of every context segment. Called by Spawn/Launch to
    // position the Launchable above the ContextVar region.
    //
    size_t TotalSize() const noexcept
    {
        // Align up to 16 so the Launchable placement starts on a clean boundary
        //
        return (m_totalSize + 15) & ~size_t(15);
    }

    // Construct all registered ContextVars in a freshly-created context's segment.
    // Fast-paths m_count == 0 inline so spawns with no ContextVars pay neither a static-init
    // guard check nor an out-of-line call.
    //
    void ConstructAll(void* segmentBase)
    {
#ifndef NDEBUG
        if (!m_frozen.load(std::memory_order_relaxed)) [[unlikely]]
        {
            m_frozen.store(true, std::memory_order_relaxed);
        }
#endif
        if (m_count == 0)
        {
            return;
        }
        ConstructAllSlow(segmentBase);
    }

    // Destruct all registered ContextVars. Called during context teardown, after the Launchable
    // destructor but before ~Context(). Reverse order for symmetry.
    //
    void DestructAll(void* segmentBase) noexcept
    {
        if (m_count == 0)
        {
            return;
        }
        DestructAllSlow(segmentBase);
    }

    size_t Count() const noexcept { return m_count; }

private:
    constexpr ContextVarRegistry() noexcept = default;

    [[gnu::noinline]] void ConstructAllSlow(void* segmentBase)
    {
        size_t constructed = 0;
        try
        {
            for (; constructed < m_count; ++constructed)
            {
                auto const& entry = m_entries[constructed];
                entry.construct(static_cast<char*>(segmentBase) + entry.offset);
            }
        }
        catch (...)
        {
            // A failing constructor never creates its slot; destroy only its completed
            // predecessors before the owner rolls back the unentered context.
            //
            while (constructed)
            {
                auto const& entry = m_entries[--constructed];
                entry.destruct(static_cast<char*>(segmentBase) + entry.offset);
            }
            throw;
        }
    }

    [[gnu::noinline]] void DestructAllSlow(void* segmentBase) noexcept
    {
        for (size_t i = m_count; i > 0; i--)
        {
            m_entries[i - 1].destruct(
                static_cast<char*>(segmentBase) + m_entries[i - 1].offset);
        }
    }

    static constexpr size_t MAX_VARS = 32;

    static ContextVarRegistry s_instance;

    Entry   m_entries[MAX_VARS]{};
    size_t  m_count{0};
    size_t  m_totalSize{0};
#ifndef NDEBUG
    std::atomic<bool> m_frozen{false};
#endif
};

// Constant-initialized at load time before any dynamic static constructors run, eliminating
// both the function-local static guard atomic on Spawn/Launch/exit and any cross-TU static
// initialization ordering hazard when ContextVars register at file scope.
//
inline constinit ContextVarRegistry ContextVarRegistry::s_instance{};

} // end namespace coop::detail


// ContextVarTotalSize is the public accessor for use by Spawn/Launch and trampolines.
//
inline size_t ContextVarTotalSize() noexcept
{
    return detail::ContextVarRegistry::Instance().TotalSize();
}

} // end namespace coop

#include "self.h"

namespace coop
{

template<typename T>
struct ContextVar
{
    static_assert(alignof(T) <= alignof(Segment),
                  "ContextVar alignment exceeds the segment-base contract");

    ContextVar()
    {
        m_offset = detail::ContextVarRegistry::Instance().Register(
            sizeof(T), alignof(T),
            [](void* p) { new (p) T(); },
            [](void* p) { static_cast<T*>(p)->~T(); }
        );
    }

    // Access via the thread-local current context
    //
    T* operator->()             { return Get(); }
    const T* operator->() const { return Get(); }
    T& operator*()              { return *Get(); }
    const T& operator*() const  { return *Get(); }

    T* Get()
    {
        return GetFrom(Self());
    }

    const T* Get() const
    {
        return GetFrom(Self());
    }

    // Access with an explicit context
    //
    T* Get(Context* ctx)
    {
        return GetFrom(ctx);
    }

    const T* Get(Context* ctx) const
    {
        return GetFrom(ctx);
    }

private:
    T* GetFrom(Context* ctx) const
    {
        return reinterpret_cast<T*>(
            static_cast<char*>(ctx->m_segment.Bottom()) + m_offset);
    }

    size_t m_offset;
};

} // end namespace coop
