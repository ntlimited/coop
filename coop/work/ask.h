#pragma once

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

#include "coop/alloc.h"
#include "coop/context.h"
#include "coop/cooperator.h"
#include "coop/coordinate_with.h"
#include "coop/countdown_latch.h"
#include "coop/self.h"
#include "coop/thunk.h"
#include "coop/work/erg.h"
#include "coop/work/grid.h"
#include "coop/work/result.h"

namespace coop
{
namespace work
{

namespace detail
{

inline constexpr uint8_t kAskExecQueued    = 0;
inline constexpr uint8_t kAskExecRunning   = 1;
inline constexpr uint8_t kAskExecCancelled = 2;

struct SpawnArmedTag {};
struct DeferUnarmedTag {};

// Submit a caller-owned Erg (`erg->m_stealerOwned == false`) to `grid` (or the caller's joined
// Grid when `grid == nullptr`).
//
// - If the calling Cooperator owns a shard of the target Grid, pushes directly to that shard and
//   wakes the local doorbell plus up to one parked peer stealer.
// - If the calling Cooperator is external to an explicit `grid`, injects `erg` onto a live joined
//   participant shard via caller-hosted `injectSlot` (zero heap allocation).
// - Returns true if `erg` was queued asynchronously (caller must wait on its completion latch), or
//   false if no asynchronous target accepted it (caller decides whether to execute inline or report
//   refusal).
//
inline bool TryDispatchCallerErg(
    Context* ctx,
    Grid* grid,
    Erg* erg,
    Grid::ExternalInjectSlot* injectSlot) noexcept
{
    assert(ctx != nullptr && ctx->GetCooperator() == Cooperator::thread_cooperator);
    assert(erg != nullptr && !erg->m_stealerOwned);

    Cooperator* co = ctx->GetCooperator();
    Participation* part = co->m_participation;
    Grid* targetGrid = grid ? grid : (part ? part->grid : nullptr);
    if (!targetGrid)
    {
        return false;
    }

    if (part && part->grid == targetGrid)
    {
        if (co->IsShuttingDown() || !part->stealerActive.load(std::memory_order_acquire))
        {
            return false;
        }
        if (targetGrid->ShedErg(part->shard, erg))
        {
            part->doorbell.Release(nullptr, /*schedule=*/false);
            targetGrid->WakeIdlePeers(part->shard, 1);
            return true;
        }
        return false;
    }

    if (injectSlot && targetGrid->InjectExternalErg(erg, injectSlot))
    {
        return true;
    }
    return false;
}

template<typename Fn>
using AskAllElement = std::conditional_t<
    std::is_void_v<std::invoke_result_t<Fn&>>,
    std::monostate,
    std::remove_cv_t<std::invoke_result_t<Fn&>>>;

} // end namespace detail

// Stack-resident movable, non-copyable RAII handle for an asynchronous run-to-completion compute
// closure offloaded onto a work::Grid with zero heap allocations.
//
// Lifecycle:
//   - Default-constructed (`Empty`): inert placeholder slot (e.g. inside `std::array<Task<Fn>, K>`).
//   - `DeferTask([grid,] fn)` (`Deferred`): holds `fn` without publishing an Erg pointer yet; may
//     be moved freely into stack arrays or local variables and then started via `Start([ctx])` or
//     `StartBatch([ctx,] span)`.
//   - `SpawnTask([ctx,] [grid,] fn)` (`Armed`): sheds onto Grid immediately at construction (relying
//     on C++17/20 guaranteed prvalue copy elision).
//   - `Await([ctx])` / `Join([ctx])` (or kill-aware `AwaitKill([ctx])` / `JoinKill([ctx])`):
//     cooperatively suspends the calling Context until completion, propagates any thrown exception
//     via `std::exception_ptr`, and moves out the result.
//   - `~Task()`: if still armed on scope exit (for example during exception unwinding of a sibling
//     task), best-effort cancels queued execution and unconditionally drains any in-flight stealer
//     before unwinding stack storage.
//
template<typename Fn>
class Task
{
    static_assert(!std::is_reference_v<Fn>, "Task must own a decayed callable type");
    static_assert(std::is_invocable_v<Fn&>, "Task callable must be invocable with no arguments");

  public:
    using Result = std::invoke_result_t<Fn&>;
    static_assert(!std::is_reference_v<Result>,
        "Task callable must return void, value, or pointer");

    Task() noexcept
    : m_erg(this)
    {
    }

    Task(detail::DeferUnarmedTag, Grid* grid, Fn&& fn)
    : m_erg(this)
    , m_grid(grid)
    , m_phase(Phase::Deferred)
    {
        m_fn.Emplace(std::move(fn));
    }

    Task(detail::DeferUnarmedTag, Grid* grid, Fn const& fn)
    : m_erg(this)
    , m_grid(grid)
    , m_phase(Phase::Deferred)
    {
        m_fn.Emplace(fn);
    }

    template<typename Callable>
    Task(detail::SpawnArmedTag, Context* ctx, Grid* grid, Callable&& fn)
    : m_erg(this)
    , m_grid(grid)
    , m_phase(Phase::Deferred)
    {
        m_fn.Emplace(std::forward<Callable>(fn));
        Start(ctx);
    }

    Task(Task const&) = delete;
    Task& operator=(Task const&) = delete;

    Task(Task&& other) noexcept(
        std::is_nothrow_move_constructible_v<Fn> &&
        (std::is_void_v<Result> || std::is_nothrow_move_constructible_v<Result>))
    : m_erg(this)
    {
        MoveFrom(std::move(other));
    }

