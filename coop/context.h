#pragma once

#include <cstdint>

#include "coordinator.h"
#include "detail/asan_fiber.h"
#include "detail/context_switch.h"
#include "epoch/state.h"
#include "signal.h"
#include "time/interval.h"
#include "detail/embedded_list.h"
#include "detail/scheduler_state.h"
#include "spawn_configuration.h"

namespace coop { struct Context; }
extern "C" void CoopContextEntry(coop::Context*);

namespace coop
{

template<typename T> struct Alloc;
struct AllocBuffer;

// Why a context died. Extensible; None means "not killed".
//
enum class KillCause : uint8_t
{
    None = 0,
    Kill,       // explicit Kill / parent tree kill
    Deadline,   // the context's deadline budget expired
    Drain,      // graceful shutdown draining
    Exception,  // an exception escaped the context body
};

struct Segment
{
    size_t m_size;
    // Preserve the segment-base contract for ContextVar slots up to 128-byte alignment.
    // The context-switch ABI only needs 16; the stronger storage contract is intentional.
    // StackPool must honor the resulting alignof(Context), including recycled allocations.
    //
    alignas(128) uint8_t m_bottom[0];

    size_t Size() const
    {
        return m_size;
    }

    void* Bottom()
    {
        return reinterpret_cast<void*>(&m_bottom[0]);
    }

