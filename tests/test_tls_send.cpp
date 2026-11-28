#include <cerrno>
#include <memory>
#include <gtest/gtest.h>

#include "coop/io/ssl/send.h"
#include "test_helpers.h"
#include "tls_pair_helpers.h"

TEST(IoTest, UserspaceTlsTerminalSendDoesNotStartAnUnflushableRecord)
{
    test::RunInCooperator([](coop::Context*)
    {
        auto pair = std::make_unique<test::TlsPair>();
        pair->FillSocket();
        char discard[4096];
        while (::recv(pair->client.m_fd, discard, sizeof(discard), MSG_DONTWAIT) > 0) {}
        // A full plaintext record exceeds the staging buffer once TLS framing is added.
        // A terminal nonwaiting operation must refuse before consuming any plaintext.
        char data[16384]{};
        EXPECT_LT(coop::io::ssl::TrySend(*pair->serverTls, data, sizeof(data)), 0);
        EXPECT_EQ(BIO_ctrl_pending(SSL_get_wbio(pair->serverTls->m_ssl)), 0u);
        EXPECT_LT(::recv(pair->client.m_fd, discard, sizeof(discard), MSG_DONTWAIT), 0);
        EXPECT_TRUE(errno == EAGAIN || errno == EWOULDBLOCK);
    }, {.stackSize = 131072});
}

TEST(IoTest, SocketBioTerminalSendRefusesBeforePublishingAndStaysFailed)
{
    test::RunInCooperator([](coop::Context*)
    {
        auto pair = std::make_unique<test::TlsPair>(true);
        ASSERT_FALSE(pair->serverTls->m_ktlsTx);
        char received;
        ASSERT_EQ(::recv(pair->client.m_fd, &received, 1, MSG_DONTWAIT | MSG_PEEK), -1);
        ASSERT_TRUE(errno == EAGAIN || errno == EWOULDBLOCK);
        auto* output = SSL_get_wbio(pair->serverTls->m_ssl);
        uint64_t const written = BIO_number_written(output);
        constexpr char payload[] = "terminal response";

        // The peer is ready: refusal must precede SSL_write even for a small record that fits.
        EXPECT_EQ(coop::io::ssl::TrySend(*pair->serverTls, payload, sizeof(payload)), -EAGAIN);
        EXPECT_EQ(BIO_number_written(output), written);
        EXPECT_EQ(::recv(pair->client.m_fd, &received, 1, MSG_DONTWAIT | MSG_PEEK), -1);
        EXPECT_TRUE(errno == EAGAIN || errno == EWOULDBLOCK);
        EXPECT_TRUE(pair->serverTls->m_finalSendAttempted);
        EXPECT_TRUE(pair->serverTls->m_writeFailed);

        EXPECT_EQ(coop::io::ssl::TrySend(*pair->serverTls, payload, sizeof(payload)), -EPIPE);
        EXPECT_EQ(coop::io::ssl::SendKill(*pair->serverTls, payload, sizeof(payload)), -EPIPE);
        EXPECT_EQ(BIO_number_written(output), written);
    }, {.stackSize = 131072});
}
