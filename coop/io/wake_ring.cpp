#include "wake_ring.h"

#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>

#include "uring.h"

#ifndef IOSQE_CQE_SKIP_SUCCESS
#define IOSQE_CQE_SKIP_SUCCESS (1U << 6)
#endif

namespace coop::io
{
namespace
{
    constexpr unsigned kSenderEntries = 32;

    [[noreturn]] void WakeFailure(char const* operation, int error)
    {
        std::fprintf(stderr, "coop wake ring %s failed: %d\n", operation, error);
        std::abort();
    }
} // namespace

bool WakeRing::Prepare()
{
    std::lock_guard lock(m_lock);
    if (m_initialized)
        return true;
    int ret = io_uring_queue_init(kSenderEntries, &m_sender, 0);
    if (ret < 0)
        return false;
    // Select the COLD transport during construction, before Submit can accept work.
    // Stack-owned probe storage avoids liburing's allocating get_probe convenience API.
    alignas(io_uring_probe) unsigned char
        storage[sizeof(io_uring_probe) + 256 * sizeof(io_uring_probe_op)]{};
    auto* probe = reinterpret_cast<io_uring_probe*>(storage);
    ret = io_uring_register_probe(&m_sender, probe, 256);
    if (ret < 0 || !io_uring_opcode_supported(probe, IORING_OP_MSG_RING))
    {
        io_uring_queue_exit(&m_sender);
        return false;
    }
    m_initialized = true;
    return true;
}

void WakeRing::Init(int target)
{
    std::lock_guard lock(m_lock);
    assert(m_initialized);
    m_target.store(target, std::memory_order_release);
}

void WakeRing::Close()
{
    std::lock_guard lock(m_lock);
    if (!m_initialized)
        return;
    m_target.store(-1, std::memory_order_release);
    m_initialized = false;
    io_uring_queue_exit(&m_sender);
}

uint64_t WakeRing::AuxiliarySendCount() const noexcept
{
    std::lock_guard lock(m_lock);
    return m_auxiliarySends;
}

void WakeRing::DrainCompletionsLocked()
{
    unsigned head;
    io_uring_cqe* cqe;
    unsigned seen = 0;
    io_uring_for_each_cqe(&m_sender, head, cqe)
    {
        if (cqe->res < 0 && cqe->res != -EBADF)
            WakeFailure("delivery", cqe->res);
        ++seen;
    }
    if (seen)
        io_uring_cq_advance(&m_sender, seen);
}

bool WakeRing::TrySendFrom(Uring& senderRing)
{
    if (!senderRing.IsInitialized() || senderRing.RingFd() < 0 ||
        (senderRing.Ring()->flags & IORING_SETUP_SQPOLL) != 0)
    {
        return false;
    }

    int const target = TargetFd();
    if (target < 0)
    {
        return true; // Before Launch or after its final drain.
    }

    auto* sqe = senderRing.GetSqe();
    if (!sqe)
    {
        return false;
    }

    io_uring_prep_msg_ring(sqe, target, 0, 0, 0);
    sqe->flags |= IOSQE_CQE_SKIP_SUCCESS;
    io_uring_sqe_set_data64(sqe, 0);

    // Flush immediately so the cold target wakes without waiting for sender's batch boundary,
    // and so io_uring_enter synchronously consumes `target` while InFlightPushGuard holds the
    // target ring open. Coalesces any already-pending SQEs on senderRing in the same enter.
    while (senderRing.HasPendingSubmissions())
    {
        senderRing.Submit();
    }
    return true;
}

void WakeRing::Send()
{
    std::lock_guard lock(m_lock);
    int const target = m_target.load(std::memory_order_relaxed);
    if (target < 0)
        return; // Before Launch or after its final drain.

    DrainCompletionsLocked();

    auto* sqe = io_uring_get_sqe(&m_sender);
    if (!sqe)
    {
        int flushRet;
        do
        {
            flushRet = io_uring_submit(&m_sender);
        } while (flushRet == -EINTR);
        if (flushRet < 0)
            WakeFailure("submit", flushRet);
        DrainCompletionsLocked();
        sqe = io_uring_get_sqe(&m_sender);
        if (!sqe)
        {
            io_uring_cqe* cqe = nullptr;
            int waitRet;
            do
            {
                waitRet = io_uring_wait_cqe(&m_sender, &cqe);
            } while (waitRet == -EINTR);
            if (waitRet < 0)
                WakeFailure("wait", waitRet);
            DrainCompletionsLocked();
            sqe = io_uring_get_sqe(&m_sender);
            if (!sqe)
                WakeFailure("get_sqe", -ENOSPC);
        }
    }

    io_uring_prep_msg_ring(sqe, target, 0, 0, 0);
    sqe->flags |= IOSQE_CQE_SKIP_SUCCESS;
    io_uring_sqe_set_data64(sqe, 0);

    int ret;
    do
    {
        ret = io_uring_submit(&m_sender);
    } while (ret == -EINTR);
    if (ret < 0)
        WakeFailure("submit", ret);

    ++m_auxiliarySends;
    DrainCompletionsLocked();
}
} // namespace coop::io