    void* Top()
    {
        return reinterpret_cast<void*>(&m_bottom[m_size]);
    }
};

struct Coordinator;
struct CoordinatorExtension;
struct Cooperator;
class CooperateSubmission;

// Three different groups of mutually exclusive lists are kept for contexts:
// - the list of all contexts for a given cooperator
// - the list of all contexts in a given state for a given cooperator
// - the list of all child contexts for a given cooperator
//
static constexpr int CONTEXT_LIST_ALL = 0;
static constexpr int CONTEXT_LIST_STATE = 1;
static constexpr int CONTEXT_LIST_CHILDREN = 2;

// An Context is what code runs "in," in cooperation with a Cooperator. Each
//
struct Context : EmbeddedListHookups<Context, int, CONTEXT_LIST_ALL>
               , EmbeddedListHookups<Context, int, CONTEXT_LIST_STATE>
               , EmbeddedListHookups<Context, int, CONTEXT_LIST_CHILDREN>
{
    // Embedded lists for tracking the set of lists that contexts can never be in more
    // than one of, e.g. there are multiple `ContextStateList`s in the cooperator, but contexts are
    // never in both active and yielded, etc. Or in two different cooperator's active list...
    //
    using AllContextsList = EmbeddedList<Context, int, CONTEXT_LIST_ALL>;
    using ContextStateList = EmbeddedList<Context, int, CONTEXT_LIST_STATE>;
    using ContextChildrenList = EmbeddedList<Context, int, CONTEXT_LIST_CHILDREN>;

    struct Handle;

  protected:
    friend struct Cooperator;

    Context(
        Context* parent,
        SpawnConfiguration const& config,
        Handle* handle,
        Cooperator* cooperator);
  public:

    ~Context();

    // Return control to the cooperator so that it can schedule other contexts. The caller must
    // have no pinned traversal epoch, outstanding debug borrow, or active thunk.
    //
    bool Yield(bool force = false);

    // Caller-saved cooperative yield. Under Clang's compiler-visible preserve_none calling
    // convention, callers spill only registers actually live across the call while the switch
    // core saves only the frame link and base pointer (note: Clang's x86-64 backend forbids
    // calling preserve_none functions from a frame that simultaneously combines over-aligned
    // locals with dynamic alloca/VLAs; use Yield() in such frames). Non-Clang translation units
    // dispatch to a distinct standard-ABI fallback symbol so mixed-toolchain builds stay ABI-safe.
    // When no peer is runnable and no IO, submission, continuation, timer, or shutdown work is
    // pending within directYieldBudget, returns false without switching stacks or incrementing
    // yield counters; returns true when a switch occurred. Same safety preconditions as Yield.
    //
    bool YieldFast(bool force = false)
    {
#if COOP_HAVE_PRESERVE_NONE
        return _coop_yield_fast_entry(this, force ? 1 : 0) != 0;
#else
        return YieldFastFallback(force);
#endif
    }

    bool YieldFastFallback(bool force = false);

    // Cooperative hot-loop safepoint for fine-grained compute loops (sub-microsecond to low-
    // microsecond bodies). The free function coop::Checkpoint() inlines a zero-call readiness and
    // budget check directly at the call site; every directYieldBudget checkpoints (or immediately
    // when a peer is runnable or local SQEs await submission), CheckpointSlow() inspects ring,
    // submission, continuation, timer, and shutdown state out-of-line, refilling the budget with
    // zero switches when quiet and yielding (returning true) only when service is required.
    // Same safety preconditions as Yield.
    //
    bool Checkpoint();

    // Mark an explicit yield-safe boundary where adversarial scheduling may let another already
    // runnable context observe state. Returns false without yielding unless adversarial scheduling
    // is active and a peer is runnable; otherwise yields once and returns true after that peer ran.
    // This has the same safety preconditions as Yield.
    //
    bool SchedulingCheckpoint();

    Cooperator* GetCooperator()
    {
        return m_cooperator;
    }

    // The Killed system for contexts uses a Signal that starts armed and is notified on kill.
    //
    bool IsKilled() const
    {
        return m_killedSignal.IsSignaled();
    }

    // Why this context was killed — None while alive. The cause picks the HTTP status
    // and the metric bucket that IsKilled() alone cannot: Kill (explicit/parent),
    // Deadline (budget expired), Drain (graceful shutdown). First cause wins.
    //
    KillCause WhyKilled() const { return m_killCause; }

    // Absolute deadline (monotonic microseconds; 0 = none). Children inherit the
    // parent's deadline at spawn; setting one only ever TIGHTENS (min with existing),
    // so a callee cannot extend the budget its caller granted. Enforcement is
    // cooperative and zero-cost when unset: kill-aware waits gate on it — a wait past
    // the deadline kills the context tree with KillCause::Deadline.
    //
    int64_t DeadlineUs() const { return m_deadlineUs; }
    void SetDeadline(int64_t absoluteUs)
    {
        if (m_deadlineUs == 0 || absoluteUs < m_deadlineUs)
        {
            m_deadlineUs = absoluteUs;
        }
    }
    void SetDeadlineIn(time::Interval budget);

    // Remaining budget in microseconds; INT64_MAX when no deadline is set.
    //
    int64_t RemainingUs() const;

    // Kill hook: fn(arg) runs when this context is killed (during kill propagation,
    // before waiters wake). The node is caller-owned and stack-resident. Generalizes the
    // watcher-context pattern (io::ShutdownOnKillGuard) for cheap cases: no context, no
    // coordinator — one intrusive node. Hooks must not block or throw. A plain intrusive
    // singly-linked stack (not an EmbeddedList) so a context that registers no hook —
    // the universal case — pays only a nullptr-initialized head pointer at spawn, not a
    // sentinel construction.
    //
    struct KillHook
    {
        void (*fn)(void*) = nullptr;
        void* arg = nullptr;
        KillHook* next = nullptr;
    };

    void OnKill(KillHook* hook)
    {
        hook->next = m_killHooks;
        m_killHooks = hook;
    }
    void RemoveKillHook(KillHook* hook)
    {
        for (KillHook** p = &m_killHooks; *p; p = &(*p)->next)
        {
            if (*p == hook)
            {
                *p = hook->next;
                return;
            }
        }
    }

    // Kill this context's own subtree with a cause — the self-abort entry a
    // deadline-expiring wait uses. Runs on this cooperator (this == running context or
    // an ancestor of it, or its owner scheduler); schedule=false so delivery cannot switch stacks.
    //
    void KillSelf(KillCause cause) { Kill(this, false, cause); }

    // Kill-machinery internals (public for the traversal in context.cpp; not user API)
    //
    void RecordKillCause(KillCause cause)
    {
        if (m_killCause == KillCause::None)
        {
            m_killCause = cause;
        }
    }
    void FireKillHooks()
    {
        // Common case first: no hooks registered — a single load-and-branch. Fire once
        // (a context can be reached by more than one Kill — parent tree kill then a
        // deadline); non-destructive so an owner's RemoveKillHook stays valid.
        //
        if (m_killHooks == nullptr || m_killHooksFired)
        {
            return;
        }
        m_killHooksFired = true;
        for (KillHook* hook = m_killHooks; hook; hook = hook->next)
        {
            hook->fn(hook->arg);
        }
    }

    // Returns the kill signal for use with Wait or CoordinateWith patterns.
    //
    Signal* GetKilledSignal()
    {
        return &m_killedSignal;
    }

    Context* Parent()
    {
        return m_parent;
    }

    const char* GetName() const
    {
        return m_name ? m_name : "[anonymous]";
    }

    void SetName(const char* name)
    {
        m_name = name;
    }

    // Bump-allocate a typed object with optional trailing bytes from this context's segment heap.
    // Returns an RAII Alloc<T> that destructs and de-bumps on scope exit. Defined in alloc.h.
    //
    template<typename T, typename... Args>
    Alloc<T> Allocate(size_t extra, Args&&... args);

    // Bump-allocate a raw byte buffer. Returns an RAII AllocBuffer. Defined in alloc.h.
    //
    AllocBuffer AllocateBuffer(size_t size);

    // Join all attached child trees while this context and its borrowed resources remain alive.
    // An explicit cause cancels the children first without cancelling this context. A kill or
    // deadline during the cooperative wait still propagates normally, then cleanup is drained
    // to retirement rather than abandoned. Detached children require an independent lifetime.
    // Call only from this context on its owning cooperator. Safe to repeat after new children.
    //
    void JoinChildren(KillCause cancel = KillCause::None);

    // Detach disassociates the context from its parent, excluding it from the parent's join
    // and kill propagation. Callers must ensure no other code is going to detach it or has
    // already done so.
    //
    void Detach();

  private:
    friend struct Cooperator;
    friend struct Coordinator;
    friend struct CoordinatorExtension;
    friend struct Signal;
    friend struct CompletionLatch;

    // Enter the block caused by the given coordinator
    //
    void Block();

    // Unblock the given context, switching to it if requested.
    //
    void Unblock(Context* c, const bool schedule = true);

  private:
    friend struct Handle;
    
    // Keeping with the concept that all Context APIs should only be called when it is actively
    // scheduled in the cooperator, this kills the other given context. In practice, it's also
    // simply necessary that we leverage the current context to coordinate downstream events.
    //
    void Kill(Context* other, const bool schedule = true,
              KillCause cause = KillCause::Kill);

  public:
    Context* m_parent;
    Handle* m_handle;
    SchedulerState m_state;
    int m_priority;
    int m_currentPriority;
    KillCause m_killCause{KillCause::None};
    bool m_killHooksFired{false};
    bool m_daemon{false};
    bool m_fastSaved{false};
    Cooperator* m_cooperator;
    Signal m_killedSignal;
    int64_t m_deadlineUs{0};
    KillHook* m_killHooks{nullptr};
    ContextChildrenList m_children;
    Coordinator m_lastChild;
    const char* m_name{nullptr};

    struct
    {
        size_t ticks;
        size_t yields;
        size_t blocks;
        size_t ioSubmits;
        size_t ioCompletes;
        size_t samples;
    } m_statistics;
    int64_t m_lastRdtsc;

    // Per-context epoch participation: traversal pin (Guard-managed) and application pin
    // (transaction-managed). Both default to Epoch::Unpinned() (zero). Written and read only
    // on the owning cooperator thread; the cooperator's m_epochWatermark atomic is the sole
    // cross-thread visibility boundary.
    //
    epoch::State m_epochState{};

    // Bump heap watermark — grows upward from just past the Launchable/lambda at segment bottom.
    // Set by Spawn/Launch after placing the initial object. BumpAlloc advances it; BumpFree
    // restores it (LIFO).
    //
    void* m_heapTop{nullptr};

    // Saved stack pointer — the 'bookmark' to switch back to when the context is resumed.
    //
    void* m_sp{nullptr};

    // Entry function to call when the context first starts executing. Set by Spawn/Launch before
    // calling EnterContext, which uses it from the makecontext trampoline.
    //
    void (*m_entry)(Context*);

    // Optional cleanup called after m_entry and its exception handler return, before ~Context().
    // Spawn and Launch install a typed destructor for their stored callable or object. The
    // context is still schedulable while cleanup runs.
    //
    void (*m_cleanup)(Context*);

  private:
    friend class CooperateSubmission;
    friend void ::CoopContextEntry(::coop::Context*);
    // Submission storage remains borrowed until the scheduler retires this context.
    CooperateSubmission* m_ownedSubmission{nullptr};

  public:
#if COOP_HAVE_TSAN
    void* m_tsanFiber{nullptr};
#endif

    // Must be last member
    //
    Segment m_segment;
};

// Handle is the mechanism for working with contexts executing in a cooperator, both in and outsidee
// of cooperating contexts. Handle lifetimes must be guaranteed for as long as the execution of the
// spawned context.
//
// In theory, this is the obvious mechanism to add "return things" to the spawn concept. However,
// that's only really needed for outside-of-cooperator work that will probably want fancier ways
// to do things in general than what's easy to do right now, and the intra-context case, there
// isn't really any sufficiently magic syntax beyond union hijinks.
//
struct Context::Handle
{
    Handle(Handle const&) = delete;
    Handle(Handle&&) = delete;
    Handle()
    : m_context(nullptr)
    {
    }

    // Detach so ~Context does not write through a dead Handle. Launch uses a
    // stack Handle to observe whether the child exited before Launch returns.
    //
    ~Handle()
    {
        if (m_context)
        {
            m_context->m_handle = nullptr;
            m_context = nullptr;
        }
    }

    void Kill(KillCause cause = KillCause::Kill);

    Signal* GetKilledSignal();

    operator bool() const
    {
        return !!m_context;
    }

  private:
    friend Context;
    friend Cooperator;
    Context* m_context;
};

} // end namespace coop
