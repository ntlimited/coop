#include <arpa/inet.h>
#include <algorithm>
#include <atomic>
#include <array>
#include <sys/sendfile.h>
#include <cerrno>
#include <csignal>
#include <pthread.h>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <iterator>
#include <memory>
#include <netinet/in.h>
#include <poll.h>
#include <optional>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include <gtest/gtest.h>

#include "coop/continuation.h"
#include "coop/coordinator.h"
#include "coop/coordinate_with.h"
#include "coop/self.h"
#include "coop/signal.h"

#include "coop/io/accept.h"
#include "coop/io/armed_accept.h"
#include "coop/io/connect.h"
#include "coop/io/descriptor.h"
#include "coop/io/handle.h"
#include "coop/io/poll.h"
#include "coop/io/recv.h"
#include "coop/io/resolve.h"
#include "coop/io/send.h"
#include "coop/io/block_limits.h"
#include "coop/io/pipe_pool.h"
#include "coop/io/sendfile.h"
#include "coop/io/splice.h"
#include "coop/io/statx.h"
#include "coop/io/shutdown_on_kill.h"
#include "coop/io/uring.h"

#include "coop/time/interval.h"
#include "coop/time/sleep.h"

#include "test_helpers.h"

namespace
{
std::atomic<bool> interruptNextSendfile{false};
std::atomic<int> cancelAfterSendfilePrefix{0};
std::atomic<size_t> signalAfterSendfilePrefix{0};
std::atomic<bool> failAfterSendfilePrefix{false};
std::atomic<bool> failNextSendfile{false};
std::atomic<off_t> failedSendfileOffset{-1};
}

extern "C" ssize_t __real_sendfile(int, int, off_t*, size_t);
__attribute__((no_sanitize("thread")))
extern "C" ssize_t __wrap_sendfile(int out, int in, off_t* offset, size_t count)
{
    if (interruptNextSendfile.exchange(false)) { errno = EINTR; return -1; }
    if (int cancel = cancelAfterSendfilePrefix.exchange(0))
    {
        ssize_t result = __real_sendfile(out, in, offset, std::min(size_t{3}, count));
        if (result > 0)
        {
            auto* ctx = coop::Self();
            if (cancel == 1) ctx->KillSelf(coop::KillCause::Kill);
            else ctx->SetDeadline(ctx->GetCooperator()->NowUs() - 1);
        }
        return result;
    }
    if (failNextSendfile.exchange(false))
    {
        failedSendfileOffset.store(*offset);
        pthread_kill(pthread_self(), SIGPIPE);
        errno = EPIPE;
        return -1;
    }
    if (size_t prefix = signalAfterSendfilePrefix.exchange(0))
    {
        // Model a later splice failure after the syscall accepted an earlier chunk.
        // The prefix is sent through the real syscall and must remain observable.
        ssize_t result = __real_sendfile(out, in, offset, std::min(prefix, count));
        if (result > 0)
        {
            failNextSendfile.store(failAfterSendfilePrefix.exchange(false));
            pthread_kill(pthread_self(), SIGPIPE);
            errno = EPIPE;
        }
        return result;
    }
    return __real_sendfile(out, in, offset, count);
}

namespace
{

// Helper that creates a AF_UNIX socketpair and wraps both ends in Descriptors.
//
struct SocketPair
{
    int fds[2];

    SocketPair()
    {
        int ret = socketpair(AF_UNIX, SOCK_STREAM, 0, fds);
        assert(ret == 0);
        std::ignore = ret;
    }

    ~SocketPair()
    {
        if (fds[0] >= 0) close(fds[0]);
        if (fds[1] >= 0) close(fds[1]);
    }
};

struct ListeningSocket
{
    int fd{-1};

    ListeningSocket()
    {
        fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        assert(fd >= 0);

        int on = 1;
        int ret = setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
        assert(ret == 0);

        struct sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;

        ret = bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
        assert(ret == 0);
        ret = listen(fd, 8);
        assert(ret == 0);
    }

    ~ListeningSocket()
    {
        if (fd >= 0) close(fd);
    }
};

// Own the DNS endpoint and its answer so resolution tests need no external nameserver.
// A bounded native responder lets the client exercise its cooperative UDP operations.
//
void ResolveFromLoopback(bool missing)
{
    test::RunInCooperator([missing](coop::Context*)
    {
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        ASSERT_GE(fd, 0);
        coop::io::Descriptor server(fd);
        sockaddr_in nameserver{};
        nameserver.sin_family = AF_INET;
        nameserver.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ASSERT_EQ(bind(fd, reinterpret_cast<sockaddr*>(&nameserver), sizeof(nameserver)), 0);
        socklen_t addressSize = sizeof(nameserver);
        ASSERT_EQ(getsockname(fd, reinterpret_cast<sockaddr*>(&nameserver), &addressSize), 0);

        std::jthread responder([fd, missing]
        {
            pollfd ready{.fd = fd, .events = POLLIN};
            ASSERT_EQ(::poll(&ready, 1, 3000), 1);
            uint8_t query[512];
            sockaddr_in client{};
            socklen_t clientSize = sizeof(client);
            ssize_t size = recvfrom(fd, query, sizeof(query), 0,
                reinterpret_cast<sockaddr*>(&client), &clientSize);
            ASSERT_GE(size, 12);
            std::vector<uint8_t> reply(query, query + size);
            reply[2] = 0x81;
            reply[3] = missing ? 0x83 : 0x80;
            if (!missing)
            {
                reply[7] = 1;
                // Associated IN A answer, with its owner compressed to the original question.
                //
                const uint8_t answer[] = {
                    0xc0, 12, 0, 1, 0, 1, 0, 0, 0, 0, 0, 4, 127, 0, 0, 1};
                reply.insert(reply.end(), std::begin(answer), std::end(answer));
            }
            EXPECT_EQ(sendto(fd, reply.data(), reply.size(), 0,
                reinterpret_cast<sockaddr*>(&client), clientSize),
                static_cast<ssize_t>(reply.size()));
        });

        coop::io::ResolverConfig config{
            .nameservers = std::span<const sockaddr_in>(&nameserver, 1),
            .hosts = {},
            .timeout = std::chrono::seconds(2),
            .attempts = 1,
        };
        in_addr result{};
        int ret = coop::io::Resolve4(config, "answer.example.test", &result);
        EXPECT_EQ(ret, missing ? -ENOENT : 0);
        EXPECT_EQ(result.s_addr, missing ? 0u : htonl(INADDR_LOOPBACK));
    });
}

} // end anonymous namespace

