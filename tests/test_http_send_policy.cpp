#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <memory>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/eventfd.h>
#include <sys/mman.h>

#include <gtest/gtest.h>

#include "coop/alloc.h"
#include "coop/http/connection.h"
#include "coop/io/poll.h"
#include "coop/io/send_policy.h"
#include "coop/io/write.h"
#include "coop/time/now.h"
#include "coop/time/sleep.h"
#include "send_test_helpers.h"
#include "coop/http/detail/server_impl.hpp"

namespace
{

// The callback only updates caller-owned counters. In particular, no assertion,
// allocation or cooperative operation runs on the transport's callback path.
//
struct PolicyState
{
    size_t accepted = 0;
    size_t positiveCalls = 0;
    size_t zeroCalls = 0;
    size_t stopAfterBytes = 0;
    size_t refuseOnZeroCall = 0;
    int64_t startUs = 0;
    int64_t lastUs = 0;
    int64_t firstPositiveUs = 0;
    int64_t lastPositiveUs = 0;
    int64_t stopAfterUs = 0;
    int64_t wakeEveryUs = 0;
    int refusalError = -EDQUOT;
    bool refuseImmediately = false;
    bool refused = false;
    bool clockRegressed = false;

    static coop::io::SendPolicy::Decision Update(void* user, size_t bytes, int64_t now)
    {
        auto& state = *static_cast<PolicyState*>(user);
        if (state.startUs == 0) state.startUs = now;
        if (now < state.lastUs) state.clockRegressed = true;
        state.lastUs = now;
        state.accepted += bytes;
        if (bytes > 0)
        {
            ++state.positiveCalls;
            if (state.firstPositiveUs == 0) state.firstPositiveUs = now;
            state.lastPositiveUs = now;
        }
        else ++state.zeroCalls;
        if (state.refuseImmediately
            || (state.refuseOnZeroCall && state.zeroCalls >= state.refuseOnZeroCall)
            || (state.stopAfterBytes > 0 && state.accepted >= state.stopAfterBytes)
            || (state.stopAfterUs > 0 && now - state.startUs >= state.stopAfterUs))
        {
            state.refused = true;
            return {state.refusalError, 0};
        }
        return {0, state.wakeEveryUs > 0 ? now + state.wakeEveryUs : 0};
    }

