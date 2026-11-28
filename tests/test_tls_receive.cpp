#include <cerrno>
#include <cstring>
#include <memory>
#include <openssl/err.h>
#include <gtest/gtest.h>

#include "coop/coordinate_with.h"
#include "coop/coordinator.h"
#include "coop/io/ssl/recv.h"
#include "coop/self.h"
#include "test_helpers.h"
#include "send_test_helpers.h"
#include "tls_pair_helpers.h"

TEST(IoTest, KtlsReceiveRejectsUnauthenticatedEof)
{
    test::RunInCooperator([](coop::Context*)
    {
        auto pair = std::make_unique<test::SendPair>(test::SendTransport::Ktls);
        if (!pair->clientTls->m_ktlsRx) GTEST_SKIP() << "kernel TLS receive unavailable";
        ASSERT_EQ(::shutdown(pair->server.m_fd, SHUT_WR), 0);
        char byte;
        EXPECT_LT(coop::io::ssl::RecvKill(*pair->clientTls, &byte, 1,
                                          std::chrono::seconds(1)), 0);
    }, {.stackSize = 131072});
}

TEST(IoTest, KtlsReceiveRecognizesAuthenticatedClose)
{
    test::RunInCooperator([](coop::Context*)
    {
        auto pair = std::make_unique<test::SendPair>(test::SendTransport::Ktls);
        if (!pair->clientTls->m_ktlsRx) GTEST_SKIP() << "kernel TLS receive unavailable";
        ASSERT_EQ(pair->serverTls->ShutdownWriteKill(std::chrono::seconds(1)), 0);
        char byte;
        EXPECT_EQ(coop::io::ssl::RecvKill(*pair->clientTls, &byte, 1,
                                          std::chrono::seconds(1)), 0);
    }, {.stackSize = 131072});
}

TEST(IoTest, SocketBioReceiveIgnoresStaleErrorBeforeAuthenticatedClose)
{
    test::RunInCooperator([](coop::Context*)
    {
        auto pair = std::make_unique<test::SendPair>(test::SendTransport::SocketTls);
        ASSERT_EQ(pair->serverTls->ShutdownWriteKill(std::chrono::seconds(1)), 0);
        ERR_raise(ERR_LIB_SSL, ERR_R_INTERNAL_ERROR);
        ASSERT_NE(ERR_peek_error(), 0u);
        char byte;
        EXPECT_EQ(coop::io::ssl::RecvKill(*pair->clientTls, &byte, 1,
                                          std::chrono::seconds(1)), 0);
        ERR_clear_error();
    }, {.stackSize = 131072});
}

TEST(IoTest, KtlsReceiveIgnoresStaleErrorBeforeAuthenticatedClose)
{
    test::RunInCooperator([](coop::Context*)
    {
        auto pair = std::make_unique<test::SendPair>(test::SendTransport::Ktls);
        if (!pair->clientTls->m_ktlsRx) GTEST_SKIP() << "kernel TLS receive unavailable";
        ASSERT_EQ(pair->serverTls->ShutdownWriteKill(std::chrono::seconds(1)), 0);
        ERR_raise(ERR_LIB_SSL, ERR_R_INTERNAL_ERROR);
        ASSERT_NE(ERR_peek_error(), 0u);
        char byte;
        EXPECT_EQ(coop::io::ssl::RecvKill(*pair->clientTls, &byte, 1,
                                          std::chrono::seconds(1)), 0);
        ERR_clear_error();
    }, {.stackSize = 131072});
}

TEST(IoTest, SocketBioReceiveIgnoresPeerErrorAfterReadinessWait)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        auto pair = std::make_unique<test::SendPair>(test::SendTransport::SocketTls);
        coop::Coordinator start(ctx);
        ASSERT_TRUE(coop::Spawn({.stackSize = 65536}, [&](coop::Context* child)
        {
            start.Acquire(child);
            start.Release(child, false);
            EXPECT_EQ(pair->serverTls->ShutdownWriteKill(std::chrono::seconds(1)), 0);
            ERR_raise(ERR_LIB_SSL, ERR_R_INTERNAL_ERROR);
        }));
        // Queue the sender without switching, so the receive parks before the close is sent.
        start.Release(ctx, false);
        ERR_clear_error();
        char byte;
        EXPECT_EQ(coop::io::ssl::RecvKill(*pair->clientTls, &byte, 1,
                                          std::chrono::seconds(1)), 0);
        ERR_clear_error();
        ctx->JoinChildren();
    }, {.stackSize = 131072});
}

namespace
{

void CheckTls13ReceiveClosure(test::SendTransport kind, bool authenticated)
{
    test::RunInCooperator([&](coop::Context* ctx)
    {
        ctx->SetDeadlineIn(std::chrono::seconds(2));
        auto pair = std::make_unique<test::SendPair>(kind, TLS1_3_VERSION, true);
        ASSERT_EQ(SSL_version(pair->clientTls->m_ssl), TLS1_3_VERSION);
        ASSERT_EQ(SSL_version(pair->serverTls->m_ssl), TLS1_3_VERSION);
        sockaddr_storage address{};
        socklen_t length = sizeof(address);
        ASSERT_EQ(getsockname(pair->client.m_fd, reinterpret_cast<sockaddr*>(&address),
                              &length), 0);
        ASSERT_EQ(address.ss_family, AF_INET);
        if (kind == test::SendTransport::Ktls)
        {
            if (!pair->clientTls->m_ktlsRx)
                GTEST_SKIP() << "TLS 1.3 kernel receive offload unavailable";
        }
        else
        {
            ASSERT_FALSE(pair->clientTls->m_ktlsRx);
        }

        constexpr char payload[] = "last application record";
        ASSERT_EQ(coop::io::ssl::SendKill(*pair->serverTls, payload, sizeof(payload),
                                          std::chrono::seconds(1)), sizeof(payload));
        char received[sizeof(payload)]{};
        size_t offset = 0;
        while (offset < sizeof(received))
        {
            int count = coop::io::ssl::RecvKill(*pair->clientTls, received + offset,
                                               sizeof(received) - offset,
                                               std::chrono::seconds(1));
            ASSERT_GT(count, 0);
            offset += static_cast<size_t>(count);
        }
        EXPECT_EQ(std::memcmp(received, payload, sizeof(payload)), 0);
        if (authenticated)
        {
            ASSERT_EQ(pair->serverTls->ShutdownWriteKill(std::chrono::seconds(1)), 0);
        }
        else
        {
            ASSERT_EQ(::shutdown(pair->server.m_fd, SHUT_WR), 0);
        }
        char byte;
        int result = coop::io::ssl::RecvKill(*pair->clientTls, &byte, 1,
                                            std::chrono::seconds(1));
        if (authenticated) EXPECT_EQ(result, 0);
        else EXPECT_LT(result, 0);
    }, {.stackSize = 131072});
}

} // namespace

TEST(IoTest, Tls13SocketBioReceiveRecognizesAuthenticatedClose)
{
    CheckTls13ReceiveClosure(test::SendTransport::SocketTls, true);
}

TEST(IoTest, Tls13SocketBioReceiveRejectsTcpTruncation)
{
    CheckTls13ReceiveClosure(test::SendTransport::SocketTls, false);
}

TEST(IoTest, Tls13KtlsReceiveRecognizesAuthenticatedClose)
{
    CheckTls13ReceiveClosure(test::SendTransport::Ktls, true);
}

TEST(IoTest, Tls13KtlsReceiveRejectsTcpTruncation)
{
    CheckTls13ReceiveClosure(test::SendTransport::Ktls, false);
}
