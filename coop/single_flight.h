#pragma once

#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>

#include "coop/context.h"
#include "coop/cooperator.h"
#include "coop/coordinate_with.h"
#include "coop/coordinator.h"
#include "coop/detail/embedded_list.h"
#include "coop/self.h"
#include "coop/time/interval.h"

namespace coop
{

enum class SingleFlightStatus : uint8_t
{
    Completed,
    Cancelled,
    TimedOut,
};

namespace detail
{

template<typename T>
struct IsStdOptional : std::false_type {};

template<typename U>
struct IsStdOptional<std::optional<U>> : std::true_type {};

template<typename T>
struct SingleFlightInlineValue
{
    SingleFlightInlineValue() noexcept = default;

    ~SingleFlightInlineValue()
    {
        Destroy();
    }

    SingleFlightInlineValue(SingleFlightInlineValue const&) = delete;
    SingleFlightInlineValue& operator=(SingleFlightInlineValue const&) = delete;

    template<typename... Args>
    void Construct(Args&&... args)
    {
        assert(!m_engaged);
        ::new (&m_storage) T(std::forward<Args>(args)...);
        m_engaged = true;
    }

    void Destroy() noexcept
    {
        if (m_engaged)
        {
            Ptr()->~T();
            m_engaged = false;
        }
    }

    bool Engaged() const noexcept { return m_engaged; }

    T& Ref() noexcept
    {
        assert(m_engaged);
        return *Ptr();
    }

    T const& Ref() const noexcept
    {
        assert(m_engaged);
        return *Ptr();
    }

  private:
    T* Ptr() noexcept { return std::launder(reinterpret_cast<T*>(&m_storage)); }
    T const* Ptr() const noexcept { return std::launder(reinterpret_cast<T const*>(&m_storage)); }

    bool m_engaged{false};
    alignas(T) unsigned char m_storage[sizeof(T)];
};

template<>
struct SingleFlightInlineValue<void>
{
    void MarkCompleted() noexcept { m_engaged = true; }
    bool Engaged() const noexcept { return m_engaged; }
    void Destroy() noexcept { m_engaged = false; }

  private:
    bool m_engaged{false};
};

} // end namespace detail

// Outcome of a SingleFlight<Key, T>::Do or DoKill call.
//
// Stores T inline without requiring T to be default-constructible, alongside status, Shared()
// (true when multiple callers shared the flight's result), and Led() (true when this caller
// executed the leader function that produced the result).
//
template<typename T>
struct SingleFlightResult
{
    static_assert(!std::is_reference_v<T>, "SingleFlight result type T must be a value type or void");

    SingleFlightResult() noexcept = default;

    explicit SingleFlightResult(SingleFlightStatus status) noexcept
    : m_status(status)
    {
        assert(status != SingleFlightStatus::Completed);
    }

    ~SingleFlightResult()
    {
        if (m_status == SingleFlightStatus::Completed)
        {
            Ptr()->~T();
        }
    }

    SingleFlightResult(SingleFlightResult&& other) noexcept(std::is_nothrow_move_constructible_v<T>)
    : m_status(other.m_status)
    , m_shared(other.m_shared)
    , m_led(other.m_led)
    {
        if (other.m_status == SingleFlightStatus::Completed)
        {
            ::new (&m_storage) T(std::move(*other.Ptr()));
        }
    }

    SingleFlightResult& operator=(SingleFlightResult&& other) noexcept(
        std::is_nothrow_move_constructible_v<T>)
    {
        if (this != &other)
        {
            if (m_status == SingleFlightStatus::Completed)
            {
                Ptr()->~T();
            }
            m_status = other.m_status;
            m_shared = other.m_shared;
            m_led = other.m_led;
            if (other.m_status == SingleFlightStatus::Completed)
            {
                ::new (&m_storage) T(std::move(*other.Ptr()));
            }
        }
        return *this;
    }

    SingleFlightResult(SingleFlightResult const&) = delete;
    SingleFlightResult& operator=(SingleFlightResult const&) = delete;

    template<typename... Args>
    static SingleFlightResult MakeCompleted(bool shared, bool led, Args&&... args)
    {
        return SingleFlightResult(EmptyInitTag{}, shared, led, std::forward<Args>(args)...);
    }