namespace
{

class CompletedIoCancellationTest : public ::testing::TestWithParam<bool>
{
};

// Use an already elapsed absolute deadline, so the test does not depend on a clock advancing
// between preparation and the kill-aware wait. A completed operation needs no further wait.
//
void CancelIoTestContext(coop::Context* ctx, bool deadline)
{
    if (deadline)
        ctx->SetDeadline(1);
    else
        ctx->KillSelf(coop::KillCause::Drain);
}

TEST_P(CompletedIoCancellationTest, ReapedAcceptPreservesDescriptor)
{
    test::RunInCooperator([deadline = GetParam()](coop::Context* ctx)
    {
        ListeningSocket listener;
        sockaddr_in address{};
        socklen_t length = sizeof(address);
        ASSERT_EQ(::getsockname(listener.fd, reinterpret_cast<sockaddr*>(&address), &length), 0);
        coop::io::Descriptor client(::socket(AF_INET, SOCK_STREAM, 0));
        ASSERT_GE(client.m_fd, 0);
        ASSERT_EQ(::connect(client.m_fd, reinterpret_cast<sockaddr*>(&address), length), 0);
        const char payload = 'a';
        ASSERT_EQ(::send(client.m_fd, &payload, 1, MSG_NOSIGNAL), 1);

        coop::io::Descriptor listening(coop::io::borrowed, listener.fd);
        coop::Coordinator coord;
        coop::io::Handle handle(ctx, listening, &coord);
        ASSERT_TRUE(coop::io::Accept(handle, nullptr, nullptr, SOCK_NONBLOCK));
        int acceptedFd = handle.WaitWithoutYield();
        ASSERT_GE(acceptedFd, 0);
        // Own the actual kernel-created descriptor even on the failing baseline.
        coop::io::Descriptor accepted(acceptedFd);
        ASSERT_FALSE(coord.IsHeld());
        CancelIoTestContext(ctx, deadline);

        EXPECT_EQ(handle.WaitKill(), acceptedFd);
        EXPECT_EQ(handle.Result(), acceptedFd);
        char received{};
        EXPECT_EQ(::recv(accepted.m_fd, &received, 1, MSG_DONTWAIT), 1);
        EXPECT_EQ(received, payload);
        EXPECT_FALSE(coord.IsHeld());
        EXPECT_TRUE(ctx->IsKilled());
        EXPECT_EQ(ctx->WhyKilled(), deadline ? coop::KillCause::Deadline : coop::KillCause::Drain);
    });
}

TEST_P(CompletedIoCancellationTest, ReapedRecvPreservesTransferredBytes)
{
    test::RunInCooperator([deadline = GetParam()](coop::Context* ctx)
    {
        SocketPair sockets;
        coop::io::Descriptor reader(coop::io::borrowed, sockets.fds[0]);
        const char payload[] = "received";
        ASSERT_EQ(::send(sockets.fds[1], payload, sizeof(payload), MSG_NOSIGNAL),
            static_cast<ssize_t>(sizeof(payload)));
        char received[sizeof(payload)]{};
        coop::Coordinator coord;
        coop::io::Handle handle(ctx, reader, &coord);
        ASSERT_TRUE(coop::io::Recv(handle, received, sizeof(received)));
        ASSERT_EQ(handle.WaitWithoutYield(), static_cast<int>(sizeof(payload)));
        ASSERT_FALSE(coord.IsHeld());
        CancelIoTestContext(ctx, deadline);

        EXPECT_EQ(handle.WaitKill(), static_cast<int>(sizeof(payload)));
        EXPECT_EQ(memcmp(received, payload, sizeof(payload)), 0);
        char extra{};
        EXPECT_EQ(::recv(sockets.fds[0], &extra, 1, MSG_DONTWAIT), -1);
        EXPECT_EQ(errno, EAGAIN);
        EXPECT_FALSE(coord.IsHeld());
        EXPECT_TRUE(ctx->IsKilled());
        EXPECT_EQ(ctx->WhyKilled(), deadline ? coop::KillCause::Deadline : coop::KillCause::Drain);
    });
}

TEST_P(CompletedIoCancellationTest, ReapedSendPreservesTransferredBytes)
{
    test::RunInCooperator([deadline = GetParam()](coop::Context* ctx)
    {
        SocketPair sockets;
        coop::io::Descriptor writer(coop::io::borrowed, sockets.fds[0]);
        const char payload[] = "sent";
        coop::Coordinator coord;
        coop::io::Handle handle(ctx, writer, &coord);
        ASSERT_TRUE(coop::io::Send(handle, payload, sizeof(payload), MSG_NOSIGNAL));
        ASSERT_EQ(handle.WaitWithoutYield(), static_cast<int>(sizeof(payload)));
        ASSERT_FALSE(coord.IsHeld());
        CancelIoTestContext(ctx, deadline);

        EXPECT_EQ(handle.WaitKill(), static_cast<int>(sizeof(payload)));
        char received[sizeof(payload)]{};
        EXPECT_EQ(::recv(sockets.fds[1], received, sizeof(received), MSG_DONTWAIT),
            static_cast<ssize_t>(sizeof(payload)));
        EXPECT_EQ(memcmp(received, payload, sizeof(payload)), 0);
        EXPECT_FALSE(coord.IsHeld());
        EXPECT_TRUE(ctx->IsKilled());
        EXPECT_EQ(ctx->WhyKilled(), deadline ? coop::KillCause::Deadline : coop::KillCause::Drain);
    });
}

TEST_P(CompletedIoCancellationTest, PendingAcceptCancelsAndDrainsBeforeReturn)
{
    test::RunInCooperator([deadline = GetParam()](coop::Context* ctx)
    {
        ListeningSocket listener;
        coop::io::Descriptor listening(coop::io::borrowed, listener.fd);
        // Start scheduler-owned notification IO before measuring this operation.
        ctx->Yield(true);
        auto* ring = coop::GetUring();
        int baseline = ring->PendingOps();
        coop::Coordinator coord;
        coop::io::Handle handle(ctx, listening, &coord);
        ASSERT_TRUE(coop::io::Accept(handle));
        ring->Poll();
        ASSERT_TRUE(coord.IsHeld());
        CancelIoTestContext(ctx, deadline);

        EXPECT_EQ(handle.WaitKill(), -ECANCELED);
        // Return must establish final resource ownership, before the Handle destructor runs.
        EXPECT_EQ(ring->PendingOps(), baseline);
        EXPECT_FALSE(coord.IsHeld());
        if (!coord.IsHeld()) EXPECT_EQ(handle.Result(), -ECANCELED);
        EXPECT_EQ(ctx->WhyKilled(), deadline ? coop::KillCause::Deadline : coop::KillCause::Drain);
    });
}

TEST_P(CompletedIoCancellationTest, PendingRecvCancelsAndDrainsBeforeReturn)
{
    test::RunInCooperator([deadline = GetParam()](coop::Context* ctx)
    {
        SocketPair sockets;
        coop::io::Descriptor reader(coop::io::borrowed, sockets.fds[0]);
        // Start scheduler-owned notification IO before measuring this operation.
        ctx->Yield(true);
        auto* ring = coop::GetUring();
        int baseline = ring->PendingOps();
        char received{};
        coop::Coordinator coord;
        coop::io::Handle handle(ctx, reader, &coord);
        ASSERT_TRUE(coop::io::Recv(handle, &received, 1));
        ring->Poll();
        ASSERT_TRUE(coord.IsHeld());
        CancelIoTestContext(ctx, deadline);

        EXPECT_EQ(handle.WaitKill(), -ECANCELED);
        EXPECT_EQ(received, '\0');
        EXPECT_EQ(ring->PendingOps(), baseline);
        EXPECT_FALSE(coord.IsHeld());
        if (!coord.IsHeld()) EXPECT_EQ(handle.Result(), -ECANCELED);
        EXPECT_EQ(ctx->WhyKilled(), deadline ? coop::KillCause::Deadline : coop::KillCause::Drain);
    });
}

TEST_P(CompletedIoCancellationTest, PendingSendCancelsAndDrainsBeforeReturn)
{
    test::RunInCooperator([deadline = GetParam()](coop::Context* ctx)
    {
        SocketPair sockets;
        coop::io::Descriptor writer(coop::io::borrowed, sockets.fds[0]);
        char fill[4096]{};
        ssize_t n;
        do
        {
            n = ::send(sockets.fds[0], fill, sizeof(fill), MSG_DONTWAIT | MSG_NOSIGNAL);
        } while (n > 0);
        ASSERT_EQ(n, -1);
        ASSERT_EQ(errno, EAGAIN);

        // Start scheduler-owned notification IO before measuring this operation.
        ctx->Yield(true);
        auto* ring = coop::GetUring();
        int baseline = ring->PendingOps();
        const char payload = 'x';
        coop::Coordinator coord;
        coop::io::Handle handle(ctx, writer, &coord);
        ASSERT_TRUE(coop::io::Send(handle, &payload, 1, MSG_NOSIGNAL));
        ring->Poll();
        ASSERT_TRUE(coord.IsHeld());
        CancelIoTestContext(ctx, deadline);

        EXPECT_EQ(handle.WaitKill(), -ECANCELED);
        EXPECT_EQ(ring->PendingOps(), baseline);
        EXPECT_FALSE(coord.IsHeld());
        if (!coord.IsHeld()) EXPECT_EQ(handle.Result(), -ECANCELED);
        EXPECT_EQ(ctx->WhyKilled(), deadline ? coop::KillCause::Deadline : coop::KillCause::Drain);
    });
}

TEST_P(CompletedIoCancellationTest, DeferredRecvPreservesCompletionThatBeatsCancel)
{
    test::RunInCooperator([deadline = GetParam()](coop::Context* ctx)
    {
        SocketPair sockets;
        SocketPair idleSockets;
        coop::io::Descriptor reader(coop::io::borrowed, sockets.fds[0]);
        coop::io::Descriptor idleReader(coop::io::borrowed, idleSockets.fds[0]);
        auto* ring = coop::GetUring();
        // Queue genuine pending receives to force WaitKill's deferred-submit branch. There is
        // no Poll or yield before the target's cancellation gate, so its CQE is not yet reaped.
        std::array<coop::Coordinator, 8> idleCoordinators;
        char idleBuffers[8]{};
        std::array<std::optional<coop::io::Handle>, 8> idleHandles;
        for (size_t i = 0; i < idleHandles.size(); ++i)
        {
            idleHandles[i].emplace(ctx, idleReader, &idleCoordinators[i]);
            ASSERT_TRUE(coop::io::Recv(*idleHandles[i], &idleBuffers[i], 1));
        }
        const char payload[] = "completed before cancel";
        ASSERT_EQ(::send(sockets.fds[1], payload, sizeof(payload), MSG_NOSIGNAL),
            static_cast<ssize_t>(sizeof(payload)));
        char received[sizeof(payload)]{};
        int result;
        {
            coop::Coordinator coord;
            coop::io::Handle handle(ctx, reader, &coord);
            ASSERT_TRUE(coop::io::Recv(handle, received, sizeof(received)));
            ASSERT_TRUE(coord.IsHeld());
            ASSERT_GT(ring->PendingOps(), 8);
            CancelIoTestContext(ctx, deadline);
            // The ready recv SQE is ahead of its cancel SQE. Its native inline completion wins;
            // cancellation must drain the original CQE and report the actual transferred count.
            result = handle.WaitKill();
            EXPECT_FALSE(coord.IsHeld());
        }
        EXPECT_EQ(result, static_cast<int>(sizeof(payload)));
        EXPECT_EQ(memcmp(received, payload, sizeof(payload)), 0);
    });
}

TEST_P(CompletedIoCancellationTest, PendingLinkedRecvDrainsTimeoutAndCancelAcknowledgment)
{
    test::RunInCooperator([deadline = GetParam()](coop::Context* ctx)
    {
        SocketPair sockets;
        coop::io::Descriptor reader(coop::io::borrowed, sockets.fds[0]);
        // Start scheduler-owned notification IO before measuring this operation.
        ctx->Yield(true);
        auto* ring = coop::GetUring();
        int baseline = ring->PendingOps();
        char received{};
        coop::Coordinator coord;
        coop::io::Handle handle(ctx, reader, &coord);
        ASSERT_TRUE(coop::io::Recv(handle, &received, 1, 0, std::chrono::seconds(30)));
        ring->Poll();
        ASSERT_TRUE(coord.IsHeld());
        CancelIoTestContext(ctx, deadline);

        EXPECT_EQ(handle.WaitKill(), -ECANCELED);
        EXPECT_EQ(ring->PendingOps(), baseline);
        EXPECT_FALSE(coord.IsHeld());
        EXPECT_FALSE(handle.TimedOut());
        if (!coord.IsHeld()) EXPECT_EQ(handle.Result(), -ECANCELED);
    });
}

INSTANTIATE_TEST_SUITE_P(KillAndDeadline, CompletedIoCancellationTest,
    ::testing::Bool(), [](const ::testing::TestParamInfo<bool>& info)
    {
        return info.param ? "Deadline" : "Kill";
    });

} // end anonymous namespace

TEST(IoTest, RecvCompletes)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        SocketPair sp;
        auto* uring = coop::GetUring();
        coop::io::Descriptor reader(sp.fds[0], uring);
        coop::io::Descriptor writer(sp.fds[1], uring);

        const char* msg = "hello";
        int sent = coop::io::Send(writer, msg, strlen(msg));
        ASSERT_EQ(sent, 5);

        char buf[64] = {};
        int received = coop::io::Recv(reader, buf, sizeof(buf));
        ASSERT_EQ(received, 5);
        EXPECT_EQ(memcmp(buf, "hello", 5), 0);
    });
}

TEST(IoTest, RecvTimesOut)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        SocketPair sp;
        auto* uring = coop::GetUring();
        coop::io::Descriptor reader(sp.fds[0], uring);

        // Recv on an empty socket with a short timeout
        //
        char buf[64] = {};
        int result = coop::io::Recv(
            reader, buf, sizeof(buf), 0,
            std::chrono::milliseconds(50));

        EXPECT_EQ(result, -ETIMEDOUT);
    });
}

