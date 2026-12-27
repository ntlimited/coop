#include "burst.h"
#include "context.h"
#include "perf/flight_recorder.h"
#include "time/now.h"
#include "thunk.h"
#include "cooperator.h"
#include "debug_borrow.h"
#include "coordinate_with.h"

namespace coop
{

Context::Context(
        Context* parent,
        SpawnConfiguration const& config,
        Handle* handle,
        Cooperator* cooperator)
: m_parent(parent)
, m_handle(handle)
, m_state(SchedulerState::LAUNCHING)
, m_priority(config.priority)
, m_currentPriority(config.priority)
, m_daemon(config.daemon)
, m_cooperator(cooperator)
, m_killedSignal(this)
, m_deadlineUs(parent ? parent->m_deadlineUs : 0)
{
    if (m_handle)
    {
        m_handle->m_context = this;
    }

    if (m_parent)
    {
        assert(!m_parent->IsKilled());
        m_parent->m_children.Push(this);
        m_parent->m_lastChild.TryAcquire(this);
    }
    m_segment.m_size = config.stackSize;
    m_entry = nullptr;

    m_statistics.ticks = 0;
    m_statistics.yields = 0;
    m_statistics.blocks = 0;
    m_statistics.ioSubmits = 0;
    m_statistics.ioCompletes = 0;
    m_statistics.samples = 0;
    m_lastRdtsc = 0;

    if (m_cooperator)
    {
        if (m_daemon)
        {
            m_cooperator->m_daemonCount++;
        }
        else
        {
            m_cooperator->m_liveNonDaemonContexts.store(
                m_cooperator->m_liveNonDaemonContexts.load(std::memory_order_relaxed) + 1,
                std::memory_order_relaxed);
        }
    }

#if COOP_HAVE_TSAN
    m_tsanFiber = detail::TsanCreateFiber();
#endif
}

Context::~Context()
{
    // Properly kill this if we were not already. Note that this propagates down to child contexts
    //
    if (!m_killedSignal.IsSignaled())
    {
        Kill(this);
    }

    if (m_handle)
    {
        m_handle->m_context = nullptr;
    }

    // Wait on the last child before we allow the context to be cleaned up
    //
    m_lastChild.Acquire(this);
    // Keep the parent's join held until our attached descendants have finished too.
    // Detach queues the parent without switching, so retirement below finishes first.
    //
    if (m_parent)
    {
        Detach();
    }
    if (m_cooperator)
    {
        if (m_daemon)
        {
            m_cooperator->m_daemonCount--;
        }
        else
        {
            size_t const prev =
                m_cooperator->m_liveNonDaemonContexts.load(std::memory_order_relaxed);
            assert(prev > 0);
            m_cooperator->m_liveNonDaemonContexts.store(prev - 1, std::memory_order_relaxed);
        }
    }
    // A context that dies holding a pin leaves the published watermark at or below the true
    // minimum until the next publication heals it. Unlink any live pin from the cooperator's
    // active-pin tracking so no dangling State pointer or phantom traversal count survives the
    // stack segment, and clear m_epochExact so the next Exit recomputes rather than restoring a
    // value that predates the death.
    //
    if (!m_epochState.traversal.IsUnpinned())
    {
        assert(m_cooperator->m_activeTraversalPins > 0);
        --m_cooperator->m_activeTraversalPins;
        m_cooperator->m_epochExact = epoch::Epoch::Unpinned();
        m_epochState.traversal = epoch::Epoch::Unpinned();
    }
    if (!m_epochState.application.IsUnpinned())
    {
        epoch::Epoch const dyingEpoch = m_epochState.application;
        m_cooperator->m_applicationPins.Remove(&m_epochState);
        bool needsRefill = false;
        bool changed = m_cooperator->m_distinctApplicationPins.Remove(dyingEpoch, &needsRefill);
        if (needsRefill)
        {
            epoch::Manager::RefillCooperatorDistinctPins(m_cooperator);
            changed = true;
        }
        // Immediately refresh PublishedPinSlot so an idle cooperator never strands a dead pin or
        // obsolete truncation boundary in SnapshotAllApplicationPins(), while leaving WatermarkSlot
        // conservatively low until the next watermark evaluation repairs it.
        //
        if (changed || m_cooperator->m_publishedPinsStale)
        {
            epoch::Manager::PublishCooperatorPinSet(m_cooperator);
        }
        m_cooperator->m_epochExact = epoch::Epoch::Unpinned();
    }
    m_cooperator->m_contexts.Remove(this);

#if COOP_HAVE_TSAN
    if (m_tsanFiber != nullptr && m_tsanFiber != detail::TsanCurrentFiber())
    {
        detail::TsanDestroyFiber(m_tsanFiber);
        m_tsanFiber = nullptr;
    }
#endif
}

bool Context::Yield(const bool force /* = false */)
{
    detail::AssertYieldAllowed(m_cooperator, "Yield");

    if (!force && !--m_currentPriority)
    {
        return false;
    }

    assert(m_epochState.traversal.IsUnpinned()
           && "cannot Yield while traversal epoch is pinned");
    detail::AssertNotInThunk();
    debug::AssertNoOutstandingBorrows(this);

    ++m_statistics.yields;
    m_currentPriority = m_priority;

    m_cooperator->YieldFrom(this);
    return true;
}

bool Context::YieldFastFallback(const bool force /* = false */)
{
    detail::AssertYieldAllowed(m_cooperator, "YieldFast");

    if (!force && !--m_currentPriority)
    {
        return false;
    }

    assert(m_epochState.traversal.IsUnpinned()
           && "cannot YieldFast while traversal epoch is pinned");
    detail::AssertNotInThunk();
    debug::AssertNoOutstandingBorrows(this);

    m_currentPriority = m_priority;

    return m_cooperator->YieldFastFallbackFrom(this);
}

#if COOP_HAVE_PRESERVE_NONE
extern "C" COOP_PRESERVE_NONE int _coop_yield_fast_body(coop::Context* ctx, int force)
{
    coop::detail::AssertYieldAllowed(ctx->GetCooperator(), "YieldFast");

    if (!force && !--ctx->m_currentPriority)
    {
        return 0;
    }

    assert(ctx->m_epochState.traversal.IsUnpinned()
           && "cannot YieldFast while traversal epoch is pinned");
    coop::detail::AssertNotInThunk();
    coop::debug::AssertNoOutstandingBorrows(ctx);

    ctx->m_currentPriority = ctx->m_priority;

    return ctx->GetCooperator()->YieldFastFrom(ctx) ? 1 : 0;
}
#endif

bool Context::Checkpoint()
{
    return m_cooperator->Checkpoint(this);
}

void Cooperator::CheckpointAssertValid(Context* ctx)
{
    assert(ctx != nullptr && m_scheduled == ctx);
    detail::AssertYieldAllowed(this, "Checkpoint");
    assert(ctx->m_epochState.traversal.IsUnpinned()
           && "cannot Checkpoint while traversal epoch is pinned");
    detail::AssertNotInThunk();
    debug::AssertNoOutstandingBorrows(ctx);
}

bool Context::SchedulingCheckpoint()
{
    if (!m_cooperator->m_schedAdversarial || m_cooperator->m_yielded.IsEmpty())
    {
        return false;
    }

    m_cooperator->m_schedLastRan = this;
    Yield(true /* force */);
    return true;
}

void Context::JoinChildren(KillCause cancel)
{
    assert(m_cooperator->Scheduled() == this);
    if (!IsKilled() && DeadlineUs() != 0 && RemainingUs() == 0)
        KillSelf(KillCause::Deadline);
    if (IsKilled()) cancel = WhyKilled();

    if (cancel != KillCause::None)
    {
        for (auto* child : m_children) Kill(child, false, cancel);
    }

    // Cancellation requests termination but does not prove borrowed state is no longer used.
    // Once cancelled, retain the existing retirement gate until every attached subtree exits.
    //
    auto result = CoordinateWithKill(this, &m_lastChild);
    if (!(result == &m_lastChild)) m_lastChild.Acquire(this);
    m_lastChild.Release(this, false);
    if (!IsKilled() && DeadlineUs() != 0 && RemainingUs() == 0)
        KillSelf(KillCause::Deadline);
}

void Context::Detach()
{
    assert(m_parent);
    m_parent->m_children.Remove(this);
    if (m_parent->m_children.IsEmpty())
    {
        m_parent->m_lastChild.Release(this, false /* schedule */);
    }
    m_parent = nullptr;
}

void Context::Block()
{
    detail::AssertNotInThunk();
    ++m_statistics.blocks;
    m_cooperator->Block(this);
}

void Context::Unblock(Context* other, const bool schedule /* = true */)
{
    // `this` is the currently executing context (as always), `other` is the context to schedule
    // over this one
    //
    m_cooperator->Unblock(other, schedule);
}

void Context::SetDeadlineIn(time::Interval budget)
{
    SetDeadline(m_cooperator->NowUs() +
                std::chrono::duration_cast<std::chrono::microseconds>(budget).count());
}

int64_t Context::RemainingUs() const
{
    if (m_deadlineUs == 0)
    {
        return INT64_MAX;
    }
    int64_t remaining = m_deadlineUs - m_cooperator->NowUs();
    return remaining > 0 ? remaining : 0;
}

// Record the cause (first wins) and run caller-registered kill hooks, then notify.
// Hooks fire before waiters wake so a hook's side effect (e.g. a socket shutdown) is
// visible to whatever the wake resumes.
//
static void FireKill(Context* ctx, KillCause cause, Signal& signal, Context* notifier,
                     const bool schedule)
{
    const bool firstKill = (ctx->WhyKilled() == KillCause::None);
    ctx->RecordKillCause(cause);
    if (firstKill)
    {
        COOP_FLIGHT_RECORD_CTX(ctx, perf::FlightEventKind::ContextKill,
                               static_cast<uint64_t>(cause),
                               static_cast<uint32_t>(schedule));
        if (cause == KillCause::Deadline) [[unlikely]]
        {
            perf::FlightRecorder::OnDeadlineKill(ctx);
        }
    }
    ctx->FireKillHooks();
    signal.Notify(notifier, schedule);
}

void Context::Kill(Context* other, const bool schedule /* = true */,
                   KillCause cause /* = KillCause::Kill */)
{
    using ChildHookups = EmbeddedListHookups<Context, int, CONTEXT_LIST_CHILDREN>;

    // Iterative post-order traversal: fire signals bottom-up so children are killed before
    // parents. This avoids recursion, which would overflow the 16KB context stacks on deep
    // trees. All descendants use schedule=false (no context switches during traversal);
    // only the target itself uses the caller's schedule flag.
    //

    // Descend to the leftmost leaf
    //
    auto* ctx = other;
    while (!ctx->m_children.IsEmpty())
    {
        ctx = ctx->m_children.Peek();
    }

    // Process all descendants bottom-up
    //
    while (ctx != other)
    {
        FireKill(ctx, cause, ctx->m_killedSignal, ctx, false);

        // Move to next sibling, or ascend if this was the last child
        //
        auto* next = ctx->m_parent->m_children.Next(static_cast<ChildHookups*>(ctx));
        if (next)
        {
            ctx = next;
            while (!ctx->m_children.IsEmpty())
            {
                ctx = ctx->m_children.Peek();
            }
        }
        else
        {
            ctx = ctx->m_parent;
        }
    }

    FireKill(other, cause, other->m_killedSignal, other, schedule);
}

} // end namespace coop