    SingleFlightStatus Status() const noexcept { return m_status; }
    bool Ok() const noexcept { return m_status == SingleFlightStatus::Completed; }
    bool has_value() const noexcept { return Ok(); }
    explicit operator bool() const noexcept { return Ok(); }

    bool Cancelled() const noexcept { return m_status != SingleFlightStatus::Completed; }
    bool TimedOut() const noexcept { return m_status == SingleFlightStatus::TimedOut; }
    bool Shared() const noexcept { return m_shared; }
    bool Led() const noexcept { return m_led; }

    T& Value() & noexcept
    {
        assert(Ok());
        return *Ptr();
    }

    T const& Value() const& noexcept
    {
        assert(Ok());
        return *Ptr();
    }

    T&& Value() && noexcept
    {
        assert(Ok());
        return std::move(*Ptr());
    }

    T& operator*() & noexcept { return Value(); }
    T const& operator*() const& noexcept { return Value(); }
    T&& operator*() && noexcept { return std::move(*this).Value(); }

    T* operator->() noexcept
    {
        assert(Ok());
        return Ptr();
    }

    T const* operator->() const noexcept
    {
        assert(Ok());
        return Ptr();
    }

  private:
    struct EmptyInitTag {};

    template<typename... Args>
    explicit SingleFlightResult(EmptyInitTag, bool shared, bool led, Args&&... args)
    : m_status(SingleFlightStatus::Completed)
    , m_shared(shared)
    , m_led(led)
    {
        ::new (&m_storage) T(std::forward<Args>(args)...);
    }

    T* Ptr() noexcept { return std::launder(reinterpret_cast<T*>(&m_storage)); }
    T const* Ptr() const noexcept { return std::launder(reinterpret_cast<T const*>(&m_storage)); }

    SingleFlightStatus m_status{SingleFlightStatus::Cancelled};
    bool               m_shared{false};
    bool               m_led{false};
    alignas(T) unsigned char m_storage[sizeof(T)];
};

template<>
struct SingleFlightResult<void>
{
    explicit SingleFlightResult(
        SingleFlightStatus status = SingleFlightStatus::Cancelled,
        bool shared = false,
        bool led = false) noexcept
    : m_status(status)
    , m_shared(shared)
    , m_led(led)
    {
    }

    static SingleFlightResult MakeCompleted(bool shared, bool led) noexcept
    {
        return SingleFlightResult(SingleFlightStatus::Completed, shared, led);
    }

    SingleFlightStatus Status() const noexcept { return m_status; }
    bool Ok() const noexcept { return m_status == SingleFlightStatus::Completed; }
    bool has_value() const noexcept { return Ok(); }
    explicit operator bool() const noexcept { return Ok(); }

    bool Cancelled() const noexcept { return m_status != SingleFlightStatus::Completed; }
    bool TimedOut() const noexcept { return m_status == SingleFlightStatus::TimedOut; }
    bool Shared() const noexcept { return m_shared; }
    bool Led() const noexcept { return m_led; }

  private:
    SingleFlightStatus m_status{SingleFlightStatus::Cancelled};
    bool               m_shared{false};
    bool               m_led{false};
};

// SingleFlight<Key, T, Hash, KeyEqual>: atomic-free, cooperator-local request coalescing.
//
// Coalesces concurrent in-flight operations for the same Key on a single Cooperator with zero
// atomics, zero follower heap allocations, and zero steady-state leader heap allocations once the
// open-addressed directory warms up.
//
// Stack-frame and cancellation safety:
//   - Every caller (leader or follower) hosts a stack-resident FlightNode containing its wait
//     Coordinator, intrusive EmbeddedList links, inline result/exception storage, and cohort list.
//   - Followers killed or timing out in DoKill() unlink their stack FlightNode in O(1) and return
//     Cancelled / TimedOut without disturbing the active leader or sibling followers.
//   - If a kill-aware leader in DoKill() stops because its own Context was killed while live
//     unkilled followers are waiting, leadership and the remaining waiter list are transferred
//     directly onto the first healthy follower's stack FlightNode (via EmbeddedList::Steal and
//     in-place directory pointer update) before the cancelled leader unwinds its stack frame. The
//     promoted follower then executes its own callable so a short-deadline leader never fails
//     longer-deadline sibling callers.
//
template<
    typename Key,
    typename T = void,
    typename Hash = std::hash<Key>,
    typename KeyEqual = std::equal_to<Key>>
struct SingleFlight
{
    static_assert(!std::is_reference_v<T>, "SingleFlight T must be a value type or void");
    static_assert(std::is_void_v<T> || std::is_copy_constructible_v<T>,
        "SingleFlight T must be void or copy-constructible so results can be shared with followers");