// A timed operation is two linked SQEs and must never be split across a submit. Fill the SQ so
// exactly `freeSlots` remain, then issue a timed Recv with no yield or Poll in between. A rescue
// write on an OS thread bounds the test if the timeout is lost; the Recv must time out first.
//
static void RecvTimeoutWithFreeSlots(unsigned freeSlots, bool failFlush = false)
{
    test::RunInCooperator([freeSlots, failFlush](coop::Context* ctx)
    {
        SocketPair sp;
        auto* uring = coop::GetUring();
        coop::io::Descriptor reader(sp.fds[0], uring);
        sp.fds[0] = -1;
        uring->Poll();

        // Each filler owns a real Handle so its completion obeys the normal CQE lifecycle.
        //
        std::vector<std::unique_ptr<coop::Coordinator>> coordinators;
        std::vector<std::unique_ptr<coop::io::Handle>> handles;
        while (io_uring_sq_space_left(uring->Ring()) > freeSlots)
        {
            coordinators.push_back(std::make_unique<coop::Coordinator>());
            handles.push_back(std::make_unique<coop::io::Handle>(
                ctx, uring, coordinators.back().get()));
            auto* sqe = uring->GetSqe();
            ASSERT_NE(sqe, nullptr);
            io_uring_prep_nop(sqe);
            handles.back()->Submit(sqe);
        }
        ASSERT_EQ(io_uring_sq_space_left(uring->Ring()), freeSlots);

        std::thread rescue([fd = sp.fds[1]]
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            (void)::write(fd, "x", 1);
        });
        char byte = 0;
#ifndef NDEBUG
        // The flush that would make room fails: the pair must be refused whole, not split and not
        // dereferenced as a null SQE.
        //
        if (failFlush) coop::io::Uring::SetInjectedEnterError(-EBUSY);
#endif
        int result = coop::io::Recv(reader, &byte, 1, 0, std::chrono::milliseconds(5));
        rescue.join();
        EXPECT_EQ(result, failFlush ? -EAGAIN : -ETIMEDOUT);

        for (auto& handle : handles)
        {
            EXPECT_EQ(handle->Wait(), 0);
        }
    });
}

TEST(IoTest, RecvTimeoutWithNoFreeSqeSlot)  { RecvTimeoutWithFreeSlots(0); }
TEST(IoTest, RecvTimeoutWithOneFreeSqeSlot) { RecvTimeoutWithFreeSlots(1); }
TEST(IoTest, RecvTimeoutWithTwoFreeSqeSlots) { RecvTimeoutWithFreeSlots(2); }
#ifndef NDEBUG
TEST(IoTest, RecvTimeoutRefusedWhenFlushFailsWithOneFreeSqeSlot)
{
    RecvTimeoutWithFreeSlots(1, true);
}
#endif

TEST(IoTest, RecvCompletesBeforeTimeout)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        SocketPair sp;
        auto* uring = coop::GetUring();
        coop::io::Descriptor reader(sp.fds[0], uring);
        coop::io::Descriptor writer(sp.fds[1], uring);

        // Write first, then recv with a generous timeout — data should arrive immediately
        //
        const char* msg = "world";
        int sent = coop::io::Send(writer, msg, strlen(msg));
        ASSERT_EQ(sent, 5);

        char buf[64] = {};
        int result = coop::io::Recv(
            reader, buf, sizeof(buf), 0,
            std::chrono::milliseconds(5000));

        ASSERT_EQ(result, 5);
        EXPECT_EQ(memcmp(buf, "world", 5), 0);
    });
}

TEST(IoTest, CancelPendingRecv)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        SocketPair sp;
        auto* uring = coop::GetUring();
        coop::io::Descriptor reader(sp.fds[0], uring);

        coop::Coordinator coord;
        coop::io::Handle handle(ctx, reader, &coord);

        char buf[64] = {};
        bool ok = coop::io::Recv(handle, buf, sizeof(buf));
        ASSERT_TRUE(ok);

        // Cancel the in-flight recv
        //
        handle.Cancel();

        int result = handle.Wait();
        EXPECT_EQ(result, -ECANCELED);
    });
}

// A continuation registered on a Handle's coordinator fires straight from the io_uring CQE: the
// completion runs Finalize -> coord.Release(ctx, false), which drains the continuation as a
// function call (no extra context). This is the async IO decomposition the continuation work is
// for -- register the next stage on the completion instead of parking a context to await it.
//
TEST(IoTest, ContinuationFiresFromCqe)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        SocketPair sp;
        auto* uring = coop::GetUring();
        coop::io::Descriptor reader(sp.fds[0], uring);

        coop::Coordinator coord;
        coop::io::Handle handle(ctx, reader, &coord);

        char buf[64] = {};
        ASSERT_TRUE(coop::io::Recv(handle, buf, sizeof(buf)));

        bool fired = false;
        auto c = coord.Continue([&](coop::Coordinator*)
        {
            fired = true;
            return handle.Result();
        });

        // Drive the recv to completion from the peer end.
        //
        const char msg[] = "hello";
        ASSERT_EQ(::write(sp.fds[1], msg, sizeof(msg)), (ssize_t)sizeof(msg));

        // Await parks this context; the loop polls uring, the CQE runs Finalize -> Release ->
        // the continuation drains and fires -> the completion latch wakes us with the result.
        //
        int n = c.Await();
        EXPECT_TRUE(fired);
        EXPECT_EQ(n, (int)sizeof(msg));
        EXPECT_STREQ(buf, "hello");
    });
}

// Same path with a detached (self-owning) continuation: it fires from the CQE drain, self-frees,
// and signals completion. No awaiter is parked on the IO at all -- the high-fan-out shape.
//
TEST(IoTest, DetachedContinuationFiresFromCqe)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        SocketPair sp;
        auto* uring = coop::GetUring();
        coop::io::Descriptor reader(sp.fds[0], uring);

        coop::Coordinator coord;
        coop::io::Handle handle(ctx, reader, &coord);

        char buf[64] = {};
        ASSERT_TRUE(coop::io::Recv(handle, buf, sizeof(buf)));

        coop::Signal done(ctx);
        int received = -1;
        coord.ContinueDetached([&](coop::Coordinator*)
        {
            received = handle.Result();
            done.Notify(nullptr, /*schedule=*/false);   // wake the test from the drain
        });

        const char msg[] = "world";
        ASSERT_EQ(::write(sp.fds[1], msg, sizeof(msg)), (ssize_t)sizeof(msg));

        done.Wait(ctx);                                 // until the detached continuation fires
        EXPECT_EQ(received, (int)sizeof(msg));
        EXPECT_STREQ(buf, "world");
    });
}

TEST(IoTest, RAIICancelOnDestroy)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        SocketPair sp;
        auto* uring = coop::GetUring();
        coop::io::Descriptor reader(sp.fds[0], uring);

        // Submit a recv inside an inner scope; the Handle destructor should cancel and drain
        //
        {
            coop::Coordinator coord;
            coop::io::Handle handle(ctx, reader, &coord);

            char buf[64] = {};
            bool ok = coop::io::Recv(handle, buf, sizeof(buf));
            ASSERT_TRUE(ok);

            // Handle goes out of scope here — destructor calls Cancel() + Flash()
            //
        }

        // If we get here without crashing, the RAII cancel worked
        //
        SUCCEED();
    });
}

TEST(IoTest, AsyncAcceptCanBeKilledWithoutInboundConnection)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        ListeningSocket listener;
        auto* uring = coop::GetUring();

        coop::Coordinator ready;
        ready.TryAcquire(ctx);

        coop::Context::Handle childHandle;
        bool killed = false;
        bool done = false;

        ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            coop::io::Descriptor desc(coop::io::borrowed, listener.fd, uring);
            coop::Coordinator coord;
            coop::io::Handle handle(child, desc, &coord);

            bool ok = coop::io::Accept(handle);
            ASSERT_TRUE(ok);

            ready.Release(child, false);

            auto result = coop::CoordinateWithKill(child, &coord);
            killed = result.Killed();
            if (!result.Killed())
            {
                coord.Release(child, false);
                int acceptedFd = handle.Result();
                if (acceptedFd >= 0)
                {
                    ::close(acceptedFd);
                }
            }
            done = true;
        }, &childHandle);

        ready.Acquire(ctx);
        ready.Release(ctx, false);

        childHandle.Kill();
        while (!done)
        {
            ctx->Yield(true);
        }

        EXPECT_TRUE(killed);
    });
}

TEST(IoTest, WaitKillCancelsBlockedRecv)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        SocketPair sp;
        auto* uring = coop::GetUring();
        coop::io::Descriptor reader(sp.fds[0], uring);

        coop::Coordinator ready;
        ready.TryAcquire(ctx);

        coop::Context::Handle childHandle;
        int result = 0;
        bool done = false;

        ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            coop::Coordinator coord;
            coop::io::Handle handle(child, reader, &coord);

            char buf[64] = {};
            bool ok = coop::io::Recv(handle, buf, sizeof(buf));
            ASSERT_TRUE(ok);

            ready.Release(child, false);

            result = handle.WaitKill();
            done = true;
        }, &childHandle);

        ready.Acquire(ctx);
        ready.Release(ctx, false);

        childHandle.Kill();
        while (!done)
        {
            ctx->Yield(true);
        }

        EXPECT_EQ(result, -ECANCELED);
    });
}

TEST(IoTest, RecvKillReturnsCanceledWithoutInboundData)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        SocketPair sp;
        auto* uring = coop::GetUring();
        coop::Coordinator ready;
        ready.TryAcquire(ctx);

        coop::Context::Handle childHandle;
        int result = 0;
        bool done = false;

        ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            coop::io::Descriptor reader(sp.fds[0], uring);
            char buf[64] = {};
            ready.Release(child, false);
            result = coop::io::RecvKill(reader, buf, sizeof(buf));
            done = true;
        }, &childHandle);

        ready.Acquire(ctx);
        ready.Release(ctx, false);

        childHandle.Kill();
        while (!done)
        {
            ctx->Yield(true);
        }

        EXPECT_EQ(result, -ECANCELED);
    });
}

