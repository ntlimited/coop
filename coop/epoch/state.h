#pragma once

#include <compare>
#include <cstdint>

namespace coop
{
namespace epoch
{

struct Manager;
struct RetireEntry;

// Epoch: strongly-typed monotonic counter value. Wraps uint64_t to prevent accidental
// mixing with unrelated integers and to give sentinels readable names.
//
// Sentinels:
//   Epoch::Unpinned() — zero, used in State slots to mean "not currently pinned"
//   Epoch::Alive()    — UINT64_MAX, used in Node::m_deathTxn to mean "not yet deleted"
//
struct Epoch
{
    static constexpr Epoch Unpinned() { return Epoch{0}; }
    static constexpr Epoch Alive()    { return Epoch{UINT64_MAX}; }

    Epoch() = default;
    constexpr explicit Epoch(uint64_t v) : m_value(v) {}

    bool IsUnpinned() const { return m_value == 0; }
    bool IsAlive()    const { return m_value == UINT64_MAX; }

    uint64_t Value() const { return m_value; }

    Epoch Next() const { return Epoch{m_value + 1}; }

    auto operator<=>(Epoch const&) const = default;

private:
    friend struct Manager;
    friend struct RetireEntry;
    uint64_t m_value{0};
};

// Per-context epoch participation. Two pin slots with clear ownership:
//
//   traversal:   held during data structure access. Short-lived, managed by coop internals
//                (Guard). Pinned on entry to a traversal, unpinned on exit. Prevents
//                reclamation of nodes that an active traversal might be walking through.
//
//   application: held for transaction lifetime or similar app-layer concerns. Long-lived,
//                managed entirely by the application. Coop never touches this slot. Prevents
//                reclamation of versions that a transaction's snapshot can still see.
//
// Epoch::Unpinned() means "not pinned." SafeEpoch scans both slots across all contexts
// plus manager-owned application pins; reclamation is blocked by the minimum live pin.
//
struct State
{
    Epoch traversal{Epoch::Unpinned()};
    Epoch application{Epoch::Unpinned()};
};

} // end namespace coop::epoch
} // end namespace coop