    explicit SingleFlight(size_t initialCapacity = 0)
    : m_owner(Cooperator::thread_cooperator)
    {
        if (initialCapacity > 0)
        {
            Reserve(initialCapacity);
        }
    }

    explicit SingleFlight(Cooperator* owner, size_t initialCapacity = 0)
    : m_owner(owner)
    {
        assert(owner != nullptr && "SingleFlight explicit owner Cooperator must be non-null");
        if (initialCapacity > 0)
        {
            Reserve(initialCapacity);
        }
    }

    SingleFlight(SingleFlight const&) = delete;
    SingleFlight& operator=(SingleFlight const&) = delete;
    SingleFlight(SingleFlight&&) = delete;
    SingleFlight& operator=(SingleFlight&&) = delete;

    ~SingleFlight()
    {
        assert(m_occupied == 0 && "SingleFlight destroyed while calls are still in flight");
        FreeTable();
    }

    Cooperator* GetCooperator() const noexcept { return m_owner; }
    size_t InFlight() const noexcept { return m_occupied; }
    size_t Capacity() const noexcept { return m_capacity; }

    // Pre-size the open-addressed directory to hold at least `minActiveKeys` concurrent keys
    // without rehashing (maintaining <= 50% load factor).
    //
    void Reserve(size_t minActiveKeys)
    {
        if (Cooperator::thread_cooperator != nullptr)
        {
            BindOrAssertOwner();
        }
        size_t target = kMinCapacity;
        while (target < minActiveKeys * 2)
        {
            target *= 2;
        }
        if (target > m_capacity)
        {
            Rehash(target);
        }
    }

    // Detach `key` from the active directory so subsequent callers start a fresh flight, while the
    // existing leader and already-attached followers complete their flight normally.
    //
    void Forget(Key const& key) noexcept
    {
        BindOrAssertOwner();
        size_t const idx = FindSlot(key, ComputeHash(key));
        if (idx == kInvalidBucket)
        {
            return;
        }
        FlightNode* leader = m_buckets[idx].m_node;
        assert(leader != nullptr);
        leader->m_forgotten = true;
        leader->m_bucketIndex = kInvalidBucket;
        EraseSlot(idx);
    }

    // Unconditional coalesced execution. Runs `fn` to completion if `key` is not currently in
    // flight (or if promoted after an earlier DoKill leader was cancelled), or awaits the active
    // flight's result/exception.
    //
    template<typename Fn>
    SingleFlightResult<T> Do(Context* ctx, Key const& key, Fn&& fn)
    {
        assert(ctx != nullptr);
        BindOrAssertOwner(ctx);

        FlightNode node(ctx, /*killable=*/false);
        uint64_t const hash = ComputeHash(key);
        FlightNode* activeLeader = FindOrInsertLeader(key, hash, &node);

        if (activeLeader == &node)
        {
            return ExecuteLeaderUnconditional(ctx, node, fn);
        }

        activeLeader->AddWaiter(&node);
        node.m_coord.Acquire(ctx);
        if (node.m_coord.IsHeld())
        {
            node.m_coord.Release(ctx, /*schedule=*/false);
        }

        if (node.m_state == NodeState::Promoted)
        {
            return ExecuteLeaderUnconditional(ctx, node, fn);
        }

        assert(node.m_state == NodeState::Completed);
        return ConsumeFollowerResult(node);
    }

    template<typename Fn>
    SingleFlightResult<T> Do(Key const& key, Fn&& fn)
    {
        return Do(Self(), key, std::forward<Fn>(fn));
    }