    coop::io::SendPolicy Policy() { return {Update, this}; }
};

template<typename Fn>
void ForEachTransport(Fn fn)
{
    for (auto kind : {test::SendTransport::Plaintext, test::SendTransport::MemoryTls,
                      test::SendTransport::SocketTls})
    {
        SCOPED_TRACE(static_cast<int>(kind));
        test::RunInCooperator([&](coop::Context* ctx)
        {
            test::ScopedSigpipeBlock blockedSigpipe;
            ctx->SetDeadlineIn(std::chrono::seconds(3));
            auto pair = std::make_unique<test::SendPair>(kind);
            if (kind == test::SendTransport::Plaintext)
                fn(ctx, *pair, coop::http::PlaintextTransport(pair->server));
            else
                fn(ctx, *pair, coop::http::TlsTransport(*pair->serverTls, pair->server));
        }, {.stackSize = 65536});
    }
}

template<typename Transport>
auto MakeConnection(coop::Context* ctx, Transport transport, coop::time::Interval timeout)
{
    using Connection = coop::http::Connection<Transport>;
    return ctx->Allocate<Connection>(Connection::ExtraBytes(), transport, ctx,
        ctx->GetCooperator(), Connection::DEFAULT_BUFFER_SIZE,
        Connection::DEFAULT_SEND_BUFFER_SIZE, timeout);
}

// Read the wire directly: TLS accounting must match ciphertext accepted by the
// socket, rather than plaintext consumed by SSL_write or copied into a BIO.
//
size_t DrainWire(test::SendPair& pair)
{
    size_t total = 0;
    char buffer[4096];
    for (;;)
    {
        ssize_t n = recv(pair.client.m_fd, buffer, sizeof(buffer), MSG_DONTWAIT);
        if (n < 0)
        {
            EXPECT_TRUE(errno == EAGAIN || errno == EWOULDBLOCK);
            return total;
        }
        if (n == 0) return total;
        total += static_cast<size_t>(n);
    }
}

TEST(HttpSendPolicyTest, NativeConnectionSupportsBorrowingAndClearing)
{
    ForEachTransport([](coop::Context* ctx, test::SendPair&, auto transport)
    {
        auto conn = MakeConnection(ctx, transport, std::chrono::milliseconds(100));
        PolicyState state;
        state.refuseImmediately = true;
        auto policy = state.Policy();
        coop::http::ConnectionBase& base = *conn;
        ASSERT_TRUE(base.SetSendPolicy(&policy));
        ASSERT_TRUE(base.SetSendPolicy(nullptr));
        EXPECT_TRUE(base.SendRawBytes("x", 1));
        EXPECT_EQ(state.zeroCalls, 0u);
        EXPECT_EQ(state.positiveCalls, 0u);
    });
}

// Refusing the next pre-write check distinguishes one socket acceptance from
// repeated checks in HTTP, file staging and the native transport for that write.
//
TEST(HttpSendPolicyTest, OnePolicyCheckBeforeSingleSocketWrite)
{
    ForEachTransport([](coop::Context* ctx, test::SendPair& pair, auto transport)
    {
        auto conn = MakeConnection(ctx, transport, std::chrono::milliseconds(100));
        PolicyState state;
        state.refuseOnZeroCall = 2;
        auto policy = state.Policy();
        ASSERT_TRUE(conn->SetSendPolicy(&policy));
        EXPECT_TRUE(conn->SendRawBytes("x", 1));
        EXPECT_EQ(state.zeroCalls, 1u);
        EXPECT_EQ(state.positiveCalls, 1u);
        EXPECT_EQ(state.accepted, DrainWire(pair));
        EXPECT_GT(state.accepted, 0u);
        EXPECT_TRUE(conn->SetSendPolicy(nullptr));
    });
}

TEST(HttpSendPolicyTest, FileStagingDoesNotRepeatPreWritePolicyCheck)
{
    ForEachTransport([](coop::Context* ctx, test::SendPair& pair, auto transport)
    {
        coop::io::Descriptor file(memfd_create("send-policy-check", MFD_CLOEXEC));
        ASSERT_GE(file.m_fd, 0);
        ASSERT_EQ(coop::io::WriteKill(file, "x", 1, 0), 1);
        auto conn = MakeConnection(ctx, transport, std::chrono::milliseconds(100));
        PolicyState state;
        state.refuseOnZeroCall = 2;
        auto policy = state.Policy();
        ASSERT_TRUE(conn->SetSendPolicy(&policy));
        EXPECT_TRUE(conn->Sendfile(file.m_fd, 0, 1));
        EXPECT_EQ(state.zeroCalls, 1u);
        EXPECT_EQ(state.positiveCalls, 1u);
        EXPECT_EQ(state.accepted, DrainWire(pair));
        EXPECT_GT(state.accepted, 0u);
        EXPECT_TRUE(conn->SetSendPolicy(nullptr));
    });
}

// The timeout overload preserves a native transport's nested inactivity budget.
// A transport offering policy support must still receive that remaining slice
// when no policy is installed, including after an installed policy is cleared.
//
template<typename Native>
struct TimeoutDispatchTransport : Native
{
    explicit TimeoutDispatchTransport(Native native, size_t& timed, size_t& shared)
    : Native(native), timed(timed), shared(shared) {}
    size_t& timed;
    size_t& shared;

