#pragma once

#include <atomic>
#include <cstdint>
#include <liburing.h>
#include <mutex>

namespace coop::io
{
struct Uring;

// Separate from the target's SINGLE_ISSUER ring. Running cooperator senders bypass m_lock and
// m_sender via TrySendFrom() on their own native Uring while the target's m_inFlightPushes holds
// m_target live. External non-cooperator threads share the 32-entry non-SINGLE_ISSUER m_sender
// ring under m_lock using 1-syscall IOSQE_CQE_SKIP_SUCCESS submissions.
class WakeRing
{
public:
    ~WakeRing() { Close(); }
    // Probe once before accepting work; false selects the eventfd transport.
    bool Prepare();
    void Init(int target);
    void Close();
    int TargetFd() const noexcept { return m_target.load(std::memory_order_acquire); }
    bool TrySendFrom(Uring& senderRing);
    void Send();
    uint64_t AuxiliarySendCount() const noexcept;

private:
    void DrainCompletionsLocked();

    mutable std::mutex m_lock;
    io_uring m_sender{};
    std::atomic<int> m_target{-1};
    uint64_t m_auxiliarySends{0};
    bool m_initialized{false};
};
} // namespace coop::io