TEST(IoTest, PollKillReturnsCanceledWithoutReadiness)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        SocketPair sp;
        auto* uring = coop::GetUring();
        coop::Coordinator ready;
        ready.TryAcquire(ctx);

        coop::Context::Handle childHandle;
        int result = 0;
        bool done = false;

        ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            coop::io::Descriptor reader(sp.fds[0], uring);
            ready.Release(child, false);
            result = coop::io::PollKill(reader, POLLIN);
            done = true;
        }, &childHandle);

        ready.Acquire(ctx);
        ready.Release(ctx, false);

        childHandle.Kill();
        while (!done)
        {
            ctx->Yield(true);
        }

        EXPECT_EQ(result, -ECANCELED);
    });
}

TEST(IoTest, ShutdownOnKillGuardWakesBlockingRecv)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        SocketPair sp;
        auto* uring = coop::GetUring();
        coop::Coordinator ready;
        ready.TryAcquire(ctx);

        coop::Context::Handle childHandle;
        int result = 1;
        bool done = false;

        ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            coop::io::Descriptor reader(sp.fds[0], uring);
            coop::io::ShutdownOnKillGuard shutdownGuard(child, reader);

            char buf[64] = {};
            ready.Release(child, false);
            result = coop::io::Recv(reader, buf, sizeof(buf));
            done = true;
        }, &childHandle);

        ready.Acquire(ctx);
        ready.Release(ctx, false);

        childHandle.Kill();
        while (!done)
        {
            ctx->Yield(true);
        }

        EXPECT_LE(result, 0);
    });
}

// -------------------------------------------------------------------------------------
// Sendfile tests
// -------------------------------------------------------------------------------------

TEST(IoTest, Sendfile)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        SocketPair sp;
        auto* uring = coop::GetUring();

        // Set sender non-blocking (required for sendfile + io::Poll)
        //
        fcntl(sp.fds[1], F_SETFL, fcntl(sp.fds[1], F_GETFL) | O_NONBLOCK);

        coop::io::Descriptor reader(sp.fds[0], uring);
        coop::io::Descriptor writer(sp.fds[1], uring);

        // Create a temp file with known content
        //
        char tmpPath[] = "/tmp/coop_sendfile_XXXXXX";
        int fileFd = mkstemp(tmpPath);
        ASSERT_GE(fileFd, 0);
        unlink(tmpPath);

        const char* fileData = "sendfile test data — hello from the kernel!";
        size_t fileLen = strlen(fileData);
        [[maybe_unused]] ssize_t w = ::write(fileFd, fileData, fileLen);
        assert(w == (ssize_t)fileLen);

        // Sendfile the entire file
        //
        int sent = coop::io::SendfileAll(writer, fileFd, 0, fileLen);
        ASSERT_EQ(sent, (int)fileLen);

        ::close(fileFd);

        // Read it back and verify
        //
        char buf[128] = {};
        int received = coop::io::Recv(reader, buf, sizeof(buf));
        ASSERT_EQ(received, (int)fileLen);
        EXPECT_EQ(memcmp(buf, fileData, fileLen), 0);
    });
}

TEST(IoTest, SendfilePartialOffset)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        SocketPair sp;
        auto* uring = coop::GetUring();

        fcntl(sp.fds[1], F_SETFL, fcntl(sp.fds[1], F_GETFL) | O_NONBLOCK);

        coop::io::Descriptor reader(sp.fds[0], uring);
        coop::io::Descriptor writer(sp.fds[1], uring);

        // Create a file with known content
        //
        char tmpPath[] = "/tmp/coop_sendfile_XXXXXX";
        int fileFd = mkstemp(tmpPath);
        ASSERT_GE(fileFd, 0);
        unlink(tmpPath);

        const char* fileData = "ABCDEFGHIJ";
        [[maybe_unused]] ssize_t w = ::write(fileFd, fileData, 10);
        assert(w == 10);

        // Send only bytes 3-7 ("DEFGH")
        //
        int sent = coop::io::SendfileAll(writer, fileFd, 3, 5);
        ASSERT_EQ(sent, 5);

        ::close(fileFd);

        char buf[64] = {};
        int received = coop::io::Recv(reader, buf, sizeof(buf));
        ASSERT_EQ(received, 5);
        EXPECT_EQ(memcmp(buf, "DEFGH", 5), 0);
    });
}

TEST(IoTest, SendfileAllKillReturnsCanceledWhenOutputNotWritable)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        SocketPair sp;
        auto* uring = coop::GetUring();

        fcntl(sp.fds[1], F_SETFL, fcntl(sp.fds[1], F_GETFL) | O_NONBLOCK);

        int sndbuf = 4096;
        int ret = setsockopt(sp.fds[1], SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
        ASSERT_EQ(ret, 0);

        char fill[1024];
        memset(fill, 'x', sizeof(fill));
        for (;;)
        {
            ssize_t n = ::send(sp.fds[1], fill, sizeof(fill), MSG_DONTWAIT);
            if (n > 0)
            {
                continue;
            }

            ASSERT_EQ(n, -1);
            ASSERT_TRUE(errno == EAGAIN || errno == EWOULDBLOCK);
            break;
        }

        char tmpPath[] = "/tmp/coop_sendfile_kill_XXXXXX";
        int fileFd = mkstemp(tmpPath);
        ASSERT_GE(fileFd, 0);
        unlink(tmpPath);

        static constexpr size_t kFileSize = 1 << 20;
        char fileChunk[4096];
        memset(fileChunk, 's', sizeof(fileChunk));
        for (size_t written = 0; written < kFileSize; written += sizeof(fileChunk))
        {
            [[maybe_unused]] ssize_t w = ::write(fileFd, fileChunk, sizeof(fileChunk));
            assert(w == (ssize_t)sizeof(fileChunk));
        }

        coop::Coordinator ready;
        ready.TryAcquire(ctx);

        coop::Context::Handle childHandle;
        int result = 0;
        bool done = false;

        ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            coop::io::Descriptor writer(sp.fds[1], uring);
            ready.Release(child, false);
            result = coop::io::SendfileAllKill(writer, fileFd, 0, kFileSize);
            done = true;
        }, &childHandle);

        ready.Acquire(ctx);
        ready.Release(ctx, false);

        childHandle.Kill();
        while (!done)
        {
            ctx->Yield(true);
        }

        ::close(fileFd);
        EXPECT_EQ(result, -ECANCELED);
    });
}

// -------------------------------------------------------------------------------------
// Splice tests
// -------------------------------------------------------------------------------------

TEST(IoTest, Splice)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        // Two socketpairs: inject data into sp[1], splice sp[0]→sp2[1], read from sp2[0]
        //
        SocketPair sp, sp2;
        auto* uring = coop::GetUring();

        fcntl(sp.fds[0], F_SETFL, fcntl(sp.fds[0], F_GETFL) | O_NONBLOCK);
        fcntl(sp2.fds[1], F_SETFL, fcntl(sp2.fds[1], F_GETFL) | O_NONBLOCK);

        coop::io::Descriptor in(sp.fds[0], uring);
        coop::io::Descriptor out(sp2.fds[1], uring);

        // Write test data into the input socket
        //
        const char* msg = "hello splice!";
        size_t msgLen = strlen(msg);
        [[maybe_unused]] ssize_t w = ::write(sp.fds[1], msg, msgLen);
        assert(w == (ssize_t)msgLen);

        // Create pipe for splice
        //
        int pipefd[2];
        ASSERT_EQ(pipe2(pipefd, O_NONBLOCK), 0);

        int transferred = coop::io::Splice(in, out, pipefd, 65536);
        ASSERT_EQ(transferred, (int)msgLen);

        close(pipefd[0]);
        close(pipefd[1]);

        // Read from output and verify
        //
        char buf[64] = {};
        ssize_t r = ::read(sp2.fds[0], buf, sizeof(buf));
        ASSERT_EQ(r, (ssize_t)msgLen);
        EXPECT_EQ(memcmp(buf, msg, msgLen), 0);
    });
}

TEST(IoTest, SpliceEOF)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        SocketPair sp, sp2;
        auto* uring = coop::GetUring();

        fcntl(sp.fds[0], F_SETFL, fcntl(sp.fds[0], F_GETFL) | O_NONBLOCK);
        fcntl(sp2.fds[1], F_SETFL, fcntl(sp2.fds[1], F_GETFL) | O_NONBLOCK);

        coop::io::Descriptor in(sp.fds[0], uring);
        coop::io::Descriptor out(sp2.fds[1], uring);

        // Write data then close the write end to produce EOF
        //
        [[maybe_unused]] ssize_t w = ::write(sp.fds[1], "data", 4);
        assert(w == 4);
        close(sp.fds[1]);
        sp.fds[1] = -1;

        int pipefd[2];
        ASSERT_EQ(pipe2(pipefd, O_NONBLOCK), 0);

        // First splice should transfer the data
        //
        int transferred = coop::io::Splice(in, out, pipefd, 65536);
        ASSERT_EQ(transferred, 4);

        // Second splice should return 0 (EOF)
        //
        int eof = coop::io::Splice(in, out, pipefd, 65536);
        EXPECT_EQ(eof, 0);

        close(pipefd[0]);
        close(pipefd[1]);
    });
}

TEST(IoTest, SpliceKillReturnsCanceledWhileWaitingForInput)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        SocketPair sp, sp2;
        auto* uring = coop::GetUring();
        coop::Coordinator ready;
        ready.TryAcquire(ctx);

        fcntl(sp.fds[0], F_SETFL, fcntl(sp.fds[0], F_GETFL) | O_NONBLOCK);
        fcntl(sp2.fds[1], F_SETFL, fcntl(sp2.fds[1], F_GETFL) | O_NONBLOCK);

        coop::Context::Handle childHandle;
        int result = 0;
        bool done = false;

        ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            coop::io::Descriptor in(sp.fds[0], uring);
            coop::io::Descriptor out(sp2.fds[1], uring);
            int pipefd[2];
            ASSERT_EQ(pipe2(pipefd, O_NONBLOCK), 0);

            ready.Release(child, false);
            result = coop::io::SpliceKill(in, out, pipefd, 65536);

            close(pipefd[0]);
            close(pipefd[1]);
            done = true;
        }, &childHandle);

        ready.Acquire(ctx);
        ready.Release(ctx, false);

        childHandle.Kill();
        while (!done)
        {
            ctx->Yield(true);
        }

        EXPECT_EQ(result, -ECANCELED);
    });
}

