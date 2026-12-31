#pragma once

#include <new>
#include <type_traits>

#include "context.h"
#include "context_var.h"
#include "cooperate.h"
#include "cooperator.h"
#include "detail/scheduler_state.h"
#include "self.h"

namespace coop
{

namespace detail
{
    // Minimum headroom reserved above the placed callable/Launchable and its 16-byte-aligned bump
    // heap base so ContextInit's initial register frame (64 B on x86-64, 160 B on AArch64) and
    // CoopContextEntry bootstrap frames can never overlap the constructed object on small stacks.
    //
    static constexpr size_t kMinStackBootstrapBytes = 256;

    // The ContextVar region ends on a 16-byte boundary; the next object may require more.
    // Use the same absolute-address calculation for construction, invocation and destruction.
    //
    template<typename T>
    void* StackObjectBase(Context* ctx)
    {
        uintptr_t base =
            reinterpret_cast<uintptr_t>(ctx->m_segment.Bottom()) + ContextVarTotalSize();
        return reinterpret_cast<void*>((base + alignof(T) - 1) & ~(uintptr_t(alignof(T)) - 1));
    }
} // namespace detail

// Typed entry points that know how to invoke the lambda (Spawn) or Launchable (Launch) stored
// at the segment's bottom, past the ContextVar region. Called from CoopContextEntry via
// ctx->m_entry.
//
template<typename Fn>
void SpawnTrampoline(Context* ctx)
{
    auto* fn = static_cast<Fn*>(detail::StackObjectBase<Fn>(ctx));
    (*fn)(ctx);
}

template<typename T>
void LaunchTrampoline(Context* ctx)
{
    auto* obj = static_cast<T*>(detail::StackObjectBase<T>(ctx));
    obj->Launch();
}

template<typename T>
void LaunchCleanup(Context* ctx)
{
    auto* obj = static_cast<T*>(detail::StackObjectBase<T>(ctx));
    obj->~T();
}

template<typename Fn>
bool Cooperator::Spawn(Fn&& fn, Context::Handle* handle /* = nullptr */)
{
    // Inherit the parent context's config when no explicit config is given.
    // This ensures child contexts get the same stack size as their parent,
    // preventing small-stack children from being allocated at virtual addresses
    // that overlap with a parent's freed large-stack range.
    //
    if (m_scheduled)
    {
        SpawnConfiguration inherited = {
            .priority = m_scheduled->m_priority,
            .stackSize = m_scheduled->m_segment.Size()
        };
        return Spawn(inherited, std::forward<Fn>(fn), handle);
    }
    return Spawn(s_defaultConfiguration, std::forward<Fn>(fn), handle);
}

template<typename Fn>
bool Cooperator::Spawn(SpawnConfiguration const& config, Fn&& fn, Context::Handle* handle /* = nullptr */)
{
    // The lambda is placement-constructed onto the new context's stack; forwarding
    // (rather than copying from const&) lets move-only captures — a semaphore Permit,
    // a unique resource — travel into the spawned context.
    //
    using Decayed = std::decay_t<Fn>;
    if (config.detached ? m_shutdown.load(detail::kLoadFlag)
                        : (m_scheduled && m_scheduled->IsKilled()))
    {
        return false;
    }

    SpawnConfiguration actual = config;
    actual.stackSize = StackPool::RoundUpStackSize(config.stackSize);
    assert(actual.stackSize >= sizeof(Context));

    auto* alloc = m_stackPool.Allocate(actual.stackSize);
    if (!alloc)
    {
        return false;
    }

    Context* parent = actual.detached ? nullptr : m_scheduled;
    auto* spawnCtx = new (alloc) Context(parent, actual, handle, this);
    m_contexts.Push(spawnCtx);

    void* launchBase = detail::StackObjectBase<Decayed>(spawnCtx);

    // Padding for extended alignment or large captures can consume the remaining stack. Refuse
    // before constructing ContextVars or moving the caller's object (including reserving room for
    // ContextInit's initial save area at the top of the segment), in all build modes.
    //
    uintptr_t objectStart = reinterpret_cast<uintptr_t>(launchBase);
    uintptr_t stackEnd = reinterpret_cast<uintptr_t>(spawnCtx->m_segment.Top());
    if (objectStart > stackEnd || sizeof(Decayed) > stackEnd - objectStart)
    {
        spawnCtx->~Context();
        m_stackPool.Free(alloc, actual.stackSize);
        return false;
    }
    uintptr_t heapStart = (objectStart + sizeof(Decayed) + 15) & ~uintptr_t(15);
    if (heapStart < objectStart || heapStart > stackEnd ||
        stackEnd - heapStart < detail::kMinStackBootstrapBytes)
    {
        spawnCtx->~Context();
        m_stackPool.Free(alloc, actual.stackSize);
        return false;
    }
    bool variablesConstructed = false;
    try
    {
        detail::ContextVarRegistry::Instance().ConstructAll(spawnCtx->m_segment.Bottom());
        variablesConstructed = true;
        new (launchBase) Decayed(std::forward<Fn>(fn));
    }
    catch (...)
    {
        if (variablesConstructed)
            detail::ContextVarRegistry::Instance().DestructAll(spawnCtx->m_segment.Bottom());
        spawnCtx->~Context();
        m_stackPool.Free(alloc, actual.stackSize);
        throw;
    }

    spawnCtx->m_heapTop = reinterpret_cast<void*>(heapStart);

    spawnCtx->m_entry = &SpawnTrampoline<Decayed>;
    spawnCtx->m_cleanup = &LaunchCleanup<Decayed>;
    if (actual.defer)
    {
        DeferContext(spawnCtx);
    }
    else
    {
        EnterContext(spawnCtx);
    }
    return true;
}

template<typename Fn>
bool Cooperator::SpawnDeferred(Fn&& fn, Context::Handle* handle /* = nullptr */)
{
    if (m_scheduled)
    {
        SpawnConfiguration inherited = {
            .priority = m_scheduled->m_priority,
            .stackSize = m_scheduled->m_segment.Size(),
            .defer = true,
        };
        return Spawn(inherited, std::forward<Fn>(fn), handle);
    }
    SpawnConfiguration deferred = s_defaultConfiguration;
    deferred.defer = true;
    return Spawn(deferred, std::forward<Fn>(fn), handle);
}

template<typename Fn>
bool Cooperator::SpawnDeferred(
    SpawnConfiguration const& config,
    Fn&& fn,
    Context::Handle* handle /* = nullptr */)
{
    SpawnConfiguration deferred = config;
    deferred.defer = true;
    return Spawn(deferred, std::forward<Fn>(fn), handle);
}

template<typename T, typename... Args>
LaunchResult<T> Cooperator::Launch(SpawnConfiguration const& config, Context::Handle* handle, Args&&... args)
{
    static_assert(std::is_base_of<Launchable, T>::value);

    if (config.detached ? m_shutdown.load(detail::kLoadFlag)
                        : (m_scheduled && m_scheduled->IsKilled()))
    {
        return {};
    }

    SpawnConfiguration actual = config;
    actual.stackSize = StackPool::RoundUpStackSize(config.stackSize);
    assert(actual.stackSize >= sizeof(Context));

    auto* alloc = m_stackPool.Allocate(actual.stackSize);
    if (!alloc)
    {
        return {};
    }

    Context::Handle localHandle;
    Context::Handle* live = handle ? handle : &localHandle;

    Context* parent = actual.detached ? nullptr : m_scheduled;
    auto* spawnCtx = new (alloc) Context(parent, actual, live, this);
    m_contexts.Push(spawnCtx);

    void* launchBase = detail::StackObjectBase<T>(spawnCtx);

    // Padding for extended alignment or large Launchables can consume the remaining stack. Refuse
    // before constructing ContextVars or the Launchable (including reserving room for ContextInit
    // at the top of the segment), in all build modes.
    //
    uintptr_t objectStart = reinterpret_cast<uintptr_t>(launchBase);
    uintptr_t stackEnd = reinterpret_cast<uintptr_t>(spawnCtx->m_segment.Top());
    if (objectStart > stackEnd || sizeof(T) > stackEnd - objectStart)
    {
        spawnCtx->~Context();
        m_stackPool.Free(alloc, actual.stackSize);
        return {};
    }
    uintptr_t heapStart = (objectStart + sizeof(T) + 15) & ~uintptr_t(15);
    if (heapStart < objectStart || heapStart > stackEnd ||
        stackEnd - heapStart < detail::kMinStackBootstrapBytes)
    {
        spawnCtx->~Context();
        m_stackPool.Free(alloc, actual.stackSize);
        return {};
    }
    bool variablesConstructed = false;
    T* launchable;
    try
    {
        detail::ContextVarRegistry::Instance().ConstructAll(spawnCtx->m_segment.Bottom());
        variablesConstructed = true;
        launchable = new (launchBase) T(spawnCtx, std::forward<Args>(args)...);
    }
    catch (...)
    {
        if (variablesConstructed)
            detail::ContextVarRegistry::Instance().DestructAll(spawnCtx->m_segment.Bottom());
        spawnCtx->~Context();
        m_stackPool.Free(alloc, actual.stackSize);
        throw;
    }

    spawnCtx->m_heapTop = reinterpret_cast<void*>(heapStart);

    spawnCtx->m_entry = &LaunchTrampoline<T>;
    spawnCtx->m_cleanup = &LaunchCleanup<T>;
    if (actual.defer)
    {
        DeferContext(spawnCtx);
    }
    else
    {
        EnterContext(spawnCtx);
    }

    // EnterContext runs the child until it yields or exits. A completed Launchable has
    // already been destroyed; handing back that address was the dangling-pointer footgun.
    //
    return { *live ? launchable : nullptr, true };
}

// A queued callable owns its captures through the child join or final refusal.
// Keep the owner pointer before the capture so it can use alignment padding.
// Default submissions pay for neither that pointer nor a branch at destruction.
//
template<typename Fn, bool Custom = false>
struct TypedSubmission : Cooperator::SubmissionEntry
{
    struct Heap {};
    [[no_unique_address]] std::conditional_t<Custom, StorageAllocator const*, Heap> m_owner;
    Fn m_fn;