    // Kill- and deadline-aware coalesced execution.
    //   - As follower: unlinks and returns Status::Cancelled if `ctx` is killed before completion.
    //   - As leader: if `fn` stops because `ctx->IsKilled()` (or returns an empty std::optional<T>
    //      / false for T = void), promotes the first healthy waiting follower to take over the
    //     flight before returning Status::Cancelled.
    //
    template<typename Fn>
    SingleFlightResult<T> DoKill(Context* ctx, Key const& key, Fn&& fn)
    {
        assert(ctx != nullptr);
        BindOrAssertOwner(ctx);

        if (detail::KillAwareWaitCancelled(ctx))
        {
            return SingleFlightResult<T>(SingleFlightStatus::Cancelled);
        }

        FlightNode node(ctx, /*killable=*/true);
        uint64_t const hash = ComputeHash(key);
        FlightNode* activeLeader = FindOrInsertLeader(key, hash, &node);

        if (activeLeader == &node)
        {
            return ExecuteLeaderKill(ctx, node, fn);
        }

        activeLeader->AddWaiter(&node);
        auto const waitRes = CoordinateWithKill(ctx, &node.m_coord);
        return HandleFollowerKillWake(ctx, node, waitRes, fn);
    }

    template<typename Fn>
    SingleFlightResult<T> DoKill(Key const& key, Fn&& fn)
    {
        return DoKill(Self(), key, std::forward<Fn>(fn));
    }

    // Kill-, deadline-, and timeout-aware coalesced execution. When joining an existing flight as
    // a follower, `timeout` bounds the coalescing wait (returning Status::TimedOut on expiry).
    //
    template<typename Fn>
    SingleFlightResult<T> DoKill(Context* ctx, Key const& key, time::Interval timeout, Fn&& fn)
    {
        assert(ctx != nullptr);
        BindOrAssertOwner(ctx);

        if (detail::KillAwareWaitCancelled(ctx))
        {
            return SingleFlightResult<T>(SingleFlightStatus::Cancelled);
        }

        FlightNode node(ctx, /*killable=*/true);
        uint64_t const hash = ComputeHash(key);
        FlightNode* activeLeader = FindOrInsertLeader(key, hash, &node);

        if (activeLeader == &node)
        {
            return ExecuteLeaderKill(ctx, node, fn);
        }

        activeLeader->AddWaiter(&node);
        auto const waitRes = CoordinateWithKill(ctx, &node.m_coord, timeout);
        return HandleFollowerKillWake(ctx, node, waitRes, fn);
    }

    template<typename Fn>
    SingleFlightResult<T> DoKill(Key const& key, time::Interval timeout, Fn&& fn)
    {
        return DoKill(Self(), key, timeout, std::forward<Fn>(fn));
    }

  private:
    static constexpr size_t kMinCapacity   = 16;
    static constexpr size_t kInvalidBucket = ~size_t{0};

    enum class NodeState : uint8_t
    {
        Leading,
        Waiting,
        Promoted,
        Completed,
        Aborted,
    };

    struct FlightNode : EmbeddedListHookups<FlightNode>
    {
        explicit FlightNode(Context* ctx, bool killable) noexcept
        : m_ctx(ctx)
        , m_coord(ctx) // starts held for follower blocking
        , m_killable(killable)
        {
        }

#ifndef NDEBUG
        ~FlightNode()
        {
            assert(this->Disconnected() && "FlightNode destroyed while still linked in m_waiters");
            assert(m_waiters.IsEmpty() && "FlightNode destroyed with unserviced followers");
            assert(m_leader == nullptr && "FlightNode destroyed with active leader back-pointer");
        }
#endif

        void AddWaiter(FlightNode* follower) noexcept
        {
            assert(follower->m_leader == nullptr);
            follower->m_leader = this;
            follower->m_state = NodeState::Waiting;
            if (!follower->m_coord.IsHeld())
            {
                bool const held = follower->m_coord.TryAcquire(follower->m_ctx);
                assert(held);
                (void)held;
            }
            m_waiters.Push(follower);
        }

        void RemoveWaiter(FlightNode* follower) noexcept
        {
            assert(follower->m_leader == this);
            m_waiters.Remove(follower);
            follower->m_leader = nullptr;
        }

        Context*                            m_ctx;
        Coordinator                         m_coord;
        FlightNode*                         m_leader{nullptr};
        EmbeddedList<FlightNode>            m_waiters;
        detail::SingleFlightInlineValue<T>  m_result;
        std::exception_ptr                  m_exception;
        size_t                              m_bucketIndex{kInvalidBucket};
        NodeState                           m_state{NodeState::Leading};
        bool                                m_killable{false};
        bool                                m_forgotten{false};
        bool                                m_shared{false};
    };

    // Open-addressed linear-probing bucket with backward-shift deletion (zero tombstones) and
    // retained Key storage across erasures (`kEmptyConstructed`) so even non-SSO std::string keys
    // reuse their heap buffer capacity in steady state with zero allocations.
    //
    enum class BucketState : uint8_t
    {
        Empty            = 0,
        Occupied         = 1,
        EmptyConstructed = 2,
    };

