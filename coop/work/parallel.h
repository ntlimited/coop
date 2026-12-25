#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>

#include "coop/alloc.h"
#include "coop/context.h"
#include "coop/cooperator.h"
#include "coop/countdown_latch.h"
#include "coop/self.h"
#include "coop/spawn_configuration.h"
#include "coop/work/erg.h"
#include "coop/work/grid.h"

namespace coop
{
namespace work
{

namespace detail
{

struct DeducedAskResult {};

struct ExceptionBox
{
    std::atomic<bool>  hasException{false};
    std::atomic_flag   lock = ATOMIC_FLAG_INIT;
    std::exception_ptr ptr{};

    void Record(std::exception_ptr ep) noexcept
    {
        hasException.store(true, std::memory_order_release);
        while (lock.test_and_set(std::memory_order_acquire))
        {
        }
        if (!ptr)
        {
            ptr = std::move(ep);
        }
        lock.clear(std::memory_order_release);
    }

    void RethrowIfPresent()
    {
        if (ptr)
        {
            std::rethrow_exception(ptr);
        }
    }
};

template<typename FnRef>
struct ParallelForState
{
    FnRef               fn;
    size_t              begin;
    size_t              end;
    size_t              grain;
    size_t              numChunks;
    std::atomic<size_t> nextChunk{0};
    CountdownLatch      latch;
    ExceptionBox        exceptions{};

    ParallelForState(
        FnRef f,
        size_t b,
        size_t e,
        size_t g,
        size_t chunks,
        uint32_t workers)
    : fn(f)
    , begin(b)
    , end(e)
    , grain(g)
    , numChunks(chunks)
    , latch(workers)
    {
    }

    void DrainChunks() noexcept
    {
        while (!exceptions.hasException.load(std::memory_order_acquire))
        {
            const size_t chunk = nextChunk.fetch_add(1, std::memory_order_relaxed);
            if (chunk >= numChunks)
            {
                break;
            }
            const size_t cBegin = begin + chunk * grain;
            const size_t cEnd   = std::min(end, cBegin + grain);
            try
            {
                fn(cBegin, cEnd);
            }
            catch (...)
            {
                exceptions.Record(std::current_exception());
                break;
            }
        }
    }
};

template<typename State>
struct ParallelForWorker final : Erg
{
    State* m_state;

    explicit ParallelForWorker(State* state) noexcept
    : m_state(state)
    {
        m_stealerOwned = false;
    }

    void Run() final
    {
        State* state = m_state;
        state->DrainChunks();
        state->latch.Arrive();
    }
};

// Contiguous bank of caller-owned worker Ergs placed onto the calling Context's bump heap via a
// trailing flexible array: one LIFO bump allocation, zero malloc/free.
//
template<typename State>
struct ParallelForWorkerBank
{
    using Worker = ParallelForWorker<State>;

    size_t m_count;
    Worker m_workers[0];

    ParallelForWorkerBank(State* state, size_t count) noexcept
    : m_count(count)
    {
        for (size_t i = 0; i < count; ++i)
        {
            ::new (&m_workers[i]) Worker(state);
        }
    }

    ~ParallelForWorkerBank()
    {
        for (size_t i = m_count; i > 0; --i)
        {
            m_workers[i - 1].~Worker();
        }
    }
};

struct LatchArrivalGuard
{
    CountdownLatch* m_latch = nullptr;

    explicit LatchArrivalGuard(CountdownLatch* latch) noexcept : m_latch(latch) {}
    LatchArrivalGuard(LatchArrivalGuard const&) = delete;
    LatchArrivalGuard& operator=(LatchArrivalGuard const&) = delete;

    LatchArrivalGuard(LatchArrivalGuard&& other) noexcept
    : m_latch(other.m_latch)
    {
        other.m_latch = nullptr;
    }