    int Send(const void* data, size_t size, coop::time::Interval timeout)
    {
        ++timed;
        EXPECT_GT(timeout.count(), 0);
        EXPECT_LE(timeout.count(), 100000);
        return Native::Send(data, size, timeout);
    }
    int Send(const void* data, size_t size, coop::io::detail::SendProgress& progress)
    {
        ++shared;
        return Native::Send(data, size, progress);
    }
    int Sendfile(int fd, off_t offset, size_t size, coop::time::Interval timeout)
    {
        ++timed;
        EXPECT_GT(timeout.count(), 0);
        EXPECT_LE(timeout.count(), 100000);
        return Native::Sendfile(fd, offset, size, timeout);
    }
    int Sendfile(int fd, off_t offset, size_t size, coop::io::detail::SendProgress& progress)
    {
        ++shared;
        return Native::Sendfile(fd, offset, size, progress);
    }
};

TEST(HttpSendPolicyTest, NullPolicyPreservesNestedTransportTimeouts)
{
    ForEachTransport([](coop::Context* ctx, test::SendPair&, auto transport)
    {
        size_t timed = 0, shared = 0;
        auto conn = MakeConnection(ctx, TimeoutDispatchTransport(transport, timed, shared),
                                   std::chrono::milliseconds(100));
        PolicyState state;
        auto policy = state.Policy();
        ASSERT_TRUE(conn->SetSendPolicy(&policy));
        ASSERT_TRUE(conn->SetSendPolicy(nullptr));
        EXPECT_TRUE(conn->SendRawBytes("x", 1));
        coop::io::Descriptor file(memfd_create("send-policy-timeout", MFD_CLOEXEC));
        ASSERT_GE(file.m_fd, 0);
        ASSERT_EQ(coop::io::WriteKill(file, "x", 1, 0), 1);
        EXPECT_TRUE(conn->Sendfile(file.m_fd, 0, 1));
        EXPECT_EQ(timed, 2u);
        EXPECT_EQ(shared, 0u);
    });
}

// A source that has not produced input yet models a cold file read without
// depending on page-cache state or a particular storage device. The wait uses
// the same progress checks and timeout retry protocol as native file staging.
//
template<typename Native>
struct PendingFileInputTransport : Native
{
    PendingFileInputTransport(Native native, coop::io::Descriptor& input)
    : Native(native), input(input) {}
    using Native::Sendfile;
    coop::io::Descriptor& input;

    int Sendfile(int fd, off_t offset, size_t size, coop::io::detail::SendProgress& progress)
    {
        for (;;)
        {
            coop::time::Interval remaining;
            if (int error = progress.Check(remaining); error < 0) return error;
            int result = remaining.count() > 0
                ? coop::io::PollKill(input, POLLIN, remaining)
                : coop::io::PollKill(input, POLLIN);
            if (progress.RetryTimeout(result)) continue;
            if (result < 0) return result;
            return Native::Sendfile(fd, offset, size, progress);
        }
    }
};

TEST(HttpSendPolicyTest, RequestedWakeInterruptsPendingFileInput)
{
    ForEachTransport([](coop::Context* ctx, test::SendPair& pair, auto transport)
    {
        coop::io::Descriptor input(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
        ASSERT_GE(input.m_fd, 0);
        auto conn = MakeConnection(ctx, PendingFileInputTransport(transport, input),
                                   std::chrono::milliseconds(200));
        PolicyState state;
        state.wakeEveryUs = 5000;
        state.stopAfterUs = 30000;
        auto policy = state.Policy();
        ASSERT_TRUE(conn->SetSendPolicy(&policy));
        int64_t const start = coop::time::MonotonicMicros();
        EXPECT_FALSE(conn->Sendfile(-1, 0, 1));
        int64_t const elapsed = coop::time::MonotonicMicros() - start;
        EXPECT_TRUE(state.refused);
        EXPECT_EQ(conn->Error(), -EDQUOT);
        EXPECT_GE(state.zeroCalls, 2u);
        EXPECT_EQ(state.accepted, 0u);
        EXPECT_EQ(DrainWire(pair), 0u);
        EXPECT_GE(elapsed, 20000);
        EXPECT_LT(elapsed, 125000);
        EXPECT_TRUE(conn->SetSendPolicy(nullptr));
    });
}

TEST(HttpSendPolicyTest, RequestedWakeInterruptsTlsWantRead)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        ctx->SetDeadlineIn(std::chrono::seconds(2));
        auto pair = std::make_unique<test::SendPair>(test::SendTransport::MemoryTls);
        // This independent server session has not received a ClientHello. SSL_write
        // therefore returns WANT_READ and the real memory-BIO send path waits for
        // input; the peer deliberately sends nothing to this session.
        coop::io::ssl::Connection waiting(pair->serverContext, pair->server,
                                          pair->serverBuffer, sizeof(pair->serverBuffer));
        auto conn = MakeConnection(ctx, coop::http::TlsTransport(waiting, pair->server),
                                   std::chrono::milliseconds(200));
        PolicyState state;
        state.wakeEveryUs = 5000;
        state.stopAfterUs = 30000;
        auto policy = state.Policy();
        ASSERT_TRUE(conn->SetSendPolicy(&policy));
        int64_t const start = coop::time::MonotonicMicros();
        EXPECT_FALSE(conn->SendRawBytes("x", 1));
        int64_t const elapsed = coop::time::MonotonicMicros() - start;
        EXPECT_TRUE(state.refused);
        EXPECT_EQ(conn->Error(), -EDQUOT);
        EXPECT_GE(state.zeroCalls, 2u);
        EXPECT_EQ(state.accepted, 0u);
        EXPECT_EQ(DrainWire(*pair), 0u);
        EXPECT_GE(elapsed, 20000);
        EXPECT_LT(elapsed, 125000);
        EXPECT_TRUE(conn->SetSendPolicy(nullptr));
    }, {.stackSize = 65536});
}