    Task& operator=(Task&& other) noexcept(
        std::is_nothrow_move_constructible_v<Fn> &&
        (std::is_void_v<Result> || std::is_nothrow_move_constructible_v<Result>))
    {
        if (this != &other)
        {
            CancelAndDrainIfArmed();
            ClearPayload();
            MoveFrom(std::move(other));
        }
        return *this;
    }

    ~Task()
    {
        CancelAndDrainIfArmed();
    }

    bool IsEmpty() const noexcept { return m_phase == Phase::Empty; }
    bool IsDeferred() const noexcept { return m_phase == Phase::Deferred; }
    bool IsArmed() const noexcept { return m_phase == Phase::Armed; }

    bool IsReady() const noexcept
    {
        return m_phase == Phase::Drained ||
               (m_phase == Phase::Armed && m_latch.IsReady());
    }

    // Arm and shed a deferred Task onto its target Grid (or run inline when no Grid is active or
    // the local shard is full).
    //
    void Start(Context* ctx)
    {
        assert(ctx != nullptr && ctx->GetCooperator() == Cooperator::thread_cooperator);
        assert(m_phase == Phase::Deferred);
        coop::detail::AssertNotInThunk();

        m_ownerCtx = ctx;
        m_completed = false;
        m_execState.store(detail::kAskExecQueued, std::memory_order_relaxed);
        m_latch.Reset(1);
        m_phase = Phase::Armed;

        if (!detail::TryDispatchCallerErg(ctx, m_grid, &m_erg, &m_injectSlot))
        {
            RunErg(&m_erg);
            m_phase = Phase::Drained;
        }
    }

    void Start()
    {
        Context* ctx = Self();
        assert(ctx != nullptr);
        Start(ctx);
    }

    // Cooperatively await completion and return the result (or rethrow any exception thrown by fn).
    //
    Result Await(Context* ctx)
    {
        assert(ctx != nullptr && ctx->GetCooperator() == Cooperator::thread_cooperator);
        assert(m_phase == Phase::Deferred || m_phase == Phase::Armed || m_phase == Phase::Drained);
        coop::detail::AssertNotInThunk();

        if (m_phase == Phase::Deferred)
        {
            Start(ctx);
        }
        if (m_phase == Phase::Armed)
        {
            m_latch.Wait(ctx);
            m_phase = Phase::Drained;
        }

        m_phase = Phase::Consumed;
        if (m_exception)
        {
            std::rethrow_exception(m_exception);
        }
        assert(m_completed);
        if constexpr (!std::is_void_v<Result>)
        {
            return std::move(m_result).Value();
        }
    }

    Result Await()
    {
        Context* ctx = Self();
        assert(ctx != nullptr);
        return Await(ctx);
    }

    Result Join(Context* ctx) { return Await(ctx); }
    Result Join() { return Await(); }

    // Kill- and deadline-aware await. If `ctx` is killed or exceeds its deadline before a stealer
    // claims this Task, skips executing `fn`, drains safely before stack unwind, and returns
    // `AskStatus::Cancelled` (or `AskResult<Result>(AskStatus::Cancelled)`). If a stealer already
    // claimed the Task, waits until the stealer finishes touching stack storage and returns the
    // completed outcome (or rethrows any captured exception).
    //
    detail::WorkKillOutcome<Result> AwaitKill(Context* ctx)
    {
        assert(ctx != nullptr && ctx->GetCooperator() == Cooperator::thread_cooperator);
        assert(m_phase == Phase::Deferred || m_phase == Phase::Armed || m_phase == Phase::Drained);
        coop::detail::AssertNotInThunk();

        if (m_phase == Phase::Deferred)
        {
            if (coop::detail::KillAwareWaitCancelled(ctx))
            {
                m_phase = Phase::Consumed;
                return detail::MakeWorkOutcomeStatus<Result>(WorkStatus::Cancelled);
            }
            m_ownerCtx = ctx;
            m_completed = false;
            m_execState.store(detail::kAskExecQueued, std::memory_order_relaxed);
            m_latch.Reset(1);
            m_phase = Phase::Armed;

            Cooperator* co = ctx->GetCooperator();
            Participation* part = co->m_participation;
            Grid* targetGrid = m_grid ? m_grid : (part ? part->grid : nullptr);
            if (!detail::TryDispatchCallerErg(ctx, m_grid, &m_erg, &m_injectSlot))
            {
                if (targetGrid && targetGrid->JoinedCount() > 0 &&
                    (!part || part->grid != targetGrid))
                {
                    m_latch.Reset(0);
                    m_phase = Phase::Consumed;
                    return detail::MakeWorkOutcomeStatus<Result>(WorkStatus::Refused);
                }
                RunErg(&m_erg);
                m_phase = Phase::Drained;
            }
        }

        if (m_phase == Phase::Armed)
        {
            (void)m_latch.WaitKill(ctx, &Task::OnCancel, this);
            m_phase = Phase::Drained;
        }

        m_phase = Phase::Consumed;
        if (m_exception)
        {
            std::rethrow_exception(m_exception);
        }
        if (!m_completed)
        {
            return detail::MakeWorkOutcomeStatus<Result>(WorkStatus::Cancelled);
        }
        if constexpr (std::is_void_v<Result>)
        {
            return WorkStatus::Completed;
        }
        else
        {
            AskResult<Result> out;
            out.EmplaceCompleted(std::move(m_result).Value());
            return out;
        }
    }

    detail::WorkKillOutcome<Result> AwaitKill()
    {
        Context* ctx = Self();
        assert(ctx != nullptr);
        return AwaitKill(ctx);
    }

    detail::WorkKillOutcome<Result> JoinKill(Context* ctx) { return AwaitKill(ctx); }
    detail::WorkKillOutcome<Result> JoinKill() { return AwaitKill(); }