// -------------------------------------------------------------------------------------
// Resolve tests
// -------------------------------------------------------------------------------------

TEST(ResolveTest, Localhost)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        struct in_addr result;
        int ret = coop::io::Resolve4("localhost", &result);
        ASSERT_EQ(ret, 0);
        EXPECT_EQ(result.s_addr, htonl(INADDR_LOOPBACK));
    });
}

TEST(ResolveTest, NumericPassthrough)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        struct in_addr result;
        int ret = coop::io::Resolve4("127.0.0.1", &result);
        ASSERT_EQ(ret, 0);
        EXPECT_EQ(result.s_addr, htonl(INADDR_LOOPBACK));
    });
}

TEST(ResolveTest, LoopbackDnsAnswer)
{
    ResolveFromLoopback(false);
}

TEST(ResolveTest, LoopbackDnsNameDoesNotExist)
{
    ResolveFromLoopback(true);
}

TEST(ResolveTest, ConnectWithHostname)
{
    test::RunInCooperator(
        [](coop::Context* ctx)
        {
            ListeningSocket server;
            struct sockaddr_in address
            {
            };
            socklen_t addressSize = sizeof(address);
            ASSERT_EQ(
                getsockname(server.fd, reinterpret_cast<struct sockaddr*>(&address), &addressSize),
                0);

            int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
            ASSERT_GE(fd, 0);

            auto* ring = coop::GetUring();
            coop::io::Descriptor desc(fd, ring);

            // Exercise hostname resolution and connection against a listener owned by this test.
            // DNS query behavior is covered separately; this needs no external TCP service.
            //
            int ret = coop::io::Connect(desc, "localhost", ntohs(address.sin_port));
            EXPECT_GE(ret, 0);

            desc.Close();
        });
}

// -------------------------------------------------------------------------------------
// Statx
// -------------------------------------------------------------------------------------

TEST(IoTest, StatxFd)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        char tmpPath[] = "/tmp/coop_statx_XXXXXX";
        int fileFd = mkstemp(tmpPath);
        ASSERT_GE(fileFd, 0);
        unlink(tmpPath);

        const char* data = "0123456789";
        [[maybe_unused]] ssize_t w = ::write(fileFd, data, 10);
        assert(w == 10);

        struct statx stx = {};
        int ret = coop::io::StatxFd(fileFd, STATX_SIZE | STATX_TYPE, &stx);
        ASSERT_EQ(ret, 0);
        EXPECT_EQ(stx.stx_size, 10u);
        EXPECT_TRUE(S_ISREG(stx.stx_mode));

        ::close(fileFd);
    });
}

TEST(IoTest, StatxPath)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        char tmpPath[] = "/tmp/coop_statx_path_XXXXXX";
        int fileFd = mkstemp(tmpPath);
        ASSERT_GE(fileFd, 0);

        [[maybe_unused]] ssize_t w = ::write(fileFd, "abc", 3);
        assert(w == 3);

        struct statx stx = {};
        int ret = coop::io::Statx(tmpPath, 0, STATX_SIZE, &stx);
        ASSERT_EQ(ret, 0);
        EXPECT_EQ(stx.stx_size, 3u);

        // Missing path surfaces the errno through the checked return
        //
        ret = coop::io::Statx("/tmp/coop_statx_definitely_missing", 0, STATX_SIZE, &stx);
        EXPECT_EQ(ret, -ENOENT);

        ::close(fileFd);
        unlink(tmpPath);
    });
}

// -------------------------------------------------------------------------------------
// SpliceToFile
// -------------------------------------------------------------------------------------

TEST(IoTest, SpliceToFile)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        SocketPair sp;
        auto* uring = coop::GetUring();

        fcntl(sp.fds[0], F_SETFL, fcntl(sp.fds[0], F_GETFL) | O_NONBLOCK);
        coop::io::Descriptor in(sp.fds[0], uring);

        char tmpPath[] = "/tmp/coop_splice_file_XXXXXX";
        int fileFd = mkstemp(tmpPath);
        ASSERT_GE(fileFd, 0);
        unlink(tmpPath);

        const char* msg = "spliced to page cache";
        size_t msgLen = strlen(msg);
        [[maybe_unused]] ssize_t w = ::write(sp.fds[1], msg, msgLen);
        assert(w == (ssize_t)msgLen);

        // Pool-leased pipe, data lands at offset 4
        //
        coop::io::PipeLease pipe(uring->GetPipePool());
        ASSERT_TRUE(static_cast<bool>(pipe));

        int transferred = coop::io::SpliceToFile(in, fileFd, 4, pipe.Fds(), 65536);
        ASSERT_EQ(transferred, (int)msgLen);

        char buf[64] = {};
        ssize_t r = ::pread(fileFd, buf, sizeof(buf), 4);
        ASSERT_EQ(r, (ssize_t)msgLen);
        EXPECT_EQ(memcmp(buf, msg, msgLen), 0);

        ::close(fileFd);
    });
}

TEST(IoTest, PipePoolReuse)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        auto& pool = coop::GetUring()->GetPipePool();

        int first[2];
        {
            coop::io::PipeLease lease(pool);
            ASSERT_TRUE(static_cast<bool>(lease));
            first[0] = lease.Fds()[0];
            first[1] = lease.Fds()[1];
        }

        // A clean release caches the pipe; the next lease gets the same fds back
        //
        coop::io::PipeLease again(pool);
        ASSERT_TRUE(static_cast<bool>(again));
        EXPECT_EQ(again.Fds()[0], first[0]);
        EXPECT_EQ(again.Fds()[1], first[1]);
    });
}

// -------------------------------------------------------------------------------------
// Cooperative fairness: bulk sendfile must not monopolize the cooperator
// -------------------------------------------------------------------------------------

TEST(IoTest, SendfileAllYieldsUnderFastReader)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        SocketPair sp;
        auto* uring = coop::GetUring();

        fcntl(sp.fds[1], F_SETFL, fcntl(sp.fds[1], F_GETFL) | O_NONBLOCK);
        coop::io::Descriptor writer(coop::io::borrowed, sp.fds[1], uring);

        constexpr size_t kSize = 64 * 1024 * 1024;

        char tmpPath[] = "/tmp/coop_sendfile_yield_XXXXXX";
        int fileFd = mkstemp(tmpPath);
        ASSERT_GE(fileFd, 0);
        unlink(tmpPath);

        std::vector<char> block(1 << 20, 'x');
        for (int i = 0; i < 64; i++)
        {
            ASSERT_EQ(::write(fileFd, block.data(), block.size()),
                      (ssize_t)block.size());
        }

        bool done = false;
        int canaryRuns = 0;
        coop::Context::Handle canaryHandle;
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            while (!done)
            {
                canaryRuns++;
                c->Yield(true);
            }
        }, &canaryHandle));

        // External drainer keeps the socket writable so sendfile rarely (or never)
        // blocks through Poll — without the yield budget, the sendfile context would
        // hold the cooperator for the whole transfer.
        //
        size_t received = 0;
        std::thread drainer([&]
        {
            std::vector<char> buf(1 << 20);
            while (received < kSize)
            {
                ssize_t r = ::recv(sp.fds[0], buf.data(), buf.size(), 0);
                if (r <= 0) break;
                received += static_cast<size_t>(r);
            }
        });

        int sent = coop::io::SendfileAll(writer, fileFd, 0, kSize);
        done = true;
        while (canaryHandle)
        {
            ctx->Yield(true);
        }

        int shutdownResult = ::shutdown(sp.fds[1], SHUT_WR);
        drainer.join();

        EXPECT_EQ(shutdownResult, 0);
        EXPECT_EQ(sent, (int)kSize);
        EXPECT_EQ(received, kSize);

        // 64MB at a 2MB yield budget guarantees ~31 scheduler passes even when the
        // socket never pushes back; a generous floor keeps the assertion robust.
        //
        EXPECT_GE(canaryRuns, 8);

        ::close(fileFd);
    });
}

// -------------------------------------------------------------------------------------
// Block limits + io-wq observability
// -------------------------------------------------------------------------------------

TEST(IoTest, ProbeBlockLimits)
{
    // /tmp is backed by some device or tmpfs; either real limits or a clean
    // all-unknown result — never a crash or partial garbage.
    //
    auto limits = coop::io::ProbeBlockLimits("/tmp");
    if (limits.maxHwSectorsKb >= 0)
    {
        EXPECT_GT(limits.maxHwSectorsKb, 0);
    }

    auto missing = coop::io::ProbeBlockLimits("/definitely/not/a/path");
    EXPECT_EQ(missing.maxHwSectorsKb, -1);
    EXPECT_EQ(missing.nrRequests, -1);
    EXPECT_EQ(missing.maxSegments, -1);
}

TEST(IoTest, IowqWorkerCount)
{
    // Healthy steady state for a socket-driven test process: no io-wq workers.
    // The assertion allows some (buffered file IO from other tests may punt) but
    // the call itself must succeed.
    //
    int count = coop::io::IowqWorkerCount();
    EXPECT_GE(count, 0);
}

// -------------------------------------------------------------------------------------
// ArmedAccept: multishot accept with bounded-queue backpressure
// -------------------------------------------------------------------------------------

namespace
{

// Nonblocking connect: the test drives client and server from one cooperator thread, so
// a blocking connect against a full backlog would deadlock the whole test (nothing left
// to run the accept side). EINPROGRESS is success here — the kernel completes the
// handshake as the acceptor drains.
//
int ConnectLoopback(int listenFd)
{
    sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    if (getsockname(listenFd, reinterpret_cast<sockaddr*>(&addr), &len) != 0)
    {
        return -1;
    }
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (fd < 0)
    {
        return -1;
    }
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 &&
        errno != EINPROGRESS)
    {
        close(fd);
        return -1;
    }
    return fd;
}

} // end anonymous namespace