TEST(HttpSendPolicyTest, RefusalBeforeWriteEmitsNoWireBytes)
{
    ForEachTransport([](coop::Context* ctx, test::SendPair& pair, auto transport)
    {
        auto conn = MakeConnection(ctx, transport, std::chrono::milliseconds(100));
        PolicyState state;
        state.refuseImmediately = true;
        auto policy = state.Policy();
        ASSERT_TRUE(conn->SetSendPolicy(&policy));
        EXPECT_FALSE(conn->SendRawBytes("x", 1));
        EXPECT_TRUE(state.refused);
        EXPECT_GT(state.zeroCalls, 0u);
        EXPECT_EQ(state.accepted, 0u);
        EXPECT_EQ(DrainWire(pair), 0u);
        EXPECT_TRUE(conn->SetSendPolicy(nullptr));
    });
}

TEST(HttpSendPolicyTest, PartialAcceptedCountsMatchActualWireBytes)
{
    ForEachTransport([](coop::Context* ctx, test::SendPair& pair, auto transport)
    {
        auto conn = MakeConnection(ctx, transport, std::chrono::milliseconds(100));
        PolicyState state;
        state.stopAfterBytes = 1;
        auto policy = state.Policy();
        ASSERT_TRUE(conn->SetSendPolicy(&policy));
        std::string payload(128 * 1024, 'x');
        EXPECT_FALSE(conn->SendRawBytes(payload.data(), payload.size()));
        EXPECT_TRUE(state.refused);
        EXPECT_GT(state.positiveCalls, 0u);
        EXPECT_GT(state.accepted, 0u);
        EXPECT_LT(state.accepted, payload.size());
        EXPECT_EQ(state.accepted, DrainWire(pair));
        EXPECT_FALSE(state.clockRegressed);
        size_t calls = state.zeroCalls + state.positiveCalls;
        EXPECT_FALSE(conn->SendRawBytes("x", 1));
        EXPECT_EQ(state.zeroCalls + state.positiveCalls, calls);
        EXPECT_TRUE(conn->SetSendPolicy(nullptr));
    });
}

TEST(HttpSendPolicyTest, BlockedSendWakesForPolicyWithoutCountingTlsStaging)
{
    ForEachTransport([](coop::Context* ctx, test::SendPair& pair, auto transport)
    {
        pair.FillSocket();
        auto conn = MakeConnection(ctx, transport, std::chrono::milliseconds(500));
        PolicyState state;
        state.stopAfterUs = 70000;
        state.wakeEveryUs = 10000;
        auto policy = state.Policy();
        ASSERT_TRUE(conn->SetSendPolicy(&policy));
        const int64_t start = coop::time::MonotonicMicros();
        EXPECT_FALSE(conn->SendRawBytes("x", 1));
        const int64_t elapsed = coop::time::MonotonicMicros() - start;
        EXPECT_TRUE(state.refused);
        EXPECT_GE(state.zeroCalls, 4u);
        EXPECT_EQ(state.positiveCalls, 0u);
        EXPECT_EQ(state.accepted, 0u);
        EXPECT_GE(elapsed, 70000);
        EXPECT_LT(elapsed, 350000);
        EXPECT_FALSE(ctx->IsKilled());
        EXPECT_TRUE(conn->SetSendPolicy(nullptr));
    });
}

TEST(HttpSendPolicyTest, PolicyWakeupsDoNotRefreshTrueInactivity)
{
    ForEachTransport([](coop::Context* ctx, test::SendPair& pair, auto transport)
    {
        pair.FillSocket();
        auto conn = MakeConnection(ctx, transport, std::chrono::milliseconds(60));
        PolicyState state;
        state.wakeEveryUs = 10000;
        auto policy = state.Policy();
        ASSERT_TRUE(conn->SetSendPolicy(&policy));
        const int64_t start = coop::time::MonotonicMicros();
        EXPECT_FALSE(conn->SendRawBytes("x", 1));
        const int64_t elapsed = coop::time::MonotonicMicros() - start;
        EXPECT_FALSE(state.refused);
        EXPECT_GE(state.zeroCalls, 3u);
        EXPECT_EQ(state.accepted, 0u);
        EXPECT_GE(elapsed, 50000);
        EXPECT_LT(elapsed, 350000);
        EXPECT_FALSE(ctx->IsKilled());
        EXPECT_TRUE(conn->SetSendPolicy(nullptr));
    });
}

