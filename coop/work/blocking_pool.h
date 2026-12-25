#pragma once

#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>

#include "coop/context.h"
#include "coop/cooperator.h"
#include "coop/coordinate_with.h"
#include "coop/countdown_latch.h"
#include "coop/self.h"
#include "coop/thunk.h"
#include "coop/work/result.h"

namespace coop
{
namespace work
{

class BlockingPool;

namespace detail
{

enum class BlockingJobState : uint8_t
{
    Queued    = 0,
    Running   = 1,
    Done      = 2,
    Cancelled = 3,
};

struct BlockingJobNode
{
    BlockingJobNode*              m_prev{nullptr};
    BlockingJobNode*              m_next{nullptr};
    void (*m_execute)(BlockingJobNode*) noexcept {nullptr};
    std::atomic<BlockingJobState> m_state{BlockingJobState::Queued};
    bool                          m_enqueued{false};
};

} // end namespace detail

// Opt-in dedicated non-cooperator OS thread pool for unavoidable blocking syscalls and heavy
// synchronous C libraries (e.g. getaddrinfo, metadata syscalls, synchronous FFI/compression/crypto)
// that must never stall an io_uring Cooperator thread and must never migrate fiber stacks.
//
// Idle worker threads sleep on a condition-variable queue (zero CPU burn when idle). Admitted jobs
// live directly on the calling Context's stack frame (intrusive doubly-linked BlockingJobNode +
// aligned reply storage + CountdownLatch completion notification), achieving zero heap allocations
// per offloaded call and stackless wakeup of the origin Context via Cooperator::PushSubmission.
//
class BlockingPool
{
  public:
    explicit BlockingPool(size_t numThreads = 4, char const* namePrefix = "coop-bg");
    ~BlockingPool();

    BlockingPool(BlockingPool const&) = delete;
    BlockingPool& operator=(BlockingPool const&) = delete;
    BlockingPool(BlockingPool&&) = delete;
    BlockingPool& operator=(BlockingPool&&) = delete;

    // Close admission to new jobs, drain all already-admitted jobs to completion, wake all worker
    // threads, and join them. Thread-safe and idempotent.
    //
    void Shutdown() noexcept;

    bool IsShutdown() const noexcept
    {
        return !m_accepting.load(std::memory_order_acquire);
    }

    size_t ThreadCount() const noexcept { return m_numThreads; }

    uint64_t CompletedTasks() const noexcept
    {
        return m_completed.load(std::memory_order_acquire);
    }

    size_t QueuedTasks() const noexcept;

    // Internal intrusive submission hooks used by OffloadBlocking and OffloadBlockingKill.
    //
    bool TryEnqueue(detail::BlockingJobNode* node) noexcept;
    bool TryCancel(detail::BlockingJobNode* node) noexcept;

    void RecordCompletion() noexcept
    {
        m_completed.fetch_add(1, std::memory_order_release);
    }

  private:
    void WorkerLoop(size_t workerIndex) noexcept;

    static constexpr size_t kNamePrefixMax = 16;

    size_t                        m_numThreads{0};
    char                          m_namePrefix[kNamePrefixMax]{};
    std::unique_ptr<std::thread[]> m_threads;

    mutable std::mutex            m_mutex;
    std::condition_variable       m_cv;
    detail::BlockingJobNode*      m_head{nullptr};
    detail::BlockingJobNode*      m_tail{nullptr};
    size_t                        m_queuedCount{0};
    std::atomic<bool>             m_accepting{true};

    std::mutex                    m_joinMutex;
    bool                          m_joined{false};