    struct Bucket
    {
        uint64_t    m_hash{0};
        FlightNode* m_node{nullptr};
        BucketState m_state{BucketState::Empty};
        alignas(Key) unsigned char m_keyStorage[sizeof(Key)];

        Key* KeyPtr() noexcept
        {
            return std::launder(reinterpret_cast<Key*>(&m_keyStorage));
        }

        Key const* KeyPtr() const noexcept
        {
            return std::launder(reinterpret_cast<Key const*>(&m_keyStorage));
        }

        template<typename K>
        void SetKey(K&& k)
        {
            if (m_state == BucketState::Empty)
            {
                ::new (&m_keyStorage) Key(std::forward<K>(k));
            }
            else
            {
                if constexpr (std::is_assignable_v<Key&, K&&>)
                {
                    *KeyPtr() = std::forward<K>(k);
                }
                else
                {
                    KeyPtr()->~Key();
                    ::new (&m_keyStorage) Key(std::forward<K>(k));
                }
            }
        }

        void DestroyKeyIfPresent() noexcept
        {
            if (m_state != BucketState::Empty)
            {
                KeyPtr()->~Key();
                m_state = BucketState::Empty;
            }
        }
    };

    void BindOrAssertOwner(Context* ctx = nullptr) noexcept
    {
        Cooperator* const local = Cooperator::thread_cooperator;
        assert(local != nullptr && "SingleFlight must be called on an active Cooperator thread");
        if (ctx != nullptr)
        {
            assert(ctx->GetCooperator() == local &&
                   "SingleFlight Context must belong to the active Cooperator thread");
        }
        if (m_owner == nullptr)
        {
            m_owner = local;
        }
        assert(m_owner == local && "SingleFlight is single-cooperator and must not cross threads");
    }

    uint64_t ComputeHash(Key const& key) const noexcept
    {
        uint64_t z = static_cast<uint64_t>(m_hasher(key)) + 0x9e3779b97f4a7c15ULL;
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }

    size_t FindSlot(Key const& key, uint64_t hash) const noexcept
    {
        if (m_capacity == 0)
        {
            return kInvalidBucket;
        }
        size_t const mask = m_capacity - 1;
        size_t idx = static_cast<size_t>(hash) & mask;
        while (m_buckets[idx].m_state == BucketState::Occupied)
        {
            if (m_buckets[idx].m_hash == hash && m_keyEqual(*m_buckets[idx].KeyPtr(), key))
            {
                return idx;
            }
            idx = (idx + 1) & mask;
        }
        return kInvalidBucket;
    }

    FlightNode* FindOrInsertLeader(Key const& key, uint64_t hash, FlightNode* candidate)
    {
        if (m_capacity == 0 || (m_occupied + 1) * 2 > m_capacity)
        {
            size_t const nextCap = (m_capacity == 0) ? kMinCapacity : (m_capacity * 2);
            Rehash(nextCap);
        }

        size_t const mask = m_capacity - 1;
        size_t idx = static_cast<size_t>(hash) & mask;
        while (m_buckets[idx].m_state == BucketState::Occupied)
        {
            if (m_buckets[idx].m_hash == hash && m_keyEqual(*m_buckets[idx].KeyPtr(), key))
            {
                return m_buckets[idx].m_node;
            }
            idx = (idx + 1) & mask;
        }

        Bucket& b = m_buckets[idx];
        b.SetKey(key);
        b.m_hash = hash;
        b.m_node = candidate;
        b.m_state = BucketState::Occupied;

        candidate->m_bucketIndex = idx;
        candidate->m_state = NodeState::Leading;
        candidate->m_forgotten = false;
        ++m_occupied;
        return candidate;
    }

