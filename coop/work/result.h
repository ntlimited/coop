#pragma once

#include <cassert>
#include <cstdint>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>

namespace coop
{
namespace work
{

namespace detail
{

struct DeducedResult {};

template<typename R, typename Fn>
using ResolvedResult = std::conditional_t<
    std::is_same_v<R, DeducedResult>,
    std::invoke_result_t<Fn&>,
    R>;

// Inline aligned storage for a single value of type R (supports non-default-constructible and
// move-only types with zero heap allocation). Specialized for void so callers do not branch on
// storage member declarations.
//
template<typename R>
class ValueStorage
{
    static_assert(!std::is_reference_v<R>, "work result storage cannot hold a reference");

  public:
    ValueStorage() noexcept = default;

    ~ValueStorage()
    {
        Reset();
    }

    ValueStorage(ValueStorage&& other) noexcept(std::is_nothrow_move_constructible_v<R>)
    {
        if (other.m_engaged)
        {
            ::new (&m_storage) R(std::move(*other.Ptr()));
            m_engaged = true;
            other.Reset();
        }
    }

    ValueStorage& operator=(ValueStorage&& other) noexcept(std::is_nothrow_move_constructible_v<R>)
    {
        if (this != &other)
        {
            Reset();
            if (other.m_engaged)
            {
                ::new (&m_storage) R(std::move(*other.Ptr()));
                m_engaged = true;
                other.Reset();
            }
        }
        return *this;
    }

    ValueStorage(ValueStorage const&) = delete;
    ValueStorage& operator=(ValueStorage const&) = delete;

    template<typename... Args>
    void Emplace(Args&&... args) noexcept(std::is_nothrow_constructible_v<R, Args...>)
    {
        assert(!m_engaged);
        ::new (&m_storage) R(std::forward<Args>(args)...);
        m_engaged = true;
    }

    void Reset() noexcept
    {
        if (m_engaged)
        {
            Ptr()->~R();
            m_engaged = false;
        }
    }

    bool Engaged() const noexcept { return m_engaged; }

    R& Value() & noexcept
    {
        assert(m_engaged);
        return *Ptr();
    }

    R const& Value() const& noexcept
    {
        assert(m_engaged);
        return *Ptr();
    }

    R&& Value() && noexcept
    {
        assert(m_engaged);
        return std::move(*Ptr());
    }

    R* Ptr() noexcept { return std::launder(reinterpret_cast<R*>(&m_storage)); }
    R const* Ptr() const noexcept { return std::launder(reinterpret_cast<R const*>(&m_storage)); }

  private:
    bool m_engaged{false};
    alignas(R) unsigned char m_storage[sizeof(R)];
};

template<>
class ValueStorage<void>
{
  public:
    ValueStorage() noexcept = default;
    void Emplace() noexcept { m_engaged = true; }
    void Reset() noexcept { m_engaged = false; }
    bool Engaged() const noexcept { return m_engaged; }

  private:
    bool m_engaged{false};
};

} // end namespace detail

// Outcome status for kill- and deadline-aware Grid and BlockingPool operations.
//
enum class WorkStatus : uint8_t
{
    // The callable ran to completion and produced its value (or completed void).
    //
    Completed = 0,

    // Caller kill or deadline cancelled the operation before a stealer or worker thread claimed it;
    // the callable was never invoked.
    //
    Cancelled = 1,

    // Target domain was shut down or refused admission before running the callable; the callable
    // was never invoked.
    //
    Refused = 2,
};

// Move-only stack-resident outcome for value-returning kill-aware Grid / BlockingPool operations.
// Uses raw aligned storage so R does not need to be default-constructible and may be move-only.
//
template<typename R>
class WorkResult
{
    static_assert(!std::is_void_v<R>, "void kill-aware work calls return WorkStatus directly");
    static_assert(!std::is_reference_v<R>, "work callables must return void, value, or pointer");

  public:
    explicit WorkResult(WorkStatus status = WorkStatus::Cancelled) noexcept
    : m_status(status)
    {
        assert(status != WorkStatus::Completed);
    }

    WorkResult(WorkResult&& other) noexcept(std::is_nothrow_move_constructible_v<R>)
    : m_status(other.m_status)
    , m_storage(std::move(other.m_storage))
    {
    }

    WorkResult& operator=(WorkResult&& other) noexcept(std::is_nothrow_move_constructible_v<R>)
    {
        if (this != &other)
        {
            m_status = other.m_status;
            m_storage = std::move(other.m_storage);
        }
        return *this;
    }

    WorkResult(WorkResult const&) = delete;
    WorkResult& operator=(WorkResult const&) = delete;

    template<typename... Args>
    void EmplaceCompleted(Args&&... args) noexcept(std::is_nothrow_constructible_v<R, Args...>)
    {
        m_storage.Reset();
        m_storage.Emplace(std::forward<Args>(args)...);
        m_status = WorkStatus::Completed;
    }

    void SetStatus(WorkStatus status) noexcept
    {
        assert(status != WorkStatus::Completed);
        m_storage.Reset();
        m_status = status;
    }

    WorkStatus Status() const noexcept { return m_status; }
    explicit operator bool() const noexcept { return m_status == WorkStatus::Completed; }
    bool Ok() const noexcept { return m_status == WorkStatus::Completed; }
    bool Cancelled() const noexcept { return m_status == WorkStatus::Cancelled; }
    bool Refused() const noexcept { return m_status == WorkStatus::Refused; }

    R& Value() & noexcept
    {
        assert(m_status == WorkStatus::Completed);
        return m_storage.Value();
    }

    R const& Value() const& noexcept
    {
        assert(m_status == WorkStatus::Completed);
        return m_storage.Value();
    }

    R&& Value() && noexcept
    {
        assert(m_status == WorkStatus::Completed);
        return std::move(m_storage).Value();
    }

    R& operator*() & noexcept { return Value(); }
    R const& operator*() const& noexcept { return Value(); }
    R&& operator*() && noexcept { return std::move(*this).Value(); }

    R* operator->() noexcept
    {
        assert(m_status == WorkStatus::Completed);
        return m_storage.Ptr();
    }

    R const* operator->() const noexcept
    {
        assert(m_status == WorkStatus::Completed);
        return m_storage.Ptr();
    }

    std::optional<std::remove_cv_t<R>> ToOptional() &&
    {
        if (m_status != WorkStatus::Completed)
        {
            return std::nullopt;
        }
        return std::optional<std::remove_cv_t<R>>(std::move(m_storage).Value());
    }

  private:
    WorkStatus m_status{WorkStatus::Cancelled};
    detail::ValueStorage<std::remove_cv_t<R>> m_storage{};
};

using AskStatus = WorkStatus;
template<typename R>
using AskResult = WorkResult<R>;

using BlockingStatus = WorkStatus;
template<typename R>
using BlockingResult = WorkResult<R>;

namespace detail
{

template<typename R>
using WorkKillOutcome = std::conditional_t<
    std::is_void_v<R>,
    WorkStatus,
    WorkResult<std::remove_cv_t<R>>>;

template<typename R>
inline WorkKillOutcome<R> MakeWorkOutcomeStatus(WorkStatus status) noexcept
{
    assert(status != WorkStatus::Completed);
    if constexpr (std::is_void_v<R>)
    {
        return status;
    }
    else
    {
        return WorkResult<std::remove_cv_t<R>>(status);
    }
}

} // end namespace detail

} // end namespace work
} // end namespace coop