TEST(HttpSendPolicyTest, HealthySlowPeerRefreshesInactivityWithActualProgress)
{
    ForEachTransport([](coop::Context* ctx, test::SendPair& pair, auto transport)
    {
        auto conn = MakeConnection(ctx, transport, std::chrono::milliseconds(150));
        PolicyState state;
        state.stopAfterUs = 1500000;
        state.wakeEveryUs = 20000;
        auto policy = state.Policy();
        ASSERT_TRUE(conn->SetSendPolicy(&policy));
        std::string payload(512 * 1024, 'x');
        bool finished = false;
        size_t received = 0;
        ASSERT_TRUE(coop::Spawn({.stackSize = 65536}, [&](coop::Context*)
        {
            char buffer[16384];
            while (!finished && received < payload.size())
            {
                int n = pair.Recv(buffer, sizeof(buffer));
                if (n <= 0) break;
                received += static_cast<size_t>(n);
                coop::time::Sleep(std::chrono::milliseconds(8));
            }
        }));
        const int64_t start = coop::time::MonotonicMicros();
        bool sent = conn->SendRawBytes(payload.data(), payload.size());
        const int64_t elapsed = coop::time::MonotonicMicros() - start;
        finished = true;
        ctx->JoinChildren();
        EXPECT_TRUE(sent);
        EXPECT_GT(elapsed, 150000);
        EXPECT_FALSE(state.refused);
        EXPECT_GT(state.positiveCalls, 1u);
        EXPECT_GE(state.accepted, payload.size());
        EXPECT_GT(received, 0u);
        EXPECT_TRUE(conn->SetSendPolicy(nullptr));
    });
}

// Keep the native socket and TLS engines, while making each accepted plaintext
// byte occupy its own socket write (and, for TLS, its own encrypted record).
//
template<typename Native>
struct OneByteSendTransport : Native
{
    explicit OneByteSendTransport(Native native) : Native(native) {}
    using Native::Send;
    int Send(const void* data, size_t size, coop::io::detail::SendProgress& progress)
    {
        return Native::Send(data, std::min(size, size_t{1}), progress);
    }
};

// Memory-BIO receiving normally prefetches many tiny records into a 16KiB
// staging buffer. Feed one real wire record at a time so each decoded byte
// corresponds to freeing one queued socket buffer, as with socket-BIO SSL_read.
//
int RecvTrickleByte(test::SendPair& pair, char* byte)
{
    if (!pair.clientTls
        || BIO_method_type(SSL_get_rbio(pair.clientTls->m_ssl)) != BIO_TYPE_MEM)
        return pair.Recv(byte, 1);
    auto recvExactly = [&](char* data, size_t size)
    {
        size_t at = 0;
        while (at < size)
        {
            int n = coop::io::RecvKill(pair.client, data + at, size - at, 0,
                std::chrono::milliseconds(150));
            if (n <= 0) return false;
            at += static_cast<size_t>(n);
        }
        return true;
    };
    char header[5];
    if (!recvExactly(header, sizeof(header))) return -EIO;
    size_t length = (static_cast<unsigned char>(header[3]) << 8)
        | static_cast<unsigned char>(header[4]);
    char record[16384];
    EXPECT_EQ(static_cast<unsigned char>(header[0]), SSL3_RT_APPLICATION_DATA);
    EXPECT_LE(length, sizeof(record));
    if (length > sizeof(record) || !recvExactly(record, length)) return -EIO;
    BIO* input = SSL_get_rbio(pair.clientTls->m_ssl);
    EXPECT_EQ(BIO_ctrl_pending(input), 0u);
    EXPECT_EQ(BIO_write(input, header, sizeof(header)), static_cast<int>(sizeof(header)));
    EXPECT_EQ(BIO_write(input, record, length), static_cast<int>(length));
    return pair.Recv(byte, 1);
}