    // Backward-shift deletion: eliminates tombstones completely while keeping every occupied
    // FlightNode::m_bucketIndex synchronized in O(1) and retaining Key storage for zero-alloc reuse.
    //
    void EraseSlot(size_t idx) noexcept
    {
        assert(idx < m_capacity);
        assert(m_buckets[idx].m_state == BucketState::Occupied);
        assert(m_occupied > 0);

        size_t const mask = m_capacity - 1;
        size_t empty = idx;
        size_t cur = (empty + 1) & mask;

        while (m_buckets[cur].m_state == BucketState::Occupied)
        {
            size_t const ideal = static_cast<size_t>(m_buckets[cur].m_hash) & mask;
            if (((cur - ideal) & mask) >= ((cur - empty) & mask))
            {
                m_buckets[empty].SetKey(std::move(*m_buckets[cur].KeyPtr()));
                m_buckets[empty].m_hash = m_buckets[cur].m_hash;
                m_buckets[empty].m_node = m_buckets[cur].m_node;
                m_buckets[empty].m_state = BucketState::Occupied;
                m_buckets[empty].m_node->m_bucketIndex = empty;
                empty = cur;
            }
            cur = (cur + 1) & mask;
        }

        m_buckets[empty].m_node = nullptr;
        m_buckets[empty].m_state = BucketState::EmptyConstructed;
        --m_occupied;
    }

    void Rehash(size_t newCapacity)
    {
        assert((newCapacity & (newCapacity - 1)) == 0 && newCapacity >= kMinCapacity);

        auto* raw = static_cast<Bucket*>(
            ::operator new(newCapacity * sizeof(Bucket), std::align_val_t{alignof(Bucket)}));
        for (size_t i = 0; i < newCapacity; ++i)
        {
            ::new (&raw[i]) Bucket();
        }

        size_t const mask = newCapacity - 1;
        for (size_t i = 0; i < m_capacity; ++i)
        {
            if (m_buckets[i].m_state == BucketState::Occupied)
            {
                uint64_t const h = m_buckets[i].m_hash;
                size_t dst = static_cast<size_t>(h) & mask;
                while (raw[dst].m_state == BucketState::Occupied)
                {
                    dst = (dst + 1) & mask;
                }
                raw[dst].SetKey(std::move(*m_buckets[i].KeyPtr()));
                raw[dst].m_hash = h;
                raw[dst].m_node = m_buckets[i].m_node;
                raw[dst].m_state = BucketState::Occupied;
                raw[dst].m_node->m_bucketIndex = dst;
            }
        }

        FreeTable();
        m_buckets = raw;
        m_capacity = newCapacity;
    }

    void FreeTable() noexcept
    {
        if (m_buckets == nullptr)
        {
            return;
        }
        for (size_t i = 0; i < m_capacity; ++i)
        {
            m_buckets[i].DestroyKeyIfPresent();
            m_buckets[i].~Bucket();
        }
        ::operator delete(m_buckets, std::align_val_t{alignof(Bucket)});
        m_buckets = nullptr;
        m_capacity = 0;
    }

    template<typename Fn>
    static decltype(auto) InvokeCallable(Context* ctx, Fn& fn)
    {
        if constexpr (std::is_invocable_v<Fn&, Context*>)
        {
            return fn(ctx);
        }
        else
        {
            static_assert(std::is_invocable_v<Fn&>,
                "SingleFlight callable must accept (Context*) or ()");
            return fn();
        }
    }

    // Complete a flight from `leader`, detaching from the directory (unless already Forget()-ed)
    // and copying the value / exception directly into each waiting follower's stack FlightNode
    // before releasing its wait Coordinator with schedule=false.
    //
    void CompleteFlight(Context* ctx, FlightNode& leader, std::exception_ptr capturedEx)
    {
        if (!leader.m_forgotten)
        {
            EraseSlot(leader.m_bucketIndex);
            leader.m_forgotten = true;
            leader.m_bucketIndex = kInvalidBucket;
        }

        bool deliveredToFollower = false;
        while (FlightNode* w = leader.m_waiters.Pop())
        {
            w->m_leader = nullptr;
            w->m_shared = true;
            deliveredToFollower = true;

            if (capturedEx)
            {
                w->m_exception = capturedEx;
            }
            else if constexpr (!std::is_void_v<T>)
            {
                try
                {
                    w->m_result.Construct(static_cast<T const&>(leader.m_result.Ref()));
                }
                catch (...)
                {
                    w->m_exception = std::current_exception();
                }
            }
            else
            {
                w->m_result.MarkCompleted();
            }

            w->m_state = NodeState::Completed;
            if (w->m_coord.IsHeld())
            {
                w->m_coord.Release(ctx, /*schedule=*/false);
            }
        }

        if (deliveredToFollower)
        {
            leader.m_shared = true;
        }
    }