  private:
    template<typename T>
    friend void StartBatch(Context* ctx, std::span<Task<T>> tasks);

    enum class Phase : uint8_t
    {
        Empty    = 0,
        Deferred = 1,
        Armed    = 2,
        Drained  = 3,
        Consumed = 4,
    };

    struct TaskErg final : Erg
    {
        Task* m_owner;

        explicit TaskErg(Task* owner) noexcept
        : m_owner(owner)
        {
            m_stealerOwned = false;
        }

        void Run() final
        {
            Task* self = m_owner;
            uint8_t expected = detail::kAskExecQueued;
            if (self->m_execState.compare_exchange_strong(
                    expected,
                    detail::kAskExecRunning,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire))
            {
                try
                {
                    if constexpr (std::is_void_v<Result>)
                    {
                        self->m_fn.Value()();
                        self->m_result.Emplace();
                        self->m_completed = true;
                    }
                    else
                    {
                        self->m_result.Emplace(self->m_fn.Value()());
                        self->m_completed = true;
                    }
                }
                catch (...)
                {
                    self->m_exception = std::current_exception();
                    self->m_completed = true;
                }
            }
            // Final touch of Task / TaskErg: the awaiting Context may unwind immediately on Arrive.
            //
            self->m_latch.Arrive();
        }
    };

    static void OnCancel(void* raw, CountdownLatch::WaitStatus) noexcept
    {
        static_cast<Task*>(raw)->TryMarkCancelled();
    }

    bool TryMarkCancelled() noexcept
    {
        uint8_t expected = detail::kAskExecQueued;
        return m_execState.compare_exchange_strong(
            expected,
            detail::kAskExecCancelled,
            std::memory_order_acq_rel,
            std::memory_order_acquire);
    }

    void CancelAndDrainIfArmed() noexcept
    {
        if (m_phase != Phase::Armed)
        {
            return;
        }
        (void)TryMarkCancelled();
        Context* waitCtx = Self();
        if (!waitCtx)
        {
            waitCtx = m_ownerCtx;
        }
        assert(waitCtx != nullptr && waitCtx->GetCooperator() == Cooperator::thread_cooperator);
        m_latch.Wait(waitCtx);
        m_phase = Phase::Drained;
    }

    void ClearPayload() noexcept
    {
        m_result.Reset();
        m_exception = nullptr;
        m_fn.Reset();
        m_grid = nullptr;
        m_ownerCtx = nullptr;
        m_completed = false;
        m_phase = Phase::Empty;
    }

    void MoveFrom(Task&& other)
    {
        if (other.m_phase == Phase::Empty || other.m_phase == Phase::Consumed)
        {
            m_phase = other.m_phase;
            other.ClearPayload();
            return;
        }

        if (other.m_phase == Phase::Deferred)
        {
            m_grid = other.m_grid;
            m_fn = std::move(other.m_fn);
            m_phase = Phase::Deferred;
            other.ClearPayload();
            return;
        }

        // If `other` was already published onto a Grid shard at `&other.m_erg`, drain its Erg
        // before `other`'s storage is vacated so no stealer ever observes a moved-from address.
        //
        if (other.m_phase == Phase::Armed)
        {
            Context* waitCtx = Self();
            if (!waitCtx)
            {
                waitCtx = other.m_ownerCtx;
            }
            assert(waitCtx != nullptr && waitCtx->GetCooperator() == Cooperator::thread_cooperator);
            other.m_latch.Wait(waitCtx);
            other.m_phase = Phase::Drained;
        }

        m_grid = other.m_grid;
        m_ownerCtx = other.m_ownerCtx;
        m_fn = std::move(other.m_fn);
        m_result = std::move(other.m_result);
        m_exception = std::move(other.m_exception);
        m_completed = other.m_completed;
        m_phase = Phase::Drained;
        other.ClearPayload();
    }