TEST(HttpSendPolicyTest, OneByteTrickleCannotExtendIndependentPolicyDuration)
{
    ForEachTransport([](coop::Context* ctx, test::SendPair& pair, auto transport)
    {
        auto conn = MakeConnection(ctx, OneByteSendTransport(transport),
            std::chrono::milliseconds(120));
        PolicyState state;
        state.stopAfterUs = 240000;
        state.wakeEveryUs = 5000;
        auto policy = state.Policy();
        ASSERT_TRUE(conn->SetSendPolicy(&policy));
        bool finished = false;
        size_t received = 0;
        ASSERT_TRUE(coop::Spawn({.stackSize = 65536}, [&](coop::Context*)
        {
            char byte;
            while (!finished)
            {
                if (RecvTrickleByte(pair, &byte) != 1) break;
                EXPECT_EQ(byte, 'x');
                ++received;
                coop::time::Sleep(std::chrono::milliseconds(40));
            }
        }));
        const std::string payload(128, 'x');
        const int64_t start = coop::time::MonotonicMicros();
        bool sent = conn->SendRawBytes(payload.data(), payload.size());
        const int64_t elapsed = coop::time::MonotonicMicros() - start;
        finished = true;
        ctx->JoinChildren();
        EXPECT_FALSE(sent);
        EXPECT_TRUE(state.refused);
        EXPECT_EQ(conn->Error(), -EDQUOT);
        EXPECT_GT(state.positiveCalls, 5u);
        EXPECT_GE(received, 4u);
        EXPECT_GT(state.lastPositiveUs - state.firstPositiveUs, 120000);
        EXPECT_GE(elapsed, 240000);
        EXPECT_LT(elapsed, 700000);
        EXPECT_FALSE(ctx->IsKilled());
        EXPECT_TRUE(conn->SetSendPolicy(nullptr));
    });
}

TEST(HttpSendPolicyTest, KillInterruptsBlockedPolicySendAndSchedulesSibling)
{
    ForEachTransport([](coop::Context* ctx, test::SendPair& pair, auto transport)
    {
        pair.FillSocket();
        PolicyState state;
        state.wakeEveryUs = 500000;
        auto policy = state.Policy();
        coop::Context::Handle sender;
        bool siblingRan = false;
        bool sent = true;
        int64_t elapsed = 0;
        coop::KillCause cause = coop::KillCause::None;
        ASSERT_TRUE(coop::Spawn({.stackSize = 65536}, [&](coop::Context* child)
        {
            auto conn = MakeConnection(child, transport, std::chrono::seconds(1));
            ASSERT_TRUE(conn->SetSendPolicy(&policy));
            const int64_t start = coop::time::MonotonicMicros();
            sent = conn->SendRawBytes("x", 1);
            elapsed = coop::time::MonotonicMicros() - start;
            cause = child->WhyKilled();
            EXPECT_TRUE(conn->SetSendPolicy(nullptr));
        }, &sender));
        ASSERT_TRUE(coop::Spawn([&](coop::Context*)
        {
            siblingRan = true;
            coop::time::Sleep(std::chrono::milliseconds(20));
            if (sender) sender.Kill();
        }));
        ctx->JoinChildren();
        EXPECT_TRUE(siblingRan);
        EXPECT_FALSE(sent);
        EXPECT_EQ(cause, coop::KillCause::Kill);
        EXPECT_LT(elapsed, 300000);
        EXPECT_EQ(state.accepted, 0u);
    });
}


TEST(HttpSendPolicyTest, PolicyCancellationErrorDoesNotAuthorizeFinalWrite)
{
    ForEachTransport([](coop::Context* ctx, test::SendPair& pair, auto transport)
    {
        auto conn = MakeConnection(ctx, transport, std::chrono::milliseconds(100));
        PolicyState state;
        state.refuseImmediately = true;
        state.refusalError = -ECANCELED;
        auto policy = state.Policy();
        ASSERT_TRUE(conn->SetSendPolicy(&policy));
        EXPECT_FALSE(conn->SendRawBytes("x", 1));
        EXPECT_TRUE(state.refused);
        EXPECT_GT(state.zeroCalls, 0u);
        EXPECT_EQ(state.accepted, 0u);
        EXPECT_EQ(DrainWire(pair), 0u);
        EXPECT_FALSE(ctx->IsKilled());
        EXPECT_EQ(conn->Error(), -ECANCELED);
        EXPECT_TRUE(conn->SetSendPolicy(nullptr));
    });
}