    // When a DoKill leader is cancelled mid-flight, transfer leadership and all remaining waiters
    // directly to the first promotable follower's stack FlightNode so zero pointers to the
    // outgoing leader's stack survive after return. Unconditional Do() followers (!m_killable)
    // must always complete and are unconditionally promotable even when their Context is killed.
    //
    void HandoffOrAbortOnLeaderCancel(Context* ctx, FlightNode& cancelledLeader) noexcept
    {
        FlightNode* promoted = nullptr;
        for (FlightNode* w : cancelledLeader.m_waiters)
        {
            if (!w->m_killable || !detail::KillAwareWaitCancelled(w->m_ctx))
            {
                promoted = w;
                break;
            }
        }

        if (promoted != nullptr)
        {
            cancelledLeader.m_waiters.Remove(promoted);
            promoted->m_leader = nullptr;
            promoted->m_state = NodeState::Promoted;
            promoted->m_forgotten = cancelledLeader.m_forgotten;

            // Transfer remaining waiters onto promoted's stack FlightNode list and re-point every
            // waiter's m_leader back-pointer so subsequent follower kills unlink from promoted.
            //
            promoted->m_waiters.Steal(cancelledLeader.m_waiters);
            for (FlightNode* rem : promoted->m_waiters)
            {
                rem->m_leader = promoted;
            }

            if (!cancelledLeader.m_forgotten)
            {
                size_t const idx = cancelledLeader.m_bucketIndex;
                assert(idx < m_capacity && m_buckets[idx].m_node == &cancelledLeader);
                m_buckets[idx].m_node = promoted;
                promoted->m_bucketIndex = idx;
                cancelledLeader.m_forgotten = true;
                cancelledLeader.m_bucketIndex = kInvalidBucket;
            }
            else
            {
                promoted->m_bucketIndex = kInvalidBucket;
            }

            if (promoted->m_coord.IsHeld())
            {
                promoted->m_coord.Release(ctx, /*schedule=*/false);
            }
            return;
        }

        // No healthy follower exists: detach the key from the directory and unlink any remaining
        // already-killed followers so they never touch cancelledLeader's stack when they resume.
        //
        if (!cancelledLeader.m_forgotten)
        {
            EraseSlot(cancelledLeader.m_bucketIndex);
            cancelledLeader.m_forgotten = true;
            cancelledLeader.m_bucketIndex = kInvalidBucket;
        }

        while (FlightNode* dead = cancelledLeader.m_waiters.Pop())
        {
            dead->m_leader = nullptr;
            dead->m_state = NodeState::Aborted;
            if (dead->m_coord.IsHeld())
            {
                dead->m_coord.Release(ctx, /*schedule=*/false);
            }
        }
    }

    template<typename Fn>
    SingleFlightResult<T> ExecuteLeaderUnconditional(Context* ctx, FlightNode& node, Fn& fn)
    {
        std::exception_ptr capturedEx;
        try
        {
            if constexpr (std::is_void_v<T>)
            {
                InvokeCallable(ctx, fn);
                node.m_result.MarkCompleted();
            }
            else
            {
                node.m_result.Construct(InvokeCallable(ctx, fn));
            }
        }
        catch (...)
        {
            capturedEx = std::current_exception();
        }

        CompleteFlight(ctx, node, capturedEx);

        if (capturedEx)
        {
            std::rethrow_exception(capturedEx);
        }

        if constexpr (std::is_void_v<T>)
        {
            return SingleFlightResult<void>::MakeCompleted(node.m_shared, /*led=*/true);
        }
        else
        {
            return SingleFlightResult<T>::MakeCompleted(
                node.m_shared, /*led=*/true, std::move(node.m_result.Ref()));
        }
    }