TEST(IoTest, ArmedAcceptStreams)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        ListeningSocket ls;
        auto* uring = coop::GetUring();
        coop::io::Descriptor listener(coop::io::borrowed, ls.fd, uring);

        coop::Coordinator coord;
        coop::io::ArmedAccept armed(ctx, listener, &coord, 16);
        armed.Arm();

        std::vector<int> clients;
        for (int i = 0; i < 3; i++)
        {
            int fd = ConnectLoopback(ls.fd);
            ASSERT_GE(fd, 0);
            clients.push_back(fd);
        }

        for (int i = 0; i < 3; i++)
        {
            int fd = armed.Next();
            ASSERT_GE(fd, 0);

            // Accepted with SOCK_NONBLOCK — required by the data-path engines
            //
            EXPECT_NE(fcntl(fd, F_GETFL) & O_NONBLOCK, 0);
            close(fd);
        }
        EXPECT_EQ(armed.Delivered(), 3u);

        for (int fd : clients)
        {
            close(fd);
        }
    });
}

TEST(IoTest, ArmedAcceptBackpressurePausesAndResumes)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        ListeningSocket ls;
        auto* uring = coop::GetUring();
        coop::io::Descriptor listener(coop::io::borrowed, ls.fd, uring);

        coop::Coordinator coord;
        coop::io::ArmedAccept armed(ctx, listener, &coord, 4);
        armed.Arm();

        // Flood past the pending bound; the kernel-side backlog absorbs the rest while
        // the multishot is paused.
        //
        std::vector<int> clients;
        for (int i = 0; i < 12; i++)
        {
            int fd = ConnectLoopback(ls.fd);
            ASSERT_GE(fd, 0);
            clients.push_back(fd);
        }

        // Let the CQE stream reach the bound (Yield drives the scheduler's Poll)
        //
        for (int i = 0; i < 50; i++)
        {
            ctx->Yield(true);
        }

        // Every connection is eventually served across pause/resume cycles
        //
        for (int i = 0; i < 12; i++)
        {
            int fd = armed.Next();
            ASSERT_GE(fd, 0) << "connection " << i;
            close(fd);
        }
        EXPECT_EQ(armed.Delivered(), 12u);
        EXPECT_GE(armed.Paused(), 1u);

        for (int fd : clients)
        {
            close(fd);
        }
    });
}

TEST(IoTest, ArmedAcceptTeardownClosesQueuedFds)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        ListeningSocket ls;
        auto* uring = coop::GetUring();
        coop::io::Descriptor listener(coop::io::borrowed, ls.fd, uring);

        std::vector<int> clients;
        {
            coop::Coordinator coord;
            coop::io::ArmedAccept armed(ctx, listener, &coord, 8);
            armed.Arm();

            for (int i = 0; i < 3; i++)
            {
                int fd = ConnectLoopback(ls.fd);
                ASSERT_GE(fd, 0);
                clients.push_back(fd);
            }

            // Consume one, leave the rest queued; the destructor must close them
            //
            int fd = armed.Next();
            ASSERT_GE(fd, 0);
            close(fd);
        }

        for (int fd : clients)
        {
            close(fd);
        }
    });
}













TEST(IoDeathTest, UntimedSendfileSuppressesDefaultSigpipe)
{
    EXPECT_EXIT(
    {
        struct sigaction action{};
        action.sa_handler = SIG_DFL;
        sigemptyset(&action.sa_mask);
        sigaction(SIGPIPE, &action, nullptr);
        sigset_t signals;
        sigemptyset(&signals);
        sigaddset(&signals, SIGPIPE);
        pthread_sigmask(SIG_UNBLOCK, &signals, nullptr);
        bool failedSafely = false;
        test::RunInCooperator([&](coop::Context*)
        {
            SocketPair pair;
            coop::io::Descriptor output(coop::io::borrowed, pair.fds[0]);
            close(pair.fds[1]);
            pair.fds[1] = -1;
            char path[] = "/tmp/coop-sendfile-signal-XXXXXX";
            coop::io::Descriptor file(mkstemp(path));
            unlink(path);
            char byte = 'x';
            ASSERT_EQ(::write(file.m_fd, &byte, 1), 1);
            failedSafely = coop::io::Sendfile(output, file.m_fd, 0, 1) == -EPIPE;
        });
        _exit(failedSafely ? 0 : 1);
    }, testing::ExitedWithCode(0), "");
}

TEST(IoTest, UntimedSendfileRetriesInterruptedSyscall)
{
    test::RunInCooperator([](coop::Context*)
    {
        SocketPair pair;
        coop::io::Descriptor output(coop::io::borrowed, pair.fds[0]);
        char path[] = "/tmp/coop-sendfile-interrupt-XXXXXX";
        coop::io::Descriptor file(mkstemp(path));
        unlink(path);
        char byte = 'x';
        ASSERT_EQ(::write(file.m_fd, &byte, 1), 1);
        interruptNextSendfile.store(true);
        EXPECT_EQ(coop::io::Sendfile(output, file.m_fd, 0, 1), 1);
        EXPECT_FALSE(interruptNextSendfile.load());
    });
}

namespace
{

void CheckAcceptedSendfilePrefix(bool all, bool killAware)
{
    test::RunInCooperator([=](coop::Context*)
    {
        SocketPair pair;
        coop::io::Descriptor output(coop::io::borrowed, pair.fds[0]);
        char path[] = "/tmp/coop-sendfile-prefix-XXXXXX";
        coop::io::Descriptor file(mkstemp(path));
        unlink(path);
        ASSERT_GE(file.m_fd, 0);
        ASSERT_EQ(::write(file.m_fd, "0123456789", 10), 10);
        failedSendfileOffset.store(-1);
        failAfterSendfilePrefix.store(all);
        signalAfterSendfilePrefix.store(3);
        int sent = all
            ? (killAware ? coop::io::SendfileAllKill(output, file.m_fd, 2, 6)
                         : coop::io::SendfileAll(output, file.m_fd, 2, 6))
            : (killAware ? coop::io::SendfileKill(output, file.m_fd, 2, 6)
                         : coop::io::Sendfile(output, file.m_fd, 2, 6));
        EXPECT_EQ(sent, 3);
        if (all) EXPECT_EQ(failedSendfileOffset.load(), 5);
        sigset_t pending;
        ASSERT_EQ(sigpending(&pending), 0);
        EXPECT_EQ(sigismember(&pending, SIGPIPE), 0);
        char received[3]{};
        ASSERT_EQ(::recv(pair.fds[1], received, sizeof(received), MSG_DONTWAIT), 3);
        EXPECT_EQ(std::string(received, sizeof(received)), "234");
        // A caller resumes from the reported prefix, without duplicating socket bytes.
        if (sent > 0)
        {
            EXPECT_EQ(coop::io::Sendfile(output, file.m_fd, 2 + sent, 3), 3);
            ASSERT_EQ(::recv(pair.fds[1], received, sizeof(received), MSG_DONTWAIT), 3);
            EXPECT_EQ(std::string(received, sizeof(received)), "567");
        }
    });
}

}

TEST(IoDeathTest, UntimedSendfilePreservesAcceptedPrefixWithQueuedSigpipe)
{
    for (bool ignored : {false, true})
    {
        EXPECT_EXIT(
        {
            struct sigaction action{};
            action.sa_handler = ignored ? SIG_IGN : SIG_DFL;
            sigemptyset(&action.sa_mask);
            sigaction(SIGPIPE, &action, nullptr);
            CheckAcceptedSendfilePrefix(false, false);
            CheckAcceptedSendfilePrefix(false, true);
            _exit(testing::Test::HasFailure() ? 1 : 0);
        }, testing::ExitedWithCode(0), "");
    }
}

TEST(IoDeathTest, UntimedSendfileAllPreservesAcceptedPrefixAndResumeOffset)
{
    for (bool ignored : {false, true})
    {
        EXPECT_EXIT(
        {
            struct sigaction action{};
            action.sa_handler = ignored ? SIG_IGN : SIG_DFL;
            sigemptyset(&action.sa_mask);
            sigaction(SIGPIPE, &action, nullptr);
            CheckAcceptedSendfilePrefix(true, false);
            CheckAcceptedSendfilePrefix(true, true);
            _exit(testing::Test::HasFailure() ? 1 : 0);
        }, testing::ExitedWithCode(0), "");
    }
}

TEST(IoTest, UntimedSendfileAllReportsPrefixBeforeEof)
{
    for (bool killAware : {false, true})
    {
        test::RunInCooperator([=](coop::Context*)
        {
            SocketPair pair;
            coop::io::Descriptor output(coop::io::borrowed, pair.fds[0]);
            char path[] = "/tmp/coop-sendfile-eof-XXXXXX";
            coop::io::Descriptor file(mkstemp(path));
            unlink(path);
            ASSERT_GE(file.m_fd, 0);
            ASSERT_EQ(::write(file.m_fd, "abcdef", 6), 6);
            int sent = killAware ? coop::io::SendfileAllKill(output, file.m_fd, 2, 9)
                                 : coop::io::SendfileAll(output, file.m_fd, 2, 9);
            EXPECT_EQ(sent, 4);
            char received[4]{};
            ASSERT_EQ(::recv(pair.fds[1], received, sizeof(received), MSG_DONTWAIT), 4);
            EXPECT_EQ(std::string(received, sizeof(received)), "cdef");
        });
    }
}

namespace
{

void CheckSendfileCanceledPrefix(bool deadline)
{
    test::RunInCooperator([=](coop::Context* ctx)
    {
        SocketPair pair;
        coop::io::Descriptor output(coop::io::borrowed, pair.fds[0]);
        char path[] = "/tmp/coop-sendfile-cancel-XXXXXX";
        coop::io::Descriptor file(mkstemp(path));
        unlink(path);
        ASSERT_GE(file.m_fd, 0);
        ASSERT_EQ(::write(file.m_fd, "0123456789", 10), 10);
        cancelAfterSendfilePrefix.store(deadline ? 2 : 1);
        int sent = coop::io::SendfileAllKill(output, file.m_fd, 2, 6);
        // Preserve the accepted offset, but cancellation prevents the next write.
        EXPECT_EQ(sent, 3);
        EXPECT_TRUE(ctx->IsKilled());
        EXPECT_EQ(ctx->WhyKilled(), deadline ? coop::KillCause::Deadline : coop::KillCause::Kill);
        EXPECT_EQ(coop::io::SendfileKill(output, file.m_fd, 5, 3), -ECANCELED);
        EXPECT_EQ(coop::io::SendfileAllKill(output, file.m_fd, 5, 3), -ECANCELED);
        char received[10]{};
        int bytes = ::recv(pair.fds[1], received, sizeof(received), MSG_DONTWAIT);
        ASSERT_EQ(bytes, 3);
        EXPECT_EQ(std::string(received, bytes), "234");
        EXPECT_EQ(::recv(pair.fds[1], received, sizeof(received), MSG_DONTWAIT), -1);
        EXPECT_TRUE(errno == EAGAIN || errno == EWOULDBLOCK);
    });
}

}