TEST(HttpSendPolicyTest, KilledContextStillChecksRefusalBeforeFinalWrite)
{
    ForEachTransport([](coop::Context* ctx, test::SendPair& pair, auto transport)
    {
        PolicyState state;
        state.refuseImmediately = true;
        auto policy = state.Policy();
        bool sent = true;
        ASSERT_TRUE(coop::Spawn({.stackSize = 65536}, [&](coop::Context* child)
        {
            auto conn = MakeConnection(child, transport, std::chrono::milliseconds(100));
            ASSERT_TRUE(conn->SetSendPolicy(&policy));
            child->KillSelf(coop::KillCause::Kill);
            sent = conn->SendRawBytes("x", 1);
            EXPECT_TRUE(conn->SetSendPolicy(nullptr));
        }));
        ctx->JoinChildren();
        EXPECT_FALSE(sent);
        EXPECT_TRUE(state.refused);
        EXPECT_GT(state.zeroCalls, 0u);
        EXPECT_EQ(state.accepted, 0u);
        EXPECT_EQ(DrainWire(pair), 0u);
    });
}

TEST(HttpSendPolicyTest, SendfilePolicyCountsOnlyAcceptedWireBytes)
{
    ForEachTransport([](coop::Context* ctx, test::SendPair& pair, auto transport)
    {
        std::string payload(128 * 1024, 'x');
        coop::io::Descriptor file(memfd_create("send-policy", MFD_CLOEXEC));
        ASSERT_GE(file.m_fd, 0);
        ASSERT_EQ(coop::io::WriteKill(file, payload.data(), payload.size(),
            0, 0, std::chrono::seconds(1)), static_cast<int>(payload.size()));
        auto conn = MakeConnection(ctx, transport, std::chrono::milliseconds(100));
        PolicyState state;
        state.stopAfterBytes = 1;
        auto policy = state.Policy();
        ASSERT_TRUE(conn->SetSendPolicy(&policy));
        EXPECT_FALSE(conn->Sendfile(file.m_fd, 0, payload.size()));
        EXPECT_TRUE(state.refused);
        EXPECT_GT(state.positiveCalls, 0u);
        EXPECT_GT(state.accepted, 0u);
        EXPECT_LT(state.accepted, payload.size());
        EXPECT_EQ(state.accepted, DrainWire(pair));
        EXPECT_TRUE(conn->SetSendPolicy(nullptr));
    });
}

TEST(HttpSendPolicyTest, BlockedSendfileWakesForPolicyWithoutCountingFileStaging)
{
    ForEachTransport([](coop::Context* ctx, test::SendPair& pair, auto transport)
    {
        std::string payload(16384, 'x');
        coop::io::Descriptor file(memfd_create("send-policy", MFD_CLOEXEC));
        ASSERT_GE(file.m_fd, 0);
        ASSERT_EQ(coop::io::WriteKill(file, payload.data(), payload.size(),
            0, 0, std::chrono::seconds(1)), static_cast<int>(payload.size()));
        pair.FillSocket();
        auto conn = MakeConnection(ctx, transport, std::chrono::milliseconds(500));
        PolicyState state;
        state.stopAfterUs = 70000;
        state.wakeEveryUs = 10000;
        auto policy = state.Policy();
        ASSERT_TRUE(conn->SetSendPolicy(&policy));
        const int64_t start = coop::time::MonotonicMicros();
        EXPECT_FALSE(conn->Sendfile(file.m_fd, 0, payload.size()));
        const int64_t elapsed = coop::time::MonotonicMicros() - start;
        EXPECT_TRUE(state.refused);
        EXPECT_GE(state.zeroCalls, 4u);
        EXPECT_EQ(state.positiveCalls, 0u);
        EXPECT_EQ(state.accepted, 0u);
        EXPECT_GE(elapsed, 70000);
        EXPECT_LT(elapsed, 350000);
        EXPECT_FALSE(ctx->IsKilled());
        EXPECT_TRUE(conn->SetSendPolicy(nullptr));
    });
}