    alignas(64) std::atomic<uint64_t> m_completed{0};
};

// Offload a blocking callable onto `pool` with zero heap allocations, suspending `ctx` on its own
// Cooperator without stalling the io_uring event loop or migrating `ctx`'s fiber stack.
// Throws `std::runtime_error` if `pool` has already been shut down, and propagates any exception
// thrown by `fn` back onto `ctx`.
//
template<typename R = detail::DeducedResult, typename Fn>
    requires std::is_invocable_v<Fn&>
inline auto OffloadBlocking(Context* ctx, BlockingPool& pool, Fn&& fn)
    -> detail::ResolvedResult<R, Fn>
{
    using Result = detail::ResolvedResult<R, Fn>;
    static_assert(!std::is_reference_v<Result>,
        "OffloadBlocking callable must return void, value, or pointer");

    assert(ctx != nullptr && ctx->GetCooperator() == Cooperator::thread_cooperator);
    coop::detail::AssertNotInThunk();

    struct JobSlot final : detail::BlockingJobNode
    {
        BlockingPool* m_pool;
        std::remove_reference_t<Fn>* m_fn;
        detail::ValueStorage<std::remove_cv_t<Result>> m_result{};
        std::exception_ptr m_exception{};
        CountdownLatch m_latch{1};

        JobSlot(BlockingPool* p, std::remove_reference_t<Fn>& f) noexcept
        : m_pool(p)
        , m_fn(&f)
        {
            m_execute = &JobSlot::Execute;
        }

        static void Execute(detail::BlockingJobNode* base) noexcept
        {
            assert(Cooperator::thread_cooperator == nullptr);
            auto* self = static_cast<JobSlot*>(base);
            try
            {
                if constexpr (std::is_void_v<Result>)
                {
                    (*self->m_fn)();
                    self->m_result.Emplace();
                }
                else
                {
                    self->m_result.Emplace(static_cast<Result>((*self->m_fn)()));
                }
            }
            catch (...)
            {
                self->m_exception = std::current_exception();
            }

            self->m_state.store(detail::BlockingJobState::Done, std::memory_order_release);
            self->m_pool->RecordCompletion();
            // Final touch of JobSlot: waiting Context may resume and unwind its stack immediately.
            //
            self->m_latch.Arrive();
        }
    };

    JobSlot slot(&pool, fn);
    if (!pool.TryEnqueue(&slot))
    {
        throw std::runtime_error("BlockingPool is shut down");
    }

    slot.m_latch.Wait(ctx);

    if (slot.m_exception)
    {
        std::rethrow_exception(slot.m_exception);
    }
    if constexpr (!std::is_void_v<Result>)
    {
        return std::move(slot.m_result).Value();
    }
}

template<typename R = detail::DeducedResult, typename Fn>
    requires std::is_invocable_v<Fn&>
inline auto OffloadBlocking(BlockingPool& pool, Fn&& fn)
    -> detail::ResolvedResult<R, Fn>
{
    Context* ctx = Self();
    assert(ctx != nullptr);
    return OffloadBlocking<R>(ctx, pool, std::forward<Fn>(fn));
}

// Kill- and deadline-aware sibling of OffloadBlocking.
//
// - If `ctx` is already killed or past its deadline, returns `BlockingStatus::Cancelled` (or
//   `BlockingResult<Result>(BlockingStatus::Cancelled)`) immediately without queueing.
// - If `pool` is shut down, returns `BlockingStatus::Refused` without throwing.
// - If `ctx` is killed or times out while the job is still queued (`Queued`), unlinks the job from
//   `pool` in O(1) and returns `Cancelled` immediately without waiting for busy worker threads.
// - If `ctx` is killed or times out after a worker thread has already claimed the job (`Running`),
//   waits cleanly for that worker thread to finish touching stack storage before unwinding `ctx`.
//
template<typename R = detail::DeducedResult, typename Fn>
    requires std::is_invocable_v<Fn&>
inline auto OffloadBlockingKill(Context* ctx, BlockingPool& pool, Fn&& fn)
    -> detail::WorkKillOutcome<detail::ResolvedResult<R, Fn>>
{
    using Result = detail::ResolvedResult<R, Fn>;
    static_assert(!std::is_reference_v<Result>,
        "OffloadBlockingKill callable must return void, value, or pointer");

    assert(ctx != nullptr && ctx->GetCooperator() == Cooperator::thread_cooperator);
    coop::detail::AssertNotInThunk();

    if (coop::detail::KillAwareWaitCancelled(ctx))
    {
        return detail::MakeWorkOutcomeStatus<Result>(WorkStatus::Cancelled);
    }

    struct KillJobSlot final : detail::BlockingJobNode
    {
        BlockingPool* m_pool;
        std::remove_reference_t<Fn>* m_fn;
        detail::WorkKillOutcome<Result> m_outcome{
            detail::MakeWorkOutcomeStatus<Result>(WorkStatus::Cancelled)};
        std::exception_ptr m_exception{};
        CountdownLatch m_latch{1};

        KillJobSlot(BlockingPool* p, std::remove_reference_t<Fn>& f) noexcept
        : m_pool(p)
        , m_fn(&f)
        {
            m_execute = &KillJobSlot::Execute;
        }

        static void OnCancel(void* raw, CountdownLatch::WaitStatus) noexcept
        {
            auto* self = static_cast<KillJobSlot*>(raw);
            if (self->m_pool->TryCancel(self))
            {
                // Unlinked before any worker claimed `self`: retire the single latch arrival now
                // so WaitKill returns immediately even when all worker threads are blocked.
                //
                self->m_latch.Arrive();
            }
        }

        static void Execute(detail::BlockingJobNode* base) noexcept
        {
            assert(Cooperator::thread_cooperator == nullptr);
            auto* self = static_cast<KillJobSlot*>(base);
            try
            {
                if constexpr (std::is_void_v<Result>)
                {
                    (*self->m_fn)();
                    self->m_outcome = WorkStatus::Completed;
                }
                else
                {
                    self->m_outcome.EmplaceCompleted(static_cast<Result>((*self->m_fn)()));
                }
            }
            catch (...)
            {
                self->m_exception = std::current_exception();
            }

            self->m_state.store(detail::BlockingJobState::Done, std::memory_order_release);
            self->m_pool->RecordCompletion();
            // Final touch of KillJobSlot: WaitKill drains this arrival before unwinding stack.
            //
            self->m_latch.Arrive();
        }
    };

    KillJobSlot slot(&pool, fn);
    if (!pool.TryEnqueue(&slot))
    {
        return detail::MakeWorkOutcomeStatus<Result>(WorkStatus::Refused);
    }

    (void)slot.m_latch.WaitKill(ctx, &KillJobSlot::OnCancel, &slot);

    if (slot.m_exception)
    {
        std::rethrow_exception(slot.m_exception);
    }
    return std::move(slot.m_outcome);
}

template<typename R = detail::DeducedResult, typename Fn>
    requires std::is_invocable_v<Fn&>
inline auto OffloadBlockingKill(BlockingPool& pool, Fn&& fn)
    -> detail::WorkKillOutcome<detail::ResolvedResult<R, Fn>>
{
    Context* ctx = Self();
    assert(ctx != nullptr);
    return OffloadBlockingKill<R>(ctx, pool, std::forward<Fn>(fn));
}

} // end namespace work
} // end namespace coop