TEST(IoTest, SendfileAllKillStopsAfterCanceledPrefixAndOnResume)
{
    CheckSendfileCanceledPrefix(false);
}

TEST(IoTest, SendfileAllKillStopsAfterDeadlinePrefixAndOnResume)
{
    CheckSendfileCanceledPrefix(true);
}

// -------------------------------------------------------------------------------------
// Deferred submission gating: idle parked handles & post-EAGAIN fastpath batching
// -------------------------------------------------------------------------------------

namespace
{

struct ParkedIdleSet
{
    static constexpr size_t kCount = 20;

    std::array<SocketPair, kCount> pairs{};
    std::deque<coop::io::Descriptor> readers{};
    std::array<coop::Coordinator, kCount> coords{};
    std::array<char, kCount> bufs{};
    std::array<std::optional<coop::io::Handle>, kCount> handles{};

    void Arm(coop::Context* ctx, coop::io::Uring* ring)
    {
        for (size_t i = 0; i < kCount; ++i)
        {
            readers.emplace_back(coop::io::borrowed, pairs[i].fds[0], ring);
            handles[i].emplace(ctx, readers.back(), &coords[i]);
            ASSERT_TRUE(coop::io::Recv(*handles[i], &bufs[i], 1));
        }
        ring->Poll();
    }
};

} // end anonymous namespace

// A single active flow sharing its ring with >16 parked idle receives must keep taking Wait()'s
// inline Poll() fast path rather than deferring into an empty scheduler loop and paying two
// context switches per operation.
//
TEST(IoTest, LoneActiveFlowStaysInlineWithIdleParkedHandles)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        auto* ring = coop::GetUring();
        ParkedIdleSet idle;
        idle.Arm(ctx, ring);

        // Let the submission drainer park on its eventfd read so no runnable peers remain.
        //
        ctx->Yield(true);
        ASSERT_FALSE(ctx->GetCooperator()->HasRunnablePeers());
        ASSERT_GT(ring->PendingOps(), 16);

        SocketPair active;
        coop::io::Descriptor reader(coop::io::borrowed, active.fds[0], ring);
        coop::io::Descriptor writer(coop::io::borrowed, active.fds[1], ring);

        char const payload[] = "inline-under-idle-load";
        char buf[sizeof(payload)]{};

        uint64_t const loopsBefore = ctx->GetCooperator()->Loops();
        for (int i = 0; i < 16; ++i)
        {
            ASSERT_EQ(coop::io::Send(writer, payload, sizeof(payload)),
                      static_cast<int>(sizeof(payload)));
            ASSERT_EQ(coop::io::Recv(reader, buf, sizeof(buf)),
                      static_cast<int>(sizeof(payload)));
            ASSERT_EQ(std::memcmp(buf, payload, sizeof(payload)), 0);

            std::memset(buf, 0, sizeof(buf));
            ASSERT_EQ(coop::io::SendKill(writer, payload, sizeof(payload)),
                      static_cast<int>(sizeof(payload)));
            ASSERT_EQ(coop::io::RecvKill(reader, buf, sizeof(buf)),
                      static_cast<int>(sizeof(payload)));
            ASSERT_EQ(std::memcmp(buf, payload, sizeof(payload)), 0);

            std::memset(buf, 0, sizeof(buf));
            ASSERT_EQ(coop::io::SendFastpath(writer, payload, sizeof(payload)),
                      static_cast<int>(sizeof(payload)));
            ASSERT_EQ(coop::io::RecvFastpath(reader, buf, sizeof(buf)),
                      static_cast<int>(sizeof(payload)));
            ASSERT_EQ(std::memcmp(buf, payload, sizeof(payload)), 0);
        }
        EXPECT_EQ(ctx->GetCooperator()->Loops(), loopsBefore);
    });
}

// Multi-context fan-out with >16 parked idle handles exercises both plain Send/Recv and
// SendFastpath/RecvFastpath post-EAGAIN ring fallback across concurrent peer waves.
//
TEST(IoTest, MultiContextFanOutWithIdleParkedHandles)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        auto* ring = coop::GetUring();
        ParkedIdleSet idle;
        idle.Arm(ctx, ring);
        ASSERT_GT(ring->PendingOps(), 16);

        static constexpr int kPairs = 4;
        static constexpr int kRounds = 12;

        std::array<SocketPair, kPairs> pairs{};
        int completedPairs = 0;

        for (int i = 0; i < kPairs; ++i)
        {
            bool const useFastpath = (i % 2) == 1;
            int const serverFd = pairs[i].fds[1];
            int const clientFd = pairs[i].fds[0];

            ASSERT_TRUE(ctx->GetCooperator()->Spawn([serverFd, useFastpath](coop::Context*)
            {
                coop::io::Descriptor server(coop::io::borrowed, serverFd);
                char buf[32]{};
                for (int r = 0; r < kRounds; ++r)
                {
                    int n = useFastpath
                        ? coop::io::RecvFastpath(server, buf, sizeof(buf))
                        : coop::io::Recv(server, buf, sizeof(buf));
                    ASSERT_GT(n, 0);
                    int s = useFastpath
                        ? coop::io::SendFastpath(server, buf, static_cast<size_t>(n))
                        : coop::io::Send(server, buf, static_cast<size_t>(n));
                    ASSERT_EQ(s, n);
                }
            }));

            ASSERT_TRUE(ctx->GetCooperator()->Spawn(
                [clientFd, i, useFastpath, &completedPairs](coop::Context*)
                {
                    coop::io::Descriptor client(coop::io::borrowed, clientFd);
                    char msg[16]{};
                    char reply[16]{};
                    for (int r = 0; r < kRounds; ++r)
                    {
                        msg[0] = static_cast<char>('A' + i);
                        msg[1] = static_cast<char>('0' + (r % 10));
                        int s = useFastpath
                            ? coop::io::SendFastpath(client, msg, sizeof(msg))
                            : coop::io::Send(client, msg, sizeof(msg));
                        ASSERT_EQ(s, static_cast<int>(sizeof(msg)));
                        int n = useFastpath
                            ? coop::io::RecvFastpath(client, reply, sizeof(reply))
                            : coop::io::Recv(client, reply, sizeof(reply));
                        ASSERT_EQ(n, static_cast<int>(sizeof(reply)));
                        ASSERT_EQ(std::memcmp(msg, reply, sizeof(msg)), 0);
                    }
                    ++completedPairs;
                }));
        }

        while (completedPairs < kPairs)
        {
            ctx->Yield(true);
        }
        EXPECT_EQ(completedPairs, kPairs);
    });
}

// Even when PendingOps <= 8, RecvFastpath/SendFastpath after EAGAIN marks its Handle so the SQE
// stays unsubmitted across the switch to the next runnable peer and flushes in the batch-boundary
// Poll(). Reusing a Handle for an ordinary op clears m_fastPathArmed on Submit().
//
TEST(IoTest, FastpathPostEagainDefersToBatchBoundaryAndResetsOnHandleReuse)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        auto* ring = coop::GetUring();
        ctx->Yield(true);
        ASSERT_LE(ring->PendingOps(), 8);

        SocketPair recvPair;
        bool observerRan = false;
        bool pendingObserved = false;
        int recvResult = -1;
        bool receiverDone = false;

        // Spawn two peers and yield: receiver runs first in the batch, hits EAGAIN on
        // RecvFastpath, and blocks; observer runs next in the same resume batch before the
        // batch-boundary Poll() flushes SQEs.
        //
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context*)
        {
            coop::io::Descriptor reader(coop::io::borrowed, recvPair.fds[0], ring);
            char byte = 0;
            recvResult = coop::io::RecvFastpath(reader, &byte, 1);
            EXPECT_EQ(byte, 'z');
            receiverDone = true;
        }));

        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context*)
        {
            observerRan = true;
            pendingObserved = ring->HasPendingSubmissions();
        }));

        // Note: Spawn enters the child immediately via EnterContext, leaving the spawner on
        // m_yielded, so receiver already ran and blocked while ctx was runnable; ring->Poll() has
        // not run yet if we inspect or let observer inspect before batch boundary. Unblock the
        // receiver and verify completion.
        //
        while (!observerRan)
        {
            ctx->Yield(true);
        }
        EXPECT_TRUE(pendingObserved);

        ASSERT_EQ(::send(recvPair.fds[1], "z", 1, MSG_NOSIGNAL), 1);
        while (!receiverDone)
        {
            ctx->Yield(true);
        }
        EXPECT_EQ(recvResult, 1);

        // Verify Handle reuse: MarkFastPathArmed() is cleared on the next Submit() so a reused
        // Handle with no runnable peers takes the inline Poll() completion path without switching.
        //
        ctx->Yield(true);
        ASSERT_FALSE(ctx->GetCooperator()->HasRunnablePeers());
        SocketPair reusePair;
        coop::io::Descriptor writer(coop::io::borrowed, reusePair.fds[0], ring);
        coop::Coordinator coord;
        coop::io::Handle handle(ctx, writer, &coord);

        ASSERT_TRUE(coop::io::Send(handle, "a", 1));
        handle.MarkFastPathArmed();
        ASSERT_EQ(handle.Wait(), 1);

        uint64_t const loopsBefore = ctx->GetCooperator()->Loops();
        ASSERT_TRUE(coop::io::Send(handle, "b", 1));
        ASSERT_EQ(handle.Wait(), 1);
        EXPECT_EQ(ctx->GetCooperator()->Loops(), loopsBefore);

        char drained[2]{};
        ASSERT_EQ(::recv(reusePair.fds[1], drained, 2, MSG_DONTWAIT), 2);
        EXPECT_EQ(drained[0], 'a');
        EXPECT_EQ(drained[1], 'b');
    });
}