// A continuing policy can request early wakeups, but cannot turn a terminal
// inactivity timeout into another retry. In particular the native sendfile
// wrapper must not spin when Prepare itself returns ETIMEDOUT.
//
template<typename Transport>
void CheckSendfilePolicyInactivity(coop::Context* ctx, test::SendPair& pair,
                                   Transport transport)
{
    std::string payload(128 * 1024, 'x');
    coop::io::Descriptor file(memfd_create("send-policy", MFD_CLOEXEC));
    ASSERT_GE(file.m_fd, 0);
    ASSERT_EQ(coop::io::WriteKill(file, payload.data(), payload.size(),
        0, 0, std::chrono::seconds(1)), static_cast<int>(payload.size()));
    pair.FillSocket();
    auto conn = MakeConnection(ctx, transport, std::chrono::milliseconds(60));
    PolicyState state;
    state.wakeEveryUs = 10000;
    auto policy = state.Policy();
    ASSERT_TRUE(conn->SetSendPolicy(&policy));
    const int64_t start = coop::time::MonotonicMicros();
    EXPECT_FALSE(conn->Sendfile(file.m_fd, 0, payload.size()));
    const int64_t end = coop::time::MonotonicMicros();
    const int64_t lastProgress = state.lastPositiveUs ? state.lastPositiveUs : start;
    EXPECT_FALSE(state.refused);
    EXPECT_GE(state.zeroCalls, 3u);
    EXPECT_LT(state.accepted, payload.size());
    EXPECT_GE(end - lastProgress, 50000);
    EXPECT_LT(end - start, 350000);
    EXPECT_FALSE(ctx->IsKilled());
    EXPECT_TRUE(conn->SetSendPolicy(nullptr));
}

TEST(HttpSendPolicyTest, SendfilePolicyWakeupsDoNotRefreshTrueInactivity)
{
    ForEachTransport([](coop::Context* ctx, test::SendPair& pair, auto transport)
    {
        CheckSendfilePolicyInactivity(ctx, pair, transport);
    });
}

TEST(HttpSendPolicyTest, KtlsSendfilePolicyWakeupsDoNotRefreshTrueInactivity)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        test::ScopedSigpipeBlock blockedSigpipe;
        ctx->SetDeadlineIn(std::chrono::seconds(3));
        auto pair = std::make_unique<test::SendPair>(test::SendTransport::Ktls);
        if (!pair->serverTls->m_ktlsTx)
            GTEST_SKIP() << "kernel TLS transmit is unavailable";
        CheckSendfilePolicyInactivity(ctx, *pair,
            coop::http::TlsTransport(*pair->serverTls, pair->server));
    }, {.stackSize = 65536});
}

TEST(HttpSendPolicyTest, PolicyWakeRetriesWriteBelowSocketReadinessThreshold)
{
    ForEachTransport([](coop::Context* ctx, test::SendPair& pair, auto transport)
    {
        pair.FillSocket();
        auto conn = MakeConnection(ctx, transport, std::chrono::milliseconds(100));
        PolicyState state;
        state.wakeEveryUs = 5000;
        auto policy = state.Policy();
        ASSERT_TRUE(conn->SetSendPolicy(&policy));
        bool peerRan = false;
        ASSERT_TRUE(coop::Spawn([&](coop::Context*)
        {
            coop::time::Sleep(std::chrono::milliseconds(10));
            char buffer[4096];
            // Free one queued socket buffer without crossing the POLLOUT low-water
            // threshold. A small write still fits; the policy wake must retry it.
            ssize_t n = recv(pair.client.m_fd, buffer, sizeof(buffer), MSG_DONTWAIT);
            EXPECT_EQ(n, static_cast<ssize_t>(sizeof(buffer)));
            pollfd writable{pair.server.m_fd, POLLOUT, 0};
            EXPECT_EQ(poll(&writable, 1, 0), 0);
            EXPECT_EQ(writable.revents & POLLOUT, 0);
            peerRan = true;
        }));
        const int64_t start = coop::time::MonotonicMicros();
        bool sent = conn->SendRawBytes("x", 1);
        const int64_t elapsed = coop::time::MonotonicMicros() - start;
        ctx->JoinChildren();
        EXPECT_TRUE(peerRan);
        EXPECT_TRUE(sent);
        EXPECT_GT(state.accepted, 0u);
        EXPECT_FALSE(state.refused);
        EXPECT_LT(elapsed, 100000);
        EXPECT_FALSE(ctx->IsKilled());
        EXPECT_TRUE(conn->SetSendPolicy(nullptr));
    });
}

} // namespace