    template<typename Fn>
    SingleFlightResult<T> ExecuteLeaderKill(Context* ctx, FlightNode& node, Fn& fn)
    {
        std::exception_ptr capturedEx;
        bool leaderCancelled = false;

        try
        {
            using RawR = decltype(InvokeCallable(ctx, fn));
            using CleanR = std::remove_cvref_t<RawR>;

            if constexpr (std::is_void_v<T>)
            {
                if constexpr (std::is_same_v<CleanR, bool>)
                {
                    bool const ok = InvokeCallable(ctx, fn);
                    if (!ok || ctx->IsKilled())
                    {
                        leaderCancelled = true;
                    }
                    else
                    {
                        node.m_result.MarkCompleted();
                    }
                }
                else
                {
                    static_assert(std::is_void_v<RawR>,
                        "SingleFlight<Key, void>::DoKill callable must return void or bool");
                    InvokeCallable(ctx, fn);
                    if (ctx->IsKilled())
                    {
                        leaderCancelled = true;
                    }
                    else
                    {
                        node.m_result.MarkCompleted();
                    }
                }
            }
            else if constexpr (!detail::IsStdOptional<T>::value &&
                               std::is_same_v<CleanR, std::optional<T>>)
            {
                auto maybeVal = InvokeCallable(ctx, fn);
                if (!maybeVal.has_value() || ctx->IsKilled())
                {
                    leaderCancelled = true;
                }
                else
                {
                    node.m_result.Construct(std::move(*maybeVal));
                }
            }
            else
            {
                auto val = InvokeCallable(ctx, fn);
                if (ctx->IsKilled())
                {
                    leaderCancelled = true;
                }
                else
                {
                    node.m_result.Construct(std::move(val));
                }
            }
        }
        catch (...)
        {
            capturedEx = std::current_exception();
        }

        if (leaderCancelled)
        {
            assert(!capturedEx);
            HandoffOrAbortOnLeaderCancel(ctx, node);
            return SingleFlightResult<T>(SingleFlightStatus::Cancelled);
        }

        CompleteFlight(ctx, node, capturedEx);

        if (capturedEx)
        {
            std::rethrow_exception(capturedEx);
        }

        if constexpr (std::is_void_v<T>)
        {
            return SingleFlightResult<void>::MakeCompleted(node.m_shared, /*led=*/true);
        }
        else
        {
            return SingleFlightResult<T>::MakeCompleted(
                node.m_shared, /*led=*/true, std::move(node.m_result.Ref()));
        }
    }

    template<typename Fn>
    SingleFlightResult<T> HandleFollowerKillWake(
        Context* ctx,
        FlightNode& node,
        CoordinationResult const& waitRes,
        Fn& fn)
    {
        if (node.m_coord.IsHeld())
        {
            node.m_coord.Release(ctx, /*schedule=*/false);
        }

        SingleFlightStatus const cancelStatus = waitRes.TimedOut()
            ? SingleFlightStatus::TimedOut
            : SingleFlightStatus::Cancelled;

        switch (node.m_state)
        {
            case NodeState::Waiting:
                assert(waitRes.Killed() || waitRes.TimedOut() || waitRes.Error());
                assert(node.m_leader != nullptr);
                node.m_leader->RemoveWaiter(&node);
                return SingleFlightResult<T>(cancelStatus);

            case NodeState::Aborted:
                return SingleFlightResult<T>(cancelStatus);

            case NodeState::Promoted:
                if (waitRes.Killed() || waitRes.TimedOut() || waitRes.Error() ||
                    detail::KillAwareWaitCancelled(ctx))
                {
                    HandoffOrAbortOnLeaderCancel(ctx, node);
                    return SingleFlightResult<T>(cancelStatus);
                }
                return ExecuteLeaderKill(ctx, node, fn);

            case NodeState::Completed:
                if (waitRes.Killed() || waitRes.TimedOut() || waitRes.Error())
                {
                    return SingleFlightResult<T>(cancelStatus);
                }
                return ConsumeFollowerResult(node);

            case NodeState::Leading:
                break;
        }

        assert(false);
        return SingleFlightResult<T>(SingleFlightStatus::Cancelled);
    }

    static SingleFlightResult<T> ConsumeFollowerResult(FlightNode& node)
    {
        if (node.m_exception)
        {
            std::rethrow_exception(node.m_exception);
        }
        if constexpr (std::is_void_v<T>)
        {
            return SingleFlightResult<void>::MakeCompleted(/*shared=*/true, /*led=*/false);
        }
        else
        {
            return SingleFlightResult<T>::MakeCompleted(
                /*shared=*/true, /*led=*/false, std::move(node.m_result.Ref()));
        }
    }

    Cooperator*                    m_owner{nullptr};
    Bucket*                        m_buckets{nullptr};
    size_t                         m_capacity{0};
    size_t                         m_occupied{0};
    [[no_unique_address]] Hash     m_hasher{};
    [[no_unique_address]] KeyEqual m_keyEqual{};
};

} // end namespace coop