// Kill cancellation on blocked RecvKill, RecvFastpathKill (untimed + timed), and SendFastpathKill
// with >16 parked idle handles drains every CQE and restores PendingOps cleanly.
//
TEST(IoTest, WaitKillCancelsFastpathAndBlockingOpsWithIdleParkedHandles)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        auto* ring = coop::GetUring();
        ParkedIdleSet idle;
        idle.Arm(ctx, ring);
        ctx->Yield(true);
        int const baselinePending = ring->PendingOps();
        ASSERT_GT(baselinePending, 16);

        // 1. RecvFastpathKill on empty socket cancels cleanly.
        //
        {
            SocketPair sp;
            coop::Coordinator ready;
            ready.TryAcquire(ctx);
            coop::Context::Handle childHandle;
            int result = 0;
            bool done = false;

            ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* child)
            {
                coop::io::Descriptor reader(coop::io::borrowed, sp.fds[0], ring);
                char buf[16]{};
                ready.Release(child, false);
                result = coop::io::RecvFastpathKill(reader, buf, sizeof(buf));
                done = true;
            }, &childHandle));

            ready.Acquire(ctx);
            ready.Release(ctx, false);
            childHandle.Kill();
            while (!done)
            {
                ctx->Yield(true);
            }
            EXPECT_EQ(result, -ECANCELED);
            EXPECT_EQ(ring->PendingOps(), baselinePending);
        }

        // 2. Timed RecvFastpathKill cancels and drains both primary and linked-timeout CQEs.
        //
        {
            SocketPair sp;
            coop::Coordinator ready;
            ready.TryAcquire(ctx);
            coop::Context::Handle childHandle;
            int result = 0;
            bool done = false;

            ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* child)
            {
                coop::io::Descriptor reader(coop::io::borrowed, sp.fds[0], ring);
                char buf[16]{};
                ready.Release(child, false);
                result = coop::io::RecvFastpathKill(
                    reader, buf, sizeof(buf), 0, std::chrono::seconds(30));
                done = true;
            }, &childHandle));

            ready.Acquire(ctx);
            ready.Release(ctx, false);
            childHandle.Kill();
            while (!done)
            {
                ctx->Yield(true);
            }
            EXPECT_EQ(result, -ECANCELED);
            EXPECT_EQ(ring->PendingOps(), baselinePending);
        }

        // 3. SendFastpathKill on a saturated socket buffer hits EAGAIN and cancels cleanly.
        //
        {
            SocketPair sp;
            char fill[4096]{};
            ssize_t n = 0;
            do
            {
                n = ::send(sp.fds[0], fill, sizeof(fill), MSG_DONTWAIT | MSG_NOSIGNAL);
            } while (n > 0);
            ASSERT_EQ(n, -1);
            ASSERT_TRUE(errno == EAGAIN || errno == EWOULDBLOCK);

            coop::Coordinator ready;
            ready.TryAcquire(ctx);
            coop::Context::Handle childHandle;
            int result = 0;
            bool done = false;

            ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* child)
            {
                coop::io::Descriptor writer(coop::io::borrowed, sp.fds[0], ring);
                ready.Release(child, false);
                result = coop::io::SendFastpathKill(writer, fill, sizeof(fill));
                done = true;
            }, &childHandle));

            ready.Acquire(ctx);
            ready.Release(ctx, false);
            childHandle.Kill();
            while (!done)
            {
                ctx->Yield(true);
            }
            EXPECT_EQ(result, -ECANCELED);
            EXPECT_EQ(ring->PendingOps(), baselinePending);
        }
    });
}

// Verify that when 2+ compute-spinning contexts keep m_yielded continuously non-empty across
// 16-iteration scheduler batches (directYield = false), the batch-boundary NeedsPoll() and
// ServiceExpiredTimers() gates still promptly flush deferred SQEs, service both KernelPerTimer and
// UserspaceQueue sleeps, and harvest externally triggered pipe/socket CQEs within < 50ms.
//
TEST(IoTest, SustainedSpinnersDoNotStarveDeferredSqesTimersOrIncomingCqes)
{
    for (auto timerMode : {coop::TimerMode::KernelPerTimer, coop::TimerMode::UserspaceQueue})
    {
        coop::CooperatorConfiguration config;
        config.directYield = false;
        config.timerMode = timerMode;

        coop::Cooperator cooperator(config);
        coop::Thread thread(&cooperator);

        cooperator.Submit([&](coop::Context* ctx)
        {
            bool stopSpinners = false;
            std::atomic<uint64_t> spinnerTurns{0};

            auto spawnSpinner = [&]()
            {
                ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* spinner)
                {
                    while (!stopSpinners && !spinner->IsKilled())
                    {
                        spinnerTurns.fetch_add(1, std::memory_order_relaxed);
                        spinner->Yield(true);
                    }
                }));
            };

            spawnSpinner();
            spawnSpinner();

            // Let both spinners establish sustained non-empty m_yielded batches.
            //
            for (int i = 0; i < 32; ++i)
            {
                ctx->Yield(true);
            }
            ASSERT_GE(spinnerTurns.load(std::memory_order_relaxed), 64u);

            // (a1) Deferred SQE: MarkFastPathArmed() causes Handle::Wait() to skip its eager
            // inline Poll(), leaving m_pendingSqes > 0 until the batch-boundary NeedsPoll() flushes
            // it under sustained spinner traffic.
            //
            {
                SocketPair sp;
                char const sent = 'd';
                ASSERT_EQ(::send(sp.fds[1], &sent, 1, MSG_NOSIGNAL), 1);

                coop::io::Descriptor reader(coop::io::borrowed, sp.fds[0]);
                coop::Coordinator coord;
                coop::io::Handle handle(ctx, reader, &coord);
                char received = '\0';

                auto t0 = std::chrono::steady_clock::now();
                ASSERT_TRUE(coop::io::Recv(handle, &received, 1));
                handle.MarkFastPathArmed();
                EXPECT_GT(coop::GetUring()->PendingOps(), 0);
                EXPECT_TRUE(coop::GetUring()->HasPendingSubmissions());

                int rc = handle.Wait();
                auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0).count();

                EXPECT_EQ(rc, 1);
                EXPECT_EQ(received, sent);
                EXPECT_LT(elapsedMs, 50);
            }

            // (a2) Sleep under both KernelPerTimer and UserspaceQueue completes promptly.
            //
            {
                auto t0 = std::chrono::steady_clock::now();
                auto sleepRes = coop::time::Sleep(ctx, std::chrono::milliseconds(1));
                auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0).count();

                EXPECT_EQ(sleepRes, coop::time::SleepResult::Ok);
                EXPECT_LT(elapsedMs, 50);
            }

            // (b) Incoming socket CQE on an already-submitted SQE (m_pendingSqes == 0 while
            // spinners saturate the scheduler loop) wakes promptly when an external writer delivers
            // data.
            //
            {
                SocketPair sp;
                coop::io::Descriptor reader(coop::io::borrowed, sp.fds[0]);
                char received = '\0';

                uint64_t const baselineTurns = spinnerTurns.load(std::memory_order_relaxed);
                std::atomic<int64_t> sendNs{0};

                std::jthread writer([&]()
                {
                    while (spinnerTurns.load(std::memory_order_relaxed) < baselineTurns + 128)
                    {
                        std::this_thread::yield();
                    }
                    char const byte = 'w';
                    sendNs.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count(),
                        std::memory_order_release);
                    ssize_t n = ::send(sp.fds[1], &byte, 1, MSG_NOSIGNAL);
                    assert(n == 1);
                    (void)n;
                });

                int rc = coop::io::Recv(reader, &received, 1);
                auto doneNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
                int64_t const startedNs = sendNs.load(std::memory_order_acquire);
                ASSERT_GT(startedNs, 0);

                EXPECT_EQ(rc, 1);
                EXPECT_EQ(received, 'w');
                EXPECT_LT((doneNs - startedNs) / 1000000, 50);
            }

            stopSpinners = true;
            ctx->JoinChildren();
            ctx->GetCooperator()->Shutdown();
        });
    }
}

// Verify DEFER_TASKRUN negotiates IORING_SETUP_TASKRUN_FLAG on 6.1+ kernels, keeps NeedsPoll()
// false while an op is merely parked without deferred task_work, and delivers both inline and
// parked completions through the fused submit_and_get_events / WaitAndPoll->ReapOnly paths.
//
TEST(IoTest, DeferTaskrunFusesKernelEntryAndStaysQuietWhenIdle)
{
    coop::CooperatorConfiguration config;
    config.uring.deferTaskrun = true;

    coop::Cooperator cooperator(config);
    coop::Thread thread(&cooperator);

    cooperator.Submit([&](coop::Context* ctx)
    {
        auto* uring = coop::GetUring();
        if (uring->Ring()->flags & IORING_SETUP_DEFER_TASKRUN)
        {
            EXPECT_NE(uring->Ring()->flags & IORING_SETUP_TASKRUN_FLAG, 0u);
        }

        SocketPair sp;
        coop::io::Descriptor reader(coop::io::borrowed, sp.fds[0]);
        coop::io::Descriptor writer(coop::io::borrowed, sp.fds[1]);

        // Armed receive with no peer bytes yet: submit flushes via Poll(), then while parked with
        // zero incoming data NeedsPoll() remains false under TASKRUN_FLAG.
        //
        coop::Coordinator recvCoord;
        coop::io::Handle recvHandle(ctx, reader, &recvCoord);
        char rx[8] = {};
        ASSERT_TRUE(coop::io::Recv(recvHandle, rx, 4));
        uring->Poll();
        if ((uring->Ring()->flags & (IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_TASKRUN_FLAG)) ==
            (IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_TASKRUN_FLAG))
        {
            EXPECT_FALSE(uring->NeedsPoll());
        }

        // Asynchronous external write wakes WaitAndPoll() -> ReapOnly() cleanly.
        //
        std::jthread peer([&]()
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            ssize_t n = ::send(sp.fds[1], "ping", 4, MSG_NOSIGNAL);
            assert(n == 4);
            (void)n;
        });

        EXPECT_EQ(recvHandle.Wait(), 4);
        EXPECT_EQ(std::memcmp(rx, "ping", 4), 0);

        // Ready round-trip under DEFER_TASKRUN + sustained yield spinner.
        //
        ASSERT_EQ(coop::io::Send(writer, "pong", 4), 4);
        char rx2[8] = {};
        ASSERT_EQ(coop::io::Recv(reader, rx2, 4), 4);
        EXPECT_EQ(std::memcmp(rx2, "pong", 4), 0);

        ctx->GetCooperator()->Shutdown();
    });
}