    ~LatchArrivalGuard()
    {
        if (m_latch)
        {
            m_latch->Arrive();
        }
    }
};

} // end namespace detail

// Zero-allocation structured data parallelism across a work::Grid.
//
// Splits [begin, end) into chunks of size `grain` and sheds up to min(numChunks - 1, gridSize - 1)
// caller-owned worker Ergs allocated on ctx's LIFO bump heap. Both stolen worker Ergs and ctx
// itself (owner-helping) dynamically claim chunks via a shared atomic index so straggler cores
// never stall completion, then ctx joins all shed workers on a stack-resident CountdownLatch
// before de-bumping the worker bank.
//
// If any chunk throws, remaining unclaimed chunks are skipped, all in-flight workers drain cleanly
// through the latch, and the captured exception is rethrown on ctx. Falls back to a direct inline
// call fn(begin, end) when count <= grain or when ctx's cooperator is not in a multi-shard Grid.
//
template<typename Fn>
inline void ParallelFor(Context* ctx, size_t begin, size_t end, size_t grain, Fn&& fn)
{
    if (end <= begin)
    {
        return;
    }
    if (grain == 0)
    {
        grain = 1;
    }

    const size_t count = end - begin;
    Cooperator* co = ctx->GetCooperator();
    Participation* part = co->m_participation;
    Grid* grid = part ? part->grid : nullptr;
    if (!grid)
    {
        fn(begin, end);
        return;
    }
    if (count <= grain || grid->Size() <= 1 ||
        co->IsShuttingDown() || !part->stealerActive.load(std::memory_order_acquire))
    {
        coop::detail::ThunkScope inThunk;
        fn(begin, end);
        return;
    }

    const size_t numChunks  = (count + grain - 1) / grain;
    const size_t maxPeers   = static_cast<size_t>(grid->Size() - 1);
    const size_t numWorkers = std::min<size_t>(numChunks - 1, maxPeers);

    using State = detail::ParallelForState<decltype((fn))>;
    using Bank  = detail::ParallelForWorkerBank<State>;

    State state(fn, begin, end, grain, numChunks, static_cast<uint32_t>(numWorkers));
    auto bank = ctx->Allocate<Bank>(
        numWorkers * sizeof(typename Bank::Worker), &state, numWorkers);

    size_t shedCount = 0;
    for (size_t i = 0; i < numWorkers; ++i)
    {
        if (grid->ShedErg(part->shard, &bank->m_workers[i]))
        {
            ++shedCount;
        }
        else
        {
            state.latch.Arrive();
        }
    }

    if (shedCount > 0)
    {
        part->doorbell.Release(nullptr, /*schedule=*/false);
        grid->WakeIdlePeers(part->shard, shedCount);
    }

    // Owner-help on ctx inside ThunkScope so chunk bodies observe the same non-suspending morsel
    // contract whether executed by ctx or by a peer stealer.
    //
    {
        coop::detail::ThunkScope inThunk;
        state.DrainChunks();
    }

    state.latch.Wait(ctx);
    state.exceptions.RethrowIfPresent();
}

// Auto-grain overload: targets 4 chunks per Grid participant for load balance under skew.
//
template<typename Fn>
    requires (!std::is_integral_v<std::decay_t<Fn>>)
inline void ParallelFor(Context* ctx, size_t begin, size_t end, Fn&& fn)
{
    if (end <= begin)
    {
        return;
    }
    const size_t count = end - begin;
    Grid* grid = ctx->GetCooperator()->GetGrid();
    const size_t ways = (grid && grid->Size() > 1) ? static_cast<size_t>(grid->Size()) : 1;
    const size_t grain = std::max<size_t>(1, count / (4 * ways));
    ParallelFor(ctx, begin, end, grain, std::forward<Fn>(fn));
}

template<typename Fn>
inline void ParallelFor(size_t begin, size_t end, size_t grain, Fn&& fn)
{
    ParallelFor(Self(), begin, end, grain, std::forward<Fn>(fn));
}

template<typename Fn>
    requires (!std::is_integral_v<std::decay_t<Fn>>)
inline void ParallelFor(size_t begin, size_t end, Fn&& fn)
{
    ParallelFor(Self(), begin, end, std::forward<Fn>(fn));
}

// Structured parallel fan-out of full stackful, blocking/IO-capable Context workers across the
// Grid. Sheds `count - 1` tasks via ShedContext so idle cooperators steal and spawn them on their
// own rings, executes task 0 directly on `ctx`, and joins all tasks via a stack-resident
// CountdownLatch before returning (or rethrowing the first captured exception).
//
template<typename Fn>
inline void ParallelContexts(
    Context* ctx,
    size_t count,
    SpawnConfiguration const& config,
    Fn&& fn)
{
    if (count == 0)
    {
        return;
    }
    if (count == 1)
    {
        fn(ctx, size_t{0});
        return;
    }

    CountdownLatch latch(static_cast<uint32_t>(count - 1));
    detail::ExceptionBox exceptions{};
    auto* fnPtr = &fn;
    size_t launched = 0;

    for (size_t i = 1; i < count; ++i)
    {
        bool guardConstructed = false;
        try
        {
            detail::LatchArrivalGuard pendingGuard(&latch);
            guardConstructed = true;
            ShedContext(config,
                [fnPtr, &exceptions, i, guard = std::move(pendingGuard)](Context* w)
                {
                    (void)guard;
                    if (exceptions.hasException.load(std::memory_order_acquire))
                    {
                        return;
                    }
                    try
                    {
                        (*fnPtr)(w, i);
                    }
                    catch (...)
                    {
                        exceptions.Record(std::current_exception());
                    }
                });
            ++launched;
        }
        catch (...)
        {
            exceptions.Record(std::current_exception());
            if (!guardConstructed)
            {
                latch.Arrive();
            }
            for (size_t rem = i + 1; rem < count; ++rem)
            {
                latch.Arrive();
            }
            break;
        }
    }

    // Wake additional idle peers immediately when multiple context launchers were just shed onto
    // this shard.
    //
    if (Participation* part = ctx->GetCooperator()->m_participation)
    {
        if (launched > 1)
        {
            part->grid->WakeIdlePeers(part->shard, launched);
        }
    }

    if (!exceptions.hasException.load(std::memory_order_acquire))
    {
        try
        {
            fn(ctx, size_t{0});
        }
        catch (...)
        {
            exceptions.Record(std::current_exception());
        }
    }

    latch.Wait(ctx);
    exceptions.RethrowIfPresent();
}

template<typename Fn>
inline void ParallelContexts(Context* ctx, size_t count, Fn&& fn)
{
    ParallelContexts(ctx, count, s_defaultConfiguration, std::forward<Fn>(fn));
}

template<typename Fn>
inline void ParallelContexts(size_t count, SpawnConfiguration const& config, Fn&& fn)
{
    ParallelContexts(Self(), count, config, std::forward<Fn>(fn));
}

template<typename Fn>
inline void ParallelContexts(size_t count, Fn&& fn)
{
    ParallelContexts(Self(), count, s_defaultConfiguration, std::forward<Fn>(fn));
}

// Shed a single run-to-completion computation onto the Grid and cooperatively await its return
// value on `ctx` with zero heap allocations. Both the caller-owned Erg and the CountdownLatch
// live on `ctx`'s stack frame until completion arrives.
//
template<typename R = detail::DeducedAskResult, typename Fn>
inline auto Ask(Context* ctx, Fn&& fn)
    -> std::conditional_t<
        std::is_same_v<R, detail::DeducedAskResult>,
        std::invoke_result_t<Fn&>,
        R>
{
    using Result = std::conditional_t<
        std::is_same_v<R, detail::DeducedAskResult>,
        std::invoke_result_t<Fn&>,
        R>;

    Cooperator* co = ctx->GetCooperator();
    Participation* part = co->m_participation;
    if (!part)
    {
        if constexpr (std::is_void_v<Result>)
        {
            fn();
            return;
        }
        else
        {
            return static_cast<Result>(fn());
        }
    }
    if (co->IsShuttingDown() || !part->stealerActive.load(std::memory_order_acquire))
    {
        coop::detail::ThunkScope inThunk;
        if constexpr (std::is_void_v<Result>)
        {
            fn();
            return;
        }
        else
        {
            return static_cast<Result>(fn());
        }
    }

    using Storage = std::conditional_t<
        std::is_void_v<Result>,
        char,
        std::optional<std::remove_cv_t<Result>>>;

    struct AskErg final : Erg
    {
        decltype((fn))     m_fn;
        Storage            m_result{};
        std::exception_ptr m_exception{};
        CountdownLatch     m_latch{1};

        explicit AskErg(decltype((fn)) f) noexcept
        : m_fn(f)
        {
            m_stealerOwned = false;
        }

        void Run() final
        {
            try
            {
                if constexpr (std::is_void_v<Result>)
                {
                    m_fn();
                }
                else
                {
                    m_result.emplace(static_cast<Result>(m_fn()));
                }
            }
            catch (...)
            {
                m_exception = std::current_exception();
            }
            // Do not touch any member of AskErg after Arrive(): the waiting Context may resume
            // on another core and unwind Ask()'s stack frame immediately.
            //
            m_latch.Arrive();
        }
    };

    AskErg erg(fn);
    if (part->grid->ShedErg(part->shard, &erg))
    {
        part->doorbell.Release(nullptr, /*schedule=*/false);
        part->grid->WakeIdlePeers(part->shard, 1);
        erg.m_latch.Wait(ctx);
    }
    else
    {
        RunErg(&erg);
        erg.m_latch.Wait(ctx);
    }

    if (erg.m_exception)
    {
        std::rethrow_exception(erg.m_exception);
    }
    if constexpr (!std::is_void_v<Result>)
    {
        return std::move(*erg.m_result);
    }
}

template<typename R = detail::DeducedAskResult, typename Fn>
inline auto Ask(Fn&& fn)
    -> std::conditional_t<
        std::is_same_v<R, detail::DeducedAskResult>,
        std::invoke_result_t<Fn&>,
        R>
{
    return Ask<R>(Self(), std::forward<Fn>(fn));
}

} // end namespace work
} // end namespace coop