    template<typename F>
    TypedSubmission(F&& fn, SpawnConfiguration const& config,
                    StorageAllocator const* owner = nullptr)
    : m_fn(std::forward<F>(fn))
    {
        if constexpr (Custom)
            m_owner = owner;
        m_config = config;
        m_invoke = [](SubmissionEntry* self, Context* ctx)
        {
            static_cast<TypedSubmission*>(self)->m_fn(ctx);
        };
        m_destroy = [](SubmissionEntry* self)
        {
            auto* node = static_cast<TypedSubmission*>(self);
            if constexpr (Custom)
            {
                auto* storage = node->m_owner;
                node->~TypedSubmission();
                storage->Deallocate(node, sizeof(TypedSubmission), alignof(TypedSubmission));
            }
            else
                delete node;
        };
    }
};

namespace detail
{
template<typename Fn>
SubmissionEntry* MakeSubmission(Fn&& fn, SpawnConfiguration const& config,
                                StorageAllocator const* storage)
{
    using Body = std::decay_t<Fn>;
    if (!storage)
        return new (std::nothrow) TypedSubmission<Body>(std::forward<Fn>(fn), config);

    using Entry = TypedSubmission<Body, true>;
    void* ptr = storage->Allocate(sizeof(Entry), alignof(Entry));
    if (!ptr)
        return nullptr;
    try
    {
        return ::new (ptr) Entry(std::forward<Fn>(fn), config, storage);
    }
    catch (...)
    {
        storage->Deallocate(ptr, sizeof(Entry), alignof(Entry));
        throw;
    }
}
} // namespace detail

template<typename Fn>
bool Cooperator::Cooperate(Fn&& fn, CooperateHandle* handle,
                           SpawnConfiguration const& config,
                           StorageAllocator const* storage)
{
    assert(thread_cooperator
           && "Cooperate is for cross-cooperator dispatch; use Submit from external threads");

    // Self-cooperator fast path: spawn inline, signal immediately.
    //
    if (this == thread_cooperator)
    {
        using DecayFn = std::decay_t<Fn>;
        bool spawned = Spawn(config, DecayFn(std::forward<Fn>(fn)));
        if (handle)
        {
            handle->m_spawnOk = spawned;
            handle->m_completion.Arrive();
        }
        return spawned;
    }

    if (m_shutdown.load(std::memory_order_relaxed))
        return false;

    auto* entry = detail::MakeSubmission(std::forward<Fn>(fn), config, storage);
    if (!entry)
    {
        return false;
    }

    if (handle)
    {
        // Tag-bit encoding: bit 0 of m_completion distinguishes Cooperate from SubmitSync.
        // The handle owns a countdown; completion never allocates on the target.
        //
        entry->m_completion = reinterpret_cast<std::binary_semaphore*>(
            reinterpret_cast<uintptr_t>(handle) | 1);
    }

    if (!PushSubmission(entry))
    {
        entry->m_destroy(entry);
        return false;
    }
    return true;
}

template<typename Fn>
bool Cooperator::Submit(Fn&& fn, SpawnConfiguration const& config,
                         StorageAllocator const* storage)
{
    if (m_shutdown.load(std::memory_order_relaxed))
    {
        return false;
    }

    auto* entry = detail::MakeSubmission(std::forward<Fn>(fn), config, storage);
    if (!entry)
        return false;
    if (!PushSubmission(entry))
    {
        entry->m_destroy(entry);
        return false;
    }
    return true;
}

template<typename Fn>
bool Cooperator::SubmitSync(Fn&& fn, SpawnConfiguration const& config,
                             StorageAllocator const* storage)
{
    if (m_shutdown.load(std::memory_order_relaxed))
    {
        return false;
    }

    std::binary_semaphore done(0);
    bool completionOk = false;

    auto* entry = detail::MakeSubmission(std::forward<Fn>(fn), config, storage);
    if (!entry)
        return false;
    entry->m_completion = &done;
    entry->m_completionOk = &completionOk;
    if (!PushSubmission(entry))
    {
        entry->m_destroy(entry);
        return false;
    }

    done.acquire();
    return completionOk;
}

// Free-function convenience wrappers that forward to the thread-local cooperator.
//
template<typename Fn>
bool Spawn(Fn&& fn, Context::Handle* handle = nullptr)
{
    return Cooperator::thread_cooperator->Spawn(std::forward<Fn>(fn), handle);
}

template<typename Fn>
bool Spawn(SpawnConfiguration const& config, Fn&& fn, Context::Handle* handle = nullptr)
{
    return Cooperator::thread_cooperator->Spawn(config, std::forward<Fn>(fn), handle);
}

template<typename Fn>
bool SpawnDeferred(Fn&& fn, Context::Handle* handle = nullptr)
{
    return Cooperator::thread_cooperator->SpawnDeferred(std::forward<Fn>(fn), handle);
}

template<typename Fn>
bool SpawnDeferred(SpawnConfiguration const& config, Fn&& fn, Context::Handle* handle = nullptr)
{
    return Cooperator::thread_cooperator->SpawnDeferred(config, std::forward<Fn>(fn), handle);
}

template<typename T, typename... Args>
LaunchResult<T> Launch(SpawnConfiguration const& config, Context::Handle* handle, Args&&... args)
{
    return Cooperator::thread_cooperator->Launch<T>(config, handle, std::forward<Args>(args)...);
}

template<typename T, typename... Args>
LaunchResult<T> Launch(SpawnConfiguration const& config, Args&&... args)
{
    return Cooperator::thread_cooperator->Launch<T>(config, std::forward<Args>(args)...);
}

template<typename T, typename... Args>
LaunchResult<T> Launch(Context::Handle* handle, Args&&... args)
{
    return Cooperator::thread_cooperator->Launch<T>(handle, std::forward<Args>(args)...);
}

template<typename T, typename... Args>
LaunchResult<T> Launch(Args&&... args)
{
    return Cooperator::thread_cooperator->Launch<T>(std::forward<Args>(args)...);
}

} // end namespace coop