    TaskErg                     m_erg;
    Grid::ExternalInjectSlot    m_injectSlot{};
    CountdownLatch              m_latch{0};
    Grid*                       m_grid{nullptr};
    Context*                    m_ownerCtx{nullptr};
    detail::ValueStorage<Fn>    m_fn{};
    detail::ValueStorage<std::remove_cv_t<Result>> m_result{};
    std::exception_ptr          m_exception{};
    std::atomic<uint8_t>        m_execState{detail::kAskExecQueued};
    bool                        m_completed{false};
    Phase                       m_phase{Phase::Empty};
};

// Construct an unarmed stack-resident Task bound to `grid` (or the calling cooperator's Grid).
// Call `Start([ctx])` or `StartBatch([ctx,] span)` once the Task sits at its final stack slot.
//
template<typename Fn>
    requires std::is_invocable_v<std::decay_t<Fn>&>
[[nodiscard]] inline Task<std::decay_t<Fn>> DeferTask(Grid& grid, Fn&& fn)
{
    return Task<std::decay_t<Fn>>(detail::DeferUnarmedTag{}, &grid, std::forward<Fn>(fn));
}

template<typename Fn>
    requires std::is_invocable_v<std::decay_t<Fn>&>
[[nodiscard]] inline Task<std::decay_t<Fn>> DeferTask(Fn&& fn)
{
    return Task<std::decay_t<Fn>>(detail::DeferUnarmedTag{}, nullptr, std::forward<Fn>(fn));
}

// Construct and immediately shed a stack-resident Task onto `grid` (or the calling cooperator's
// Grid). Guaranteed C++17/20 copy elision constructs the Task directly in the caller's frame.
//
template<typename Fn>
    requires std::is_invocable_v<std::decay_t<Fn>&>
[[nodiscard]] inline Task<std::decay_t<Fn>> SpawnTask(Context* ctx, Grid& grid, Fn&& fn)
{
    return Task<std::decay_t<Fn>>(detail::SpawnArmedTag{}, ctx, &grid, std::forward<Fn>(fn));
}

template<typename Fn>
    requires std::is_invocable_v<std::decay_t<Fn>&>
[[nodiscard]] inline Task<std::decay_t<Fn>> SpawnTask(Grid& grid, Fn&& fn)
{
    Context* ctx = Self();
    assert(ctx != nullptr);
    return Task<std::decay_t<Fn>>(detail::SpawnArmedTag{}, ctx, &grid, std::forward<Fn>(fn));
}

template<typename Fn>
    requires std::is_invocable_v<std::decay_t<Fn>&>
[[nodiscard]] inline Task<std::decay_t<Fn>> SpawnTask(Context* ctx, Fn&& fn)
{
    return Task<std::decay_t<Fn>>(detail::SpawnArmedTag{}, ctx, nullptr, std::forward<Fn>(fn));
}

template<typename Fn>
    requires std::is_invocable_v<std::decay_t<Fn>&>
[[nodiscard]] inline Task<std::decay_t<Fn>> SpawnTask(Fn&& fn)
{
    Context* ctx = Self();
    assert(ctx != nullptr);
    return Task<std::decay_t<Fn>>(detail::SpawnArmedTag{}, ctx, nullptr, std::forward<Fn>(fn));
}

// Arm and shed a span of deferred stack-resident Tasks in a single batch, coalescing doorbell and
// peer-stealer wakeups into a single WakeIdlePeers barrier for tasks targeting the caller's Grid.
//
template<typename Fn>
inline void StartBatch(Context* ctx, std::span<Task<Fn>> tasks)
{
    assert(ctx != nullptr && ctx->GetCooperator() == Cooperator::thread_cooperator);
    coop::detail::AssertNotInThunk();

    if (tasks.empty())
    {
        return;
    }

    Cooperator* co = ctx->GetCooperator();
    Participation* part = co->m_participation;
    size_t localShedCount = 0;

    for (Task<Fn>& task : tasks)
    {
        assert(task.m_phase == Task<Fn>::Phase::Deferred);
        Grid* targetGrid = task.m_grid ? task.m_grid : (part ? part->grid : nullptr);

        task.m_ownerCtx = ctx;
        task.m_completed = false;
        task.m_execState.store(detail::kAskExecQueued, std::memory_order_relaxed);
        task.m_latch.Reset(1);
        task.m_phase = Task<Fn>::Phase::Armed;

        if (targetGrid && part && part->grid == targetGrid)
        {
            if (targetGrid->ShedErg(part->shard, &task.m_erg))
            {
                ++localShedCount;
            }
            else
            {
                if (localShedCount > 0)
                {
                    part->doorbell.Release(nullptr, /*schedule=*/false);
                    part->grid->WakeIdlePeers(part->shard, localShedCount);
                    localShedCount = 0;
                }
                RunErg(&task.m_erg);
                task.m_phase = Task<Fn>::Phase::Drained;
            }
        }
        else if (targetGrid && targetGrid->InjectExternalErg(&task.m_erg, &task.m_injectSlot))
        {
        }
        else
        {
            if (localShedCount > 0 && part)
            {
                part->doorbell.Release(nullptr, /*schedule=*/false);
                part->grid->WakeIdlePeers(part->shard, localShedCount);
                localShedCount = 0;
            }
            RunErg(&task.m_erg);
            task.m_phase = Task<Fn>::Phase::Drained;
        }
    }

    if (localShedCount > 0 && part)
    {
        part->doorbell.Release(nullptr, /*schedule=*/false);
        part->grid->WakeIdlePeers(part->shard, localShedCount);
    }
}

template<typename Fn>
inline void StartBatch(std::span<Task<Fn>> tasks)
{
    Context* ctx = Self();
    assert(ctx != nullptr);
    StartBatch(ctx, tasks);
}

namespace detail
{

template<typename R, typename Fn>
inline auto AskImpl(Context* ctx, Grid* grid, Fn&& fn)
    -> ResolvedResult<R, Fn>
{
    using Result = ResolvedResult<R, Fn>;
    static_assert(!std::is_reference_v<Result>,
        "Ask callable must return void, value, or pointer");

    assert(ctx != nullptr && ctx->GetCooperator() == Cooperator::thread_cooperator);
    coop::detail::AssertNotInThunk();

    Cooperator* co = ctx->GetCooperator();
    Participation* part = co->m_participation;
    Grid* targetGrid = grid ? grid : (part ? part->grid : nullptr);
    if (!targetGrid)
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

    struct AskSlot final : Erg
    {
        std::remove_reference_t<Fn>* m_fn;
        ValueStorage<std::remove_cv_t<Result>> m_result{};
        std::exception_ptr m_exception{};
        CountdownLatch m_latch{1};
        Grid::ExternalInjectSlot m_inject{};

        explicit AskSlot(std::remove_reference_t<Fn>& f) noexcept
        : m_fn(&f)
        {
            m_stealerOwned = false;
        }

        void Run() final
        {
            try
            {
                if constexpr (std::is_void_v<Result>)
                {
                    (*m_fn)();
                    m_result.Emplace();
                }
                else
                {
                    m_result.Emplace(static_cast<Result>((*m_fn)()));
                }
            }
            catch (...)
            {
                m_exception = std::current_exception();
            }
            // Do not touch any member of AskSlot after Arrive(): the waiting Context may resume
            // on another core and unwind Ask()'s stack frame immediately.
            //
            m_latch.Arrive();
        }
    };

    AskSlot slot(fn);
    if (TryDispatchCallerErg(ctx, targetGrid, &slot, &slot.m_inject))
    {
        slot.m_latch.Wait(ctx);
    }
    else
    {
        RunErg(&slot);
    }

    if (slot.m_exception)
    {
        std::rethrow_exception(slot.m_exception);
    }
    if constexpr (!std::is_void_v<Result>)
    {
        return std::move(slot.m_result).Value();
    }
}

template<typename R, typename Fn>
inline auto AskKillImpl(Context* ctx, Grid* grid, Fn&& fn)
    -> WorkKillOutcome<ResolvedResult<R, Fn>>
{
    using Result = ResolvedResult<R, Fn>;
    static_assert(!std::is_reference_v<Result>,
        "AskKill callable must return void, value, or pointer");

    assert(ctx != nullptr && ctx->GetCooperator() == Cooperator::thread_cooperator);
    coop::detail::AssertNotInThunk();

    if (coop::detail::KillAwareWaitCancelled(ctx))
    {
        return MakeWorkOutcomeStatus<Result>(WorkStatus::Cancelled);
    }

    Cooperator* co = ctx->GetCooperator();
    Participation* part = co->m_participation;
    Grid* targetGrid = grid ? grid : (part ? part->grid : nullptr);
    if (!targetGrid)
    {
        coop::detail::ThunkScope inThunk;
        if constexpr (std::is_void_v<Result>)
        {
            fn();
            return WorkStatus::Completed;
        }
        else
        {
            AskResult<Result> res;
            res.EmplaceCompleted(static_cast<Result>(fn()));
            return res;
        }
    }

    struct AskKillSlot final : Erg
    {
        std::remove_reference_t<Fn>* m_fn;
        std::atomic<uint8_t> m_state{kAskExecQueued};
        WorkKillOutcome<Result> m_outcome{MakeWorkOutcomeStatus<Result>(WorkStatus::Cancelled)};
        std::exception_ptr m_exception{};
        CountdownLatch m_latch{1};
        Grid::ExternalInjectSlot m_inject{};

        explicit AskKillSlot(std::remove_reference_t<Fn>& f) noexcept
        : m_fn(&f)
        {
            m_stealerOwned = false;
        }

        static void OnCancel(void* raw, CountdownLatch::WaitStatus) noexcept
        {
            auto* self = static_cast<AskKillSlot*>(raw);
            uint8_t expected = kAskExecQueued;
            (void)self->m_state.compare_exchange_strong(
                expected,
                kAskExecCancelled,
                std::memory_order_acq_rel,
                std::memory_order_acquire);
        }

        void Run() final
        {
            uint8_t expected = kAskExecQueued;
            if (m_state.compare_exchange_strong(
                    expected,
                    kAskExecRunning,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire))
            {
                try
                {
                    if constexpr (std::is_void_v<Result>)
                    {
                        (*m_fn)();
                        m_outcome = WorkStatus::Completed;
                    }
                    else
                    {
                        m_outcome.EmplaceCompleted(static_cast<Result>((*m_fn)()));
                    }
                }
                catch (...)
                {
                    m_exception = std::current_exception();
                }
            }
            // Final touch of AskKillSlot: WaitKill drains this arrival before stack unwind.
            //
            m_latch.Arrive();
        }
    };

    AskKillSlot slot(fn);
    if (TryDispatchCallerErg(ctx, targetGrid, &slot, &slot.m_inject))
    {
        (void)slot.m_latch.WaitKill(ctx, &AskKillSlot::OnCancel, &slot);
    }
    else if (targetGrid->JoinedCount() > 0 && (!part || part->grid != targetGrid))
    {
        return MakeWorkOutcomeStatus<Result>(WorkStatus::Refused);
    }
    else
    {
        RunErg(&slot);
    }

    if (slot.m_exception)
    {
        std::rethrow_exception(slot.m_exception);
    }
    return std::move(slot.m_outcome);
}

template<typename Fn0, typename... Fns>
inline auto AskAllImpl(Context* ctx, Grid* grid, Fn0&& fn0, Fns&&... rest)
{
    assert(ctx != nullptr && ctx->GetCooperator() == Cooperator::thread_cooperator);
    coop::detail::AssertNotInThunk();

    constexpr bool kAllVoid =
        std::is_void_v<std::invoke_result_t<Fn0&>> &&
        (std::is_void_v<std::invoke_result_t<Fns&>> && ...);

    if constexpr (sizeof...(Fns) == 0)
    {
        if constexpr (kAllVoid)
        {
            AskImpl<DeducedResult>(ctx, grid, std::forward<Fn0>(fn0));
            return;
        }
        else
        {
            return std::tuple<AskAllElement<Fn0>>(
                AskImpl<DeducedResult>(ctx, grid, std::forward<Fn0>(fn0)));
        }
    }
    else
    {
        std::tuple<Task<std::decay_t<Fns>>...> tailTasks{
            Task<std::decay_t<Fns>>(DeferUnarmedTag{}, grid, std::forward<Fns>(rest))...};

        Cooperator* co = ctx->GetCooperator();
        Participation* part = co->m_participation;
        Grid* targetGrid = grid ? grid : (part ? part->grid : nullptr);
        const bool ownerMember = (targetGrid != nullptr && part != nullptr && part->grid == targetGrid);

        std::apply([&](auto&... t)
        {
            (t.Start(ctx), ...);
        }, tailTasks);

        if (ownerMember && sizeof...(Fns) > 1)
        {
            targetGrid->WakeIdlePeers(part->shard, sizeof...(Fns));
        }

        using R0 = std::invoke_result_t<Fn0&>;
        ValueStorage<AskAllElement<Fn0>> headOut{};
        std::exception_ptr firstErr{};

        // Owner-help on fn0 inside ThunkScope while peer stealers execute tailTasks in parallel.
        //
        try
        {
            coop::detail::ThunkScope inThunk;
            if constexpr (std::is_void_v<R0>)
            {
                fn0();
                headOut.Emplace(std::monostate{});
            }
            else
            {
                headOut.Emplace(fn0());
            }
        }
        catch (...)
        {
            firstErr = std::current_exception();
        }

        std::tuple<ValueStorage<AskAllElement<Fns>>...> tailOuts{};
        auto awaitOne = [&](auto& task, auto& outSlot)
        {
            using TaskResult = typename std::decay_t<decltype(task)>::Result;
            try
            {
                if constexpr (std::is_void_v<TaskResult>)
                {
                    task.Await(ctx);
                    outSlot.Emplace(std::monostate{});
                }
                else
                {
                    outSlot.Emplace(task.Await(ctx));
                }
            }
            catch (...)
            {
                if (!firstErr)
                {
                    firstErr = std::current_exception();
                }
            }
        };

        [&]<size_t... Is>(std::index_sequence<Is...>)
        {
            (awaitOne(std::get<Is>(tailTasks), std::get<Is>(tailOuts)), ...);
        }(std::index_sequence_for<Fns...>{});

        if (firstErr)
        {
            std::rethrow_exception(firstErr);
        }

        if constexpr (kAllVoid)
        {
            return;
        }
        else
        {
            return [&]<size_t... Is>(std::index_sequence<Is...>)
            {
                return std::tuple<AskAllElement<Fn0>, AskAllElement<Fns>...>(
                    std::move(headOut).Value(),
                    std::move(std::get<Is>(tailOuts)).Value()...);
            }(std::index_sequence_for<Fns...>{});
        }
    }
}

template<typename Out, typename IndexedFn>
inline void ParallelMapImpl(Context* ctx, Grid* grid, std::span<Out> out, IndexedFn&& fn)
{
    static_assert(std::is_invocable_v<IndexedFn&, size_t>,
        "ParallelMap / AskBatch callable must accept (size_t index)");
    assert(ctx != nullptr && ctx->GetCooperator() == Cooperator::thread_cooperator);
    coop::detail::AssertNotInThunk();

    const size_t count = out.size();
    if (count == 0)
    {
        return;
    }

    Cooperator* co = ctx->GetCooperator();
    Participation* part = co->m_participation;
    Grid* targetGrid = grid ? grid : (part ? part->grid : nullptr);

    if (!targetGrid || targetGrid->Size() <= 1 || count == 1)
    {
        AskImpl<void>(ctx, targetGrid, [&]
        {
            for (size_t i = 0; i < count; ++i)
            {
                out[i] = static_cast<Out>(fn(i));
            }
        });
        return;
    }

    // If called from an external non-participating cooperator, hop into targetGrid once via Ask
    // and fan out across targetGrid's participants with zero heap allocation.
    //
    if (!part || part->grid != targetGrid)
    {
        const size_t ways = static_cast<size_t>(targetGrid->Size());
        const size_t grain = std::max<size_t>(1, count / (4 * ways));
        const size_t numChunks = (count + grain - 1) / grain;
        std::atomic<size_t> nextChunk{0};
        std::atomic<bool> hasErr{false};
        std::atomic_flag errLock = ATOMIC_FLAG_INIT;
        std::exception_ptr errPtr{};

        auto drain = [&]() noexcept
        {
            while (!hasErr.load(std::memory_order_acquire))
            {
                const size_t chunk = nextChunk.fetch_add(1, std::memory_order_relaxed);
                if (chunk >= numChunks)
                {
                    break;
                }
                const size_t b = chunk * grain;
                const size_t e = std::min(count, b + grain);
                try
                {
                    for (size_t i = b; i < e; ++i)
                    {
                        out[i] = static_cast<Out>(fn(i));
                    }
                }
                catch (...)
                {
                    hasErr.store(true, std::memory_order_release);
                    while (errLock.test_and_set(std::memory_order_acquire)) {}
                    if (!errPtr)
                    {
                        errPtr = std::current_exception();
                    }
                    errLock.clear(std::memory_order_release);
                    break;
                }
            }
        };

        const size_t numWorkers = std::min<size_t>(numChunks, ways);
        struct ExtWorker final : Erg
        {
            decltype(drain)* m_drain;
            CountdownLatch*  m_latch;
            Grid::ExternalInjectSlot m_inject{};

            ExtWorker(decltype(drain)* d, CountdownLatch* l) noexcept
            : m_drain(d)
            , m_latch(l)
            {
                m_stealerOwned = false;
            }

            void Run() final
            {
                (*m_drain)();
                m_latch->Arrive();
            }
        };

        struct ExtBank
        {
            size_t m_count;
            ExtWorker m_workers[0];

            ExtBank(decltype(drain)* d, CountdownLatch* l, size_t n) noexcept
            : m_count(n)
            {
                for (size_t i = 0; i < n; ++i)
                {
                    ::new (&m_workers[i]) ExtWorker(d, l);
                }
            }

            ~ExtBank()
            {
                for (size_t i = m_count; i > 0; --i)
                {
                    m_workers[i - 1].~ExtWorker();
                }
            }
        };

        CountdownLatch latch(static_cast<uint32_t>(numWorkers));
        auto bank = ctx->Allocate<ExtBank>(
            numWorkers * sizeof(ExtWorker), &drain, &latch, numWorkers);
        for (size_t i = 0; i < numWorkers; ++i)
        {
            if (!targetGrid->InjectExternalErg(&bank->m_workers[i], &bank->m_workers[i].m_inject))
            {
                latch.Arrive();
            }
        }
        {
            coop::detail::ThunkScope inThunk;
            drain();
        }
        latch.Wait(ctx);
        if (errPtr)
        {
            std::rethrow_exception(errPtr);
        }
        return;
    }

    // Participating cooperator fast path: owner-help + bump-allocated worker Ergs on targetGrid.
    //
    const size_t ways = static_cast<size_t>(targetGrid->Size());
    const size_t grain = std::max<size_t>(1, count / (4 * ways));
    const size_t numChunks = (count + grain - 1) / grain;
    if (numChunks <= 1)
    {
        coop::detail::ThunkScope inThunk;
        for (size_t i = 0; i < count; ++i)
        {
            out[i] = static_cast<Out>(fn(i));
        }
        return;
    }

    const size_t numWorkers = std::min<size_t>(numChunks - 1, ways - 1);
    std::atomic<size_t> nextChunk{0};
    std::atomic<bool> hasErr{false};
    std::atomic_flag errLock = ATOMIC_FLAG_INIT;
    std::exception_ptr errPtr{};
    CountdownLatch latch(static_cast<uint32_t>(numWorkers));

    auto drain = [&]() noexcept
    {
        while (!hasErr.load(std::memory_order_acquire))
        {
            const size_t chunk = nextChunk.fetch_add(1, std::memory_order_relaxed);
            if (chunk >= numChunks)
            {
                break;
            }
            const size_t b = chunk * grain;
            const size_t e = std::min(count, b + grain);
            try
            {
                for (size_t i = b; i < e; ++i)
                {
                    out[i] = static_cast<Out>(fn(i));
                }
            }
            catch (...)
            {
                hasErr.store(true, std::memory_order_release);
                while (errLock.test_and_set(std::memory_order_acquire)) {}
                if (!errPtr)
                {
                    errPtr = std::current_exception();
                }
                errLock.clear(std::memory_order_release);
                break;
            }
        }
    };

    struct MapWorker final : Erg
    {
        decltype(drain)* m_drain;
        CountdownLatch*  m_latch;

        MapWorker(decltype(drain)* d, CountdownLatch* l) noexcept
        : m_drain(d)
        , m_latch(l)
        {
            m_stealerOwned = false;
        }

        void Run() final
        {
            (*m_drain)();
            m_latch->Arrive();
        }
    };

    struct MapBank
    {
        size_t m_count;
        MapWorker m_workers[0];

        MapBank(decltype(drain)* d, CountdownLatch* l, size_t n) noexcept
        : m_count(n)
        {
            for (size_t i = 0; i < n; ++i)
            {
                ::new (&m_workers[i]) MapWorker(d, l);
            }
        }

        ~MapBank()
        {
            for (size_t i = m_count; i > 0; --i)
            {
                m_workers[i - 1].~MapWorker();
            }
        }
    };

    auto bank = ctx->Allocate<MapBank>(
        numWorkers * sizeof(MapWorker), &drain, &latch, numWorkers);

    size_t shedCount = 0;
    for (size_t i = 0; i < numWorkers; ++i)
    {
        if (targetGrid->ShedErg(part->shard, &bank->m_workers[i]))
        {
            ++shedCount;
        }
        else
        {
            latch.Arrive();
        }
    }
    if (shedCount > 0)
    {
        part->doorbell.Release(nullptr, /*schedule=*/false);
        targetGrid->WakeIdlePeers(part->shard, shedCount);
    }

    {
        coop::detail::ThunkScope inThunk;
        drain();
    }

    latch.Wait(ctx);
    if (errPtr)
    {
        std::rethrow_exception(errPtr);
    }
}

} // end namespace detail

// ---------------------------------------------------------------------------
// coop::work::Ask -- zero-allocation load-balanced cross-core RPC over Grid
// ---------------------------------------------------------------------------

template<typename R = detail::DeducedResult, typename Fn>
    requires std::is_invocable_v<Fn&>
inline auto Ask(Context* ctx, Grid& grid, Fn&& fn)
    -> detail::ResolvedResult<R, Fn>
{
    return detail::AskImpl<R>(ctx, &grid, std::forward<Fn>(fn));
}

template<typename R = detail::DeducedResult, typename Fn>
    requires std::is_invocable_v<Fn&>
inline auto Ask(Grid& grid, Fn&& fn)
    -> detail::ResolvedResult<R, Fn>
{
    Context* ctx = Self();
    assert(ctx != nullptr);
    return detail::AskImpl<R>(ctx, &grid, std::forward<Fn>(fn));
}

template<typename R = detail::DeducedResult, typename Fn>
    requires std::is_invocable_v<Fn&>
inline auto Ask(Context* ctx, Fn&& fn)
    -> detail::ResolvedResult<R, Fn>
{
    return detail::AskImpl<R>(ctx, nullptr, std::forward<Fn>(fn));
}

template<typename R = detail::DeducedResult, typename Fn>
    requires std::is_invocable_v<Fn&>
inline auto Ask(Fn&& fn)
    -> detail::ResolvedResult<R, Fn>
{
    Context* ctx = Self();
    assert(ctx != nullptr);
    return detail::AskImpl<R>(ctx, nullptr, std::forward<Fn>(fn));
}

// ---------------------------------------------------------------------------
// coop::work::AskKill -- kill- and deadline-aware sibling of Ask
// ---------------------------------------------------------------------------

template<typename R = detail::DeducedResult, typename Fn>
    requires std::is_invocable_v<Fn&>
inline auto AskKill(Context* ctx, Grid& grid, Fn&& fn)
    -> detail::WorkKillOutcome<detail::ResolvedResult<R, Fn>>
{
    return detail::AskKillImpl<R>(ctx, &grid, std::forward<Fn>(fn));
}

template<typename R = detail::DeducedResult, typename Fn>
    requires std::is_invocable_v<Fn&>
inline auto AskKill(Grid& grid, Fn&& fn)
    -> detail::WorkKillOutcome<detail::ResolvedResult<R, Fn>>
{
    Context* ctx = Self();
    assert(ctx != nullptr);
    return detail::AskKillImpl<R>(ctx, &grid, std::forward<Fn>(fn));
}

template<typename R = detail::DeducedResult, typename Fn>
    requires std::is_invocable_v<Fn&>
inline auto AskKill(Context* ctx, Fn&& fn)
    -> detail::WorkKillOutcome<detail::ResolvedResult<R, Fn>>
{
    return detail::AskKillImpl<R>(ctx, nullptr, std::forward<Fn>(fn));
}

template<typename R = detail::DeducedResult, typename Fn>
    requires std::is_invocable_v<Fn&>
inline auto AskKill(Fn&& fn)
    -> detail::WorkKillOutcome<detail::ResolvedResult<R, Fn>>
{
    Context* ctx = Self();
    assert(ctx != nullptr);
    return detail::AskKillImpl<R>(ctx, nullptr, std::forward<Fn>(fn));
}

// ---------------------------------------------------------------------------
// coop::work::AskAll -- zero-allocation tuple fan-out across Grid
// ---------------------------------------------------------------------------

template<typename Fn0, typename... Fns>
    requires (std::is_invocable_v<Fn0&> && (std::is_invocable_v<Fns&> && ...))
inline auto AskAll(Context* ctx, Grid& grid, Fn0&& fn0, Fns&&... rest)
{
    return detail::AskAllImpl(
        ctx, &grid, std::forward<Fn0>(fn0), std::forward<Fns>(rest)...);
}

template<typename Fn0, typename... Fns>
    requires (std::is_invocable_v<Fn0&> && (std::is_invocable_v<Fns&> && ...))
inline auto AskAll(Grid& grid, Fn0&& fn0, Fns&&... rest)
{
    Context* ctx = Self();
    assert(ctx != nullptr);
    return detail::AskAllImpl(
        ctx, &grid, std::forward<Fn0>(fn0), std::forward<Fns>(rest)...);
}

template<typename Fn0, typename... Fns>
    requires (std::is_invocable_v<Fn0&> && (std::is_invocable_v<Fns&> && ...))
inline auto AskAll(Context* ctx, Fn0&& fn0, Fns&&... rest)
{
    return detail::AskAllImpl(
        ctx, nullptr, std::forward<Fn0>(fn0), std::forward<Fns>(rest)...);
}

template<typename Fn0, typename... Fns>
    requires (std::is_invocable_v<Fn0&> && (std::is_invocable_v<Fns&> && ...))
inline auto AskAll(Fn0&& fn0, Fns&&... rest)
{
    Context* ctx = Self();
    assert(ctx != nullptr);
    return detail::AskAllImpl(
        ctx, nullptr, std::forward<Fn0>(fn0), std::forward<Fns>(rest)...);
}

// ---------------------------------------------------------------------------
// coop::work::ParallelMap & AskBatch -- zero-allocation indexed output map
// ---------------------------------------------------------------------------

template<typename Out, typename IndexedFn>
inline void ParallelMap(Context* ctx, Grid& grid, std::span<Out> out, IndexedFn&& fn)
{
    detail::ParallelMapImpl(ctx, &grid, out, std::forward<IndexedFn>(fn));
}

template<typename Out, typename IndexedFn>
inline void ParallelMap(Grid& grid, std::span<Out> out, IndexedFn&& fn)
{
    Context* ctx = Self();
    assert(ctx != nullptr);
    detail::ParallelMapImpl(ctx, &grid, out, std::forward<IndexedFn>(fn));
}

template<typename Out, typename IndexedFn>
inline void ParallelMap(Context* ctx, std::span<Out> out, IndexedFn&& fn)
{
    detail::ParallelMapImpl(ctx, nullptr, out, std::forward<IndexedFn>(fn));
}

template<typename Out, typename IndexedFn>
inline void ParallelMap(std::span<Out> out, IndexedFn&& fn)
{
    Context* ctx = Self();
    assert(ctx != nullptr);
    detail::ParallelMapImpl(ctx, nullptr, out, std::forward<IndexedFn>(fn));
}

template<typename Out, typename IndexedFn>
inline void AskBatch(Context* ctx, Grid& grid, std::span<Out> out, IndexedFn&& fn)
{
    detail::ParallelMapImpl(ctx, &grid, out, std::forward<IndexedFn>(fn));
}

template<typename Out, typename IndexedFn>
inline void AskBatch(Grid& grid, std::span<Out> out, IndexedFn&& fn)
{
    Context* ctx = Self();
    assert(ctx != nullptr);
    detail::ParallelMapImpl(ctx, &grid, out, std::forward<IndexedFn>(fn));
}

template<typename Out, typename IndexedFn>
inline void AskBatch(Context* ctx, std::span<Out> out, IndexedFn&& fn)
{
    detail::ParallelMapImpl(ctx, nullptr, out, std::forward<IndexedFn>(fn));
}

template<typename Out, typename IndexedFn>
inline void AskBatch(std::span<Out> out, IndexedFn&& fn)
{
    Context* ctx = Self();
    assert(ctx != nullptr);
    detail::ParallelMapImpl(ctx, nullptr, out, std::forward<IndexedFn>(fn));
}

} // end namespace work
} // end namespace coop
