#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <cerrno>
#include <cstring>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "coop/io/uring.h"
#include "coop/http/connection.h"
#include "coop/http/detail/server_impl.hpp"
#include "coop/ws/connection.h"
#include "coop/ws/detail/connection_impl.hpp"
#include "coop/ws/upgrade.h"

// This executable uses scripted transports and no kernel timers. Interpose only
// its monotonic clock so timeout tests exercise the production send loops without
// assuming an upper bound on host scheduling latency. Other clocks remain real.
//
namespace
{
std::atomic<int64_t> simulatedNowUs{-1};
struct SendClock
{
    SendClock() { simulatedNowUs.store(1000000); }
    ~SendClock() { simulatedNowUs.store(-1); }
};
}

extern "C" int __real_clock_gettime(clockid_t, timespec*) noexcept;
__attribute__((no_sanitize("thread")))
extern "C" int __wrap_clock_gettime(clockid_t clock, timespec* value) noexcept
{
    int64_t const now = simulatedNowUs.load();
    if (clock != CLOCK_MONOTONIC || now < 0) return __real_clock_gettime(clock, value);
    value->tv_sec = now / 1000000;
    value->tv_nsec = (now % 1000000) * 1000;
    return 0;
}

namespace
{
using coop::ws::Opcode;

struct Script
{
    std::string input;
    std::string sent;
    size_t offset{0};
    size_t stride{1};
    size_t reads{0};
    size_t sends{0};
    int terminal{0};
    bool failSend{false};
    bool zeroSend{false};
    coop::io::Descriptor* descriptor{nullptr};
    int64_t sendDelayUs{0};
    size_t sendLimit{std::numeric_limits<size_t>::max()};
    std::vector<int64_t> sendTimeouts;
};

struct Transport
{
    static constexpr bool kSpliceable = false;
    Script* script;
    coop::io::Descriptor& Descriptor() { return *script->descriptor; }
    int Recv(void* data, size_t size, int, coop::time::Interval)
    {
        ++script->reads;
        size_t count = std::min({size, script->stride, script->input.size() - script->offset});
        if (!count) return script->terminal;
        memcpy(data, script->input.data() + script->offset, count);
        script->offset += count;
        return static_cast<int>(count);
    }
    int SendAll(const void* data, size_t size)
    {
        ++script->sends;
        if (script->failSend) return -EPIPE;
        if (script->zeroSend) return 0;
        script->sent.append(static_cast<const char*>(data), size);
        return static_cast<int>(size);
    }
    int SendfileAll(int, off_t, size_t) { return -ENOTSUP; }
    int Send(const void* data, size_t size, coop::time::Interval timeout)
    {
        if (script->sendDelayUs)
        {
            script->sendTimeouts.push_back(timeout.count());
            int64_t const wait = timeout.count() > 0
                ? std::min<int64_t>(script->sendDelayUs, timeout.count()) : script->sendDelayUs;
            simulatedNowUs.fetch_add(wait);
            if (wait < script->sendDelayUs) return -ETIMEDOUT;
        }
        return SendAll(data, std::min(size, script->sendLimit));
    }
    int Sendfile(int, off_t, size_t, coop::time::Interval) { return -ENOTSUP; }
};

using Ws = coop::ws::Connection<Transport>;
using Http = coop::http::Connection<Transport>;

// Both parsers use their native contiguous trailing buffers and the production CRTP
// implementation. The descriptor exists only to satisfy HTTP's descriptor accessor;
// neither its ring nor any socket is initialized or used.
template<typename Connection>
struct Owned
{
    Connection* ptr;
    explicit Owned(Script& script, size_t recv = 32, size_t send = 64,
                   coop::time::Interval timeout = std::chrono::seconds(30))
    {
        void* storage = ::operator new(sizeof(Connection) + Connection::ExtraBytes(recv, send));
        if constexpr (std::is_same_v<Connection, Ws>)
            ptr = new (storage) Connection(Transport{&script}, nullptr, recv, send, timeout);
        else
            ptr = new (storage) Connection(Transport{&script}, nullptr, nullptr, recv, send, timeout);
    }
    ~Owned() { ptr->~Connection(); ::operator delete(ptr); }
    Connection* operator->() { return ptr; }
    Connection& operator*() { return *ptr; }
};

std::string Frame(Opcode opcode, bool fin, std::string_view data)
{
    std::string result;
    result += static_cast<char>((fin ? 0x80 : 0) | static_cast<unsigned>(opcode));
    size_t size = data.size();
    if (size <= 125) result += static_cast<char>(0x80 | size);
    else if (size <= 65535)
    {
        result += static_cast<char>(0x80 | 126);
        result += static_cast<char>(size >> 8);
        result += static_cast<char>(size);
    }
    else
    {
        result += static_cast<char>(0x80 | 127);
        for (int i = 7; i >= 0; --i) result += static_cast<char>(size >> (8 * i));
    }
    constexpr char mask[] = {0x12, 0x34, 0x56, 0x78};
    result.append(mask, 4);
    for (size_t i = 0; i < size; ++i) result += data[i] ^ mask[i & 3];
    return result;
}

TEST(WsParserTest, ClosePayloadSurvivesEveryReceiveBoundary)
{
    std::string payload("\x03\xe8", 2);
    payload += std::string(123, 'x');
    for (size_t stride = 1; stride < 135; ++stride)
    {
        SCOPED_TRACE(stride);
        Script script{Frame(Opcode::Close, true, payload) + Frame(Opcode::Text, true, "after")};
        script.stride = stride;
        Owned<Ws> ws(script, 12);
        std::string got;
        while (auto* frame = ws->NextFrame())
        {
            EXPECT_TRUE(frame->IsClose());
            EXPECT_GE(frame->data, ws->m_buf);
            EXPECT_LT(frame->data, ws->m_buf + ws->m_recvBufSize);
            got.append(static_cast<const char*>(frame->data), frame->size);
            EXPECT_EQ(frame->complete, got.size() == payload.size());
            EXPECT_EQ(ws->PeerClosed(), frame->complete);
        }
        EXPECT_EQ(got, payload);
        EXPECT_TRUE(ws->PeerClosed());
        EXPECT_EQ(ws->Error(), 0);
    }
}

TEST(WsParserTest, SkipRemainingClosePayload)
{
    Script script{Frame(Opcode::Close, true, std::string("\x03\xe8reason", 8))};
    Owned<Ws> ws(script);
    auto* frame = ws->NextFrame();
    ASSERT_NE(frame, nullptr);
    ASSERT_FALSE(frame->complete);
    ws->SkipPayload();
    EXPECT_TRUE(ws->PeerClosed());
    size_t reads = script.reads;
    EXPECT_EQ(ws->NextFrame(), nullptr);
    EXPECT_EQ(script.reads, reads);
}

TEST(WsParserTest, TruncatedCloseIsNotPeerClosure)
{
    Script script{Frame(Opcode::Close, true, std::string("\x03\xe8reason", 8))};
    script.input.pop_back();
    Owned<Ws> ws(script);
    while (ws->NextFrame()) {}
    EXPECT_FALSE(ws->PeerClosed());
    EXPECT_EQ(ws->Error(), -ECONNRESET);
    size_t reads = script.reads;
    EXPECT_EQ(ws->NextFrame(), nullptr);
    EXPECT_EQ(script.reads, reads);
}

TEST(WsParserTest, NativeTransportErrorPreserved)
{
    Script script;
    script.terminal = -ECANCELED;
    Owned<Ws> ws(script);
    EXPECT_EQ(ws->NextFrame(), nullptr);
    EXPECT_EQ(ws->Error(), -ECANCELED);
}

TEST(WsParserTest, LargeFramesStreamThroughSmallBuffer)
{
    std::string payload(70000, 'a');
    for (size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<char>(i);
    Script script{Frame(Opcode::Binary, true, payload)};
    script.stride = 19;
    Owned<Ws> ws(script, 12);
    std::string got;
    while (got.size() < payload.size())
    {
        auto* frame = ws->NextFrame();
        ASSERT_NE(frame, nullptr);
        got.append(static_cast<const char*>(frame->data), frame->size);
    }
    EXPECT_EQ(got, payload);
    EXPECT_EQ(ws->Error(), 0);
}

TEST(WsParserTest, RejectsNonminimalLengthsWithoutAutomaticReplyWhenDisabled)
{
    for (auto bytes : {std::string("\x82\xfe\0\x01", 4),
                       std::string("\x82\xff\0\0\0\0\0\0\0\x7e", 10)})
    {
        Script script{bytes + std::string(4, '\0')};
        Owned<Ws> ws(script);
        ws->SetAutoCloseOnError(false);
        EXPECT_EQ(ws->NextFrame(), nullptr);
        EXPECT_EQ(ws->ProtocolError(), 1002);
        EXPECT_EQ(ws->Error(), -EPROTO);
        EXPECT_TRUE(script.sent.empty());
        EXPECT_TRUE(ws->Close(1002));
        EXPECT_EQ(script.sent.size(), 4);
    }
}

TEST(WsParserTest, ControlFramesDoNotConsumeDataMessageBudget)
{
    Script script{Frame(Opcode::Text, false, "a") + Frame(Opcode::Ping, true, "12345")
                + Frame(Opcode::Continuation, true, "b")};
    script.stride = 100;
    Owned<Ws> ws(script, 64);
    ws->SetMaxMessageSize(2);
    auto* first = ws->NextFrame();
    ASSERT_NE(first, nullptr);
    EXPECT_TRUE(first->IsText());
    auto* ping = ws->NextFrame();
    ASSERT_NE(ping, nullptr);
    EXPECT_TRUE(ping->IsPing());
    auto* last = ws->NextFrame();
    ASSERT_NE(last, nullptr);
    EXPECT_TRUE(last->IsText());
    EXPECT_TRUE(last->fin);
    EXPECT_EQ(ws->ProtocolError(), 0);
}

TEST(WsParserTest, CumulativeMessageBudgetAndCallerRaisedLimit)
{
    Script script{Frame(Opcode::Text, false, "ab") + Frame(Opcode::Continuation, true, "cd")};
    script.stride = 100;
    Owned<Ws> ws(script, 64);
    ws->SetMaxMessageSize(3);
    ASSERT_NE(ws->NextFrame(), nullptr);
    EXPECT_EQ(ws->NextFrame(), nullptr);
    EXPECT_EQ(ws->ProtocolError(), 1009);

    // Advertise a larger message and deliver only its first byte. Admission must not
    // allocate or demand the entire declared body before returning that borrowed span.
    std::string largeHeader("\x82\xff", 2);
    uint64_t declaredSize = 17 * 1024 * 1024;
    for (int i = 7; i >= 0; --i) largeHeader += static_cast<char>(declaredSize >> (8 * i));
    largeHeader.append(4, '\0');
    Script raised{largeHeader + "a"};
    raised.stride = 128;
    Owned<Ws> larger(raised, 128);
    larger->SetMaxMessageSize(std::numeric_limits<size_t>::max());
    EXPECT_NE(larger->NextFrame(), nullptr);
    EXPECT_EQ(larger->ProtocolError(), 0);
}

TEST(WsParserTest, ExplicitOutboundFragmentsAndControlInterleaving)
{
    Script script;
    Owned<Ws> ws(script);
    EXPECT_FALSE(ws->SendFragment(Opcode::Continuation, true, "x", 1));
    EXPECT_TRUE(ws->SendFragment(Opcode::Text, false, "a", 1));
    EXPECT_FALSE(ws->SendBinary("x", 1));
    EXPECT_TRUE(ws->SendPing("p", 1));
    EXPECT_TRUE(ws->SendFragment(Opcode::Continuation, true, "b", 1));
    EXPECT_EQ(script.sent, std::string("\x01\x01" "a" "\x89\x01" "p" "\x80\x01" "b", 9));
    EXPECT_TRUE(ws->Close(1000));
    size_t sends = script.sends;
    EXPECT_FALSE(ws->SendText("x", 1));
    EXPECT_FALSE(ws->SendPing(nullptr, 0));
    EXPECT_EQ(script.sends, sends);
}

TEST(WsParserTest, SendFailuresAreStickyIncludingRepeatedClose)
{
    for (bool zeroSend : {false, true})
    {
        Script script;
        script.failSend = !zeroSend;
        script.zeroSend = zeroSend;
        Owned<Ws> ws(script);
        EXPECT_FALSE(ws->Close(1000));
        EXPECT_TRUE(ws->SendError());
        size_t sends = script.sends;
        EXPECT_FALSE(ws->Close(1000));
        EXPECT_FALSE(ws->SendText("x", 1));
        EXPECT_EQ(script.sends, sends);
    }
}

TEST(WsParserTest, SendingPreservesBorrowedReceiveSpan)
{
    Script script{Frame(Opcode::Binary, true, "borrowed bytes")};
    script.stride = 128;
    Owned<Ws> ws(script, 64, 2);
    auto* frame = ws->NextFrame();
    ASSERT_NE(frame, nullptr);
    const void* data = frame->data;
    size_t size = frame->size;
    EXPECT_TRUE(ws->SendBinary(data, size));
    EXPECT_EQ(frame->data, data);
    EXPECT_EQ(std::string_view(static_cast<const char*>(data), size), "borrowed bytes");
}

std::string Handshake(std::string fields = {})
{
    return "GET /ws HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\n"
           "Connection: keep-alive, Upgrade\r\n"
           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
           "Sec-WebSocket-Version: 13\r\n" + fields + "\r\n";
}

class WsUpgradeParserTest : public testing::Test
{
  protected:
    coop::io::Uring ring;
    coop::io::Descriptor descriptor{coop::io::borrowed, -1, &ring};
};

TEST_F(WsUpgradeParserTest, EveryReceiveBoundaryAndLeftoverFrame)
{
    for (size_t stride = 1; stride < 220; ++stride)
    {
        SCOPED_TRACE(stride);
        Script script{Handshake() + Frame(Opcode::Text, true, "hello")};
        script.stride = stride;
        script.descriptor = &descriptor;
        Owned<Http> http(script, 64);
        ASSERT_TRUE(coop::ws::Upgrade(*http));
        EXPECT_FALSE(http->KeepAlive());
        EXPECT_FALSE(http->Reusable());
        ASSERT_NE(script.sent.find("s3pPLMBiTxaQ9kYGzzhZRbK+xOo="), std::string::npos) << script.sent;
        size_t recv = 64;
        void* storage = ::operator new(sizeof(Ws) + Ws::ExtraBytes(recv, 64));
        auto* ws = new (storage) Ws(Transport{&script}, nullptr, recv, 64,
                                    std::chrono::seconds(30),
                                    http->LeftoverData(), http->LeftoverSize());
        std::string got;
        while (got.size() < 5)
        {
            auto* frame = ws->NextFrame();
            ASSERT_NE(frame, nullptr);
            got.append(static_cast<const char*>(frame->data), frame->size);
        }
        EXPECT_EQ(got, "hello");
        ws->~Ws();
        ::operator delete(storage);
    }
}

TEST_F(WsUpgradeParserTest, LongTokenListsStreamWithoutAccumulation)
{
    std::string request = Handshake();
    auto pos = request.find("keep-alive, Upgrade");
    request.replace(pos, strlen("keep-alive, Upgrade"), std::string(4000, 'x') + ", UpGrAdE");
    Script script{request};
    script.descriptor = &descriptor;
    Owned<Http> http(script, 64);
    EXPECT_TRUE(coop::ws::Upgrade(*http));
}

TEST_F(WsUpgradeParserTest, InvalidSingleValuesAndMethodRejected)
{
    std::vector<std::string> requests{
        Handshake("Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"),
        Handshake("Sec-WebSocket-Version: 13\r\n"),
        Handshake("Content-Length: 1\r\n"),
        Handshake("Transfer-Encoding: chunked\r\n") + "0\r\n\r\n",
    };
    auto badKey = Handshake();
    badKey.replace(badKey.find("dGhlIHNhbXBsZSBub25jZQ=="), 24, "aaaaaaaaaaaaaaaaaaaaaa==");
    requests.push_back(badKey);
    auto post = Handshake();
    post.replace(0, 3, "POST");
    requests.push_back(post);
    auto http10 = Handshake();
    http10.replace(http10.find("HTTP/1.1"), 8, "HTTP/1.0");
    requests.push_back(http10);
    for (const auto& request : requests)
    {
        SCOPED_TRACE(request);
        Script script{request};
        script.descriptor = &descriptor;
        Owned<Http> http(script, 64);
        EXPECT_FALSE(coop::ws::Upgrade(*http, false));
        EXPECT_TRUE(script.sent.empty());
    }
}

TEST_F(WsUpgradeParserTest, InvalidHandshakeDefaultReplyAndSendFailure)
{
    Script script{Handshake("Sec-WebSocket-Version: 13\r\n")};
    script.descriptor = &descriptor;
    Owned<Http> http(script, 64);
    EXPECT_FALSE(coop::ws::Upgrade(*http));
    EXPECT_EQ(script.sent.find("HTTP/1.1 400"), 0);
    EXPECT_NE(script.sent.find("Content-Length: 24"), std::string::npos);
    EXPECT_FALSE(http->KeepAlive());

    Script failed{Handshake()};
    failed.descriptor = &descriptor;
    failed.failSend = true;
    Owned<Http> failedHttp(failed, 64);
    EXPECT_FALSE(coop::ws::Upgrade(*failedHttp));
    EXPECT_TRUE(failedHttp->SendError());
    EXPECT_FALSE(failedHttp->KeepAlive());
}

TEST_F(WsUpgradeParserTest, TruncatedHeaderBlockNeverSendsSwitchingProtocols)
{
    Script script{Handshake()};
    script.input.resize(script.input.size() - 2);
    script.descriptor = &descriptor;
    Owned<Http> http(script, 64);
    EXPECT_FALSE(coop::ws::Upgrade(*http));
    EXPECT_EQ(script.sent.find("101 Switching"), std::string::npos);
    EXPECT_NE(http->Error(), 0);
}
} // namespace

TEST(WsParser, InvalidCloseCodesDoNotWriteOrChangeState)
{
    for (uint16_t code : {0, 999, 1004, 1005, 1006, 1015, 5000, 65535})
    {
        SCOPED_TRACE(code);
        Script script;
        Owned<Ws> conn(script);
        EXPECT_FALSE(conn->Close(code, "reason"));
        EXPECT_TRUE(script.sent.empty());
        EXPECT_FALSE(conn->SendError());
        EXPECT_TRUE(conn->SendText("still open", 10));
        EXPECT_TRUE(conn->Close(1000, "valid"));
    }
}

namespace
{
struct CodeOnlyConnection final : coop::ws::ConnectionBase
{
    coop::io::Uring ring;
    coop::io::Descriptor descriptor{coop::io::borrowed, -1, &ring};
    uint16_t lastCode = 0;
    coop::ws::Frame* NextFrame() override { return nullptr; }
    void SkipPayload() override {}
    bool PeerClosed() const override { return false; }
    int Error() const override { return 0; }
    bool SendText(const void*, size_t) override { return false; }
    bool SendBinary(const void*, size_t) override { return false; }
    bool SendFragment(Opcode, bool, const void*, size_t) override { return false; }
    bool SendPing(const void*, size_t) override { return false; }
    bool SendPong(const void*, size_t) override { return false; }
    bool Close(uint16_t code) override { lastCode = code; return true; }
    bool SendError() const override { return false; }
    uint16_t ProtocolError() const override { return 0; }
    void SetMaxMessageSize(size_t) override {}
    void SetAutoCloseOnError(bool) override {}
    coop::io::Descriptor& GetDescriptor() override { return descriptor; }
};
}

TEST(WsParser, ReasonOverloadDefaultsPreserveCodeOnlyAdapters)
{
    CodeOnlyConnection adapter;
    coop::ws::ConnectionBase& conn = adapter;
    EXPECT_FALSE(conn.Close(1000, "reason"));
    EXPECT_EQ(adapter.lastCode, 0);
    EXPECT_FALSE(conn.Close(1005, {}));
    EXPECT_EQ(adapter.lastCode, 0);
    EXPECT_TRUE(conn.Close(1001, {}));
    EXPECT_EQ(adapter.lastCode, 1001);
}

namespace
{
template<typename Connection>
struct SendInactivityTest : testing::Test {};
using SendConnections = testing::Types<Ws, Http>;
TYPED_TEST_SUITE(SendInactivityTest, SendConnections);

template<typename Connection>
bool SendPayload(Connection& connection, std::string const& payload)
{
    if constexpr (std::is_same_v<Connection, Ws>)
        return connection.SendBinary(payload.data(), payload.size());
    else
        return connection.SendRawBytes(payload.data(), payload.size());
}

TYPED_TEST(SendInactivityTest, PositiveWritesRefreshTheBudget)
{
    const std::string payload(40000, 'x');
    // Two 100 ms writes cross the 150 ms budget. The 8 KiB cap makes
    // the first write of a full-sized payload chunk a short completion.
    for (size_t limit : {std::numeric_limits<size_t>::max(), size_t{8192}})
    {
        SCOPED_TRACE(limit);
        SendClock clock;
        ASSERT_EQ(coop::time::MonotonicMicros(), 1000000);
        Script script;
        script.sendDelayUs = 100000;
        script.sendLimit = limit;
        Owned<TypeParam> connection(script, 32, 64, std::chrono::milliseconds(150));
        ASSERT_TRUE(SendPayload(*connection, payload));
        EXPECT_GE(script.sends, 3u);
        ASSERT_EQ(script.sendTimeouts.size(), script.sends);
        for (auto timeout : script.sendTimeouts) EXPECT_EQ(timeout, 150000);
        EXPECT_GT(simulatedNowUs.load() - 1000000, 150000);
        ASSERT_GE(script.sent.size(), payload.size());
        EXPECT_EQ(script.sent.substr(script.sent.size() - payload.size()), payload);
    }
}

TYPED_TEST(SendInactivityTest, AnIdleWriteExhaustsTheBudget)
{
    SendClock clock;
    ASSERT_EQ(coop::time::MonotonicMicros(), 1000000);
    Script script;
    script.sendDelayUs = 200000;
    Owned<TypeParam> connection(script, 32, 64, std::chrono::milliseconds(150));
    std::string payload(40000, 'x');
    EXPECT_FALSE(SendPayload(*connection, payload));
    EXPECT_TRUE(connection->SendError());
    EXPECT_TRUE(script.sent.empty());
    ASSERT_EQ(script.sendTimeouts.size(), 1u);
    EXPECT_EQ(script.sendTimeouts.front(), 150000);
    EXPECT_EQ(simulatedNowUs.load() - 1000000, 150000);
}

TEST(SendInactivityClockTest, NoProgressExpiresAtTheBudget)
{
    SendClock clock;
    coop::io::detail::SendProgress progress(nullptr, std::chrono::milliseconds(150));
    coop::time::Interval timeout;
    simulatedNowUs.fetch_add(149999);
    EXPECT_EQ(progress.Prepare(timeout), 0);
    EXPECT_EQ(timeout.count(), 1);
    simulatedNowUs.fetch_add(1);
    EXPECT_EQ(progress.Prepare(timeout), -ETIMEDOUT);
}

TEST(WsSimdTest, XorMask4AllAlignmentsOffsetsAndLengths)
{
    constexpr uint8_t kMask[4] = {0x37, 0xfa, 0x21, 0x3d};
    constexpr uint8_t kZeroMask[4] = {0x00, 0x00, 0x00, 0x00};

    alignas(64) uint8_t actualBuf[64 + 520 + 64];
    alignas(64) uint8_t expectedBuf[520];

    auto testLength = [&](size_t align, size_t maskOffset, size_t len)
    {
        std::memset(actualBuf, 0xCC, sizeof(actualBuf));
        uint8_t* span = actualBuf + 16 + align;
        for (size_t i = 0; i < len; ++i)
        {
            uint8_t const b = static_cast<uint8_t>((i * 131u + align * 17u + maskOffset) & 0xffu);
            span[i] = b;
            expectedBuf[i] = static_cast<uint8_t>(b ^ kMask[(maskOffset + i) & 3]);
        }

        size_t const nextOffset = coop::ws::detail::XorMask4(span, len, kMask, maskOffset);
        ASSERT_EQ(nextOffset, (maskOffset + len) & 3);
        ASSERT_EQ(std::memcmp(span, expectedBuf, len), 0);

        // Canary bytes around the unaligned span must never be clobbered.
        //
        ASSERT_EQ(span[-1], 0xCCu);
        ASSERT_EQ(span[len], 0xCCu);
    };

    for (size_t align = 0; align < 16; ++align)
    {
        for (size_t maskOffset = 0; maskOffset < 4; ++maskOffset)
        {
            for (size_t len = 0; len <= 257; ++len)
            {
                testLength(align, maskOffset, len);
            }
            for (size_t len : {size_t(511), size_t(512), size_t(513)})
            {
                testLength(align, maskOffset, len);
            }
        }
    }

    // Zero-mask fast path updates rolling phase without mutating payload bytes.
    //
    uint8_t sample[73];
    for (size_t i = 0; i < sizeof(sample); ++i) sample[i] = static_cast<uint8_t>(i ^ 0x5Au);
    uint8_t copy[73];
    std::memcpy(copy, sample, sizeof(sample));
    EXPECT_EQ(coop::ws::detail::XorMask4(sample, sizeof(sample), kZeroMask, 2), (2 + 73) & 3);
    EXPECT_EQ(std::memcmp(sample, copy, sizeof(sample)), 0);
}

TEST(WsSimdTest, XorMask4ArbitraryChunkSplitsMatchSinglePass)
{
    constexpr uint8_t kMask[4] = {0x9b, 0x4e, 0xc3, 0x71};
    std::vector<uint8_t> single(600);
    for (size_t i = 0; i < single.size(); ++i)
    {
        single[i] = static_cast<uint8_t>((i * 73u + 19u) & 0xffu);
    }
    std::vector<uint8_t> chunked = single;

    size_t const expectedEnd = coop::ws::detail::XorMask4(single.data(), single.size(), kMask, 1);

    constexpr size_t kChunks[] = {1, 2, 3, 5, 7, 13, 17, 31, 63, 64, 65, 129};
    size_t pos = 0;
    size_t phase = 1;
    size_t idx = 0;
    while (pos < chunked.size())
    {
        size_t const step = std::min(kChunks[idx % std::size(kChunks)], chunked.size() - pos);
        phase = coop::ws::detail::XorMask4(chunked.data() + pos, step, kMask, phase);
        pos += step;
        ++idx;
    }
    EXPECT_EQ(phase, expectedEnd);
    EXPECT_EQ(chunked, single);
}

TEST(WsParserTest, FragmentedMultiChunkMaskedFramesAcrossStrides)
{
    auto frameWithMask = [](Opcode opcode, bool fin, std::string_view data,
                            uint8_t const mask[4])
    {
        std::string result;
        result += static_cast<char>((fin ? 0x80 : 0) | static_cast<unsigned>(opcode));
        size_t const size = data.size();
        if (size <= 125)
        {
            result += static_cast<char>(0x80 | size);
        }
        else
        {
            result += static_cast<char>(0x80 | 126);
            result += static_cast<char>(size >> 8);
            result += static_cast<char>(size);
        }
        result.append(reinterpret_cast<char const*>(mask), 4);
        for (size_t i = 0; i < size; ++i)
        {
            result += static_cast<char>(static_cast<uint8_t>(data[i]) ^ mask[i & 3]);
        }
        return result;
    };

    std::string part1(193, '\0');
    std::string pingPayload(37, '\0');
    std::string part2(257, '\0');
    std::string part3(71, '\0');
    for (size_t i = 0; i < part1.size(); ++i) part1[i] = static_cast<char>('A' + (i % 26));
    for (size_t i = 0; i < pingPayload.size(); ++i) pingPayload[i] = static_cast<char>('0' + (i % 10));
    for (size_t i = 0; i < part2.size(); ++i) part2[i] = static_cast<char>(i & 0xff);
    for (size_t i = 0; i < part3.size(); ++i) part3[i] = static_cast<char>((i * 7) & 0xff);

    constexpr uint8_t m1[4] = {0xa1, 0xb2, 0xc3, 0xd4};
    constexpr uint8_t m2[4] = {0x55, 0xaa, 0x33, 0xcc};
    constexpr uint8_t m3[4] = {0x0f, 0xf0, 0x81, 0x18};
    constexpr uint8_t m4[4] = {0x7e, 0x2d, 0x99, 0x4b};

    std::string const wire = frameWithMask(Opcode::Binary, false, part1, m1)
                           + frameWithMask(Opcode::Ping, true, pingPayload, m2)
                           + frameWithMask(Opcode::Continuation, false, part2, m3)
                           + frameWithMask(Opcode::Continuation, true, part3, m4);
    std::string const expectedData = part1 + part2 + part3;

    for (size_t recvBuf : {size_t(16), size_t(33), size_t(128)})
    {
        for (size_t stride : {size_t(1), size_t(2), size_t(3), size_t(7), size_t(15),
                              size_t(16), size_t(17), size_t(63), size_t(64), size_t(65)})
        {
            SCOPED_TRACE(recvBuf * 1000 + stride);
            Script script{wire};
            script.stride = stride;
            Owned<Ws> ws(script, recvBuf);

            std::string gotData;
            std::string gotPing;
            bool sawFinData = false;
            while (auto* f = ws->NextFrame())
            {
                if (f->IsPing())
                {
                    gotPing.append(static_cast<char const*>(f->data), f->size);
                }
                else
                {
                    ASSERT_TRUE(f->IsBinary());
                    gotData.append(static_cast<char const*>(f->data), f->size);
                    if (f->fin && f->complete)
                    {
                        sawFinData = true;
                    }
                }
            }
            EXPECT_TRUE(sawFinData);
            EXPECT_EQ(gotPing, pingPayload);
            EXPECT_EQ(gotData, expectedData);
        }
    }
}

TEST(WsSimdTest, IsValidUtf8ExhaustivePairsBoundariesAndChunkCrossings)
{
    using coop::ws::detail::IsValidUtf8;
    using coop::ws::detail::IsValidUtf8Scalar;

    // 1. Every 1-byte sequence (short path and >= 16-byte SIMD path).
    //
    for (unsigned b = 0; b < 256; ++b)
    {
        char one = static_cast<char>(b);
        bool const expected = IsValidUtf8Scalar(&one, 1);
        ASSERT_EQ(IsValidUtf8(&one, 1), expected);

        std::string padded(32, 'a');
        padded[15] = one;
        ASSERT_EQ(IsValidUtf8(padded), IsValidUtf8Scalar(padded.data(), padded.size()));
    }

    // 2. Every 2-byte pair in [0..255] x [0..255] across both short (<16B) and SIMD (>=16B,
    //    straddling the 16-byte vector boundary at offset 15..16!) paths.
    //
    std::string simdBuf(32, 'x');
    for (unsigned b0 = 0; b0 < 256; ++b0)
    {
        for (unsigned b1 = 0; b1 < 256; ++b1)
        {
            char pair[2] = {static_cast<char>(b0), static_cast<char>(b1)};
            bool const expected = IsValidUtf8Scalar(pair, 2);
            ASSERT_EQ(IsValidUtf8(pair, 2), expected);

            simdBuf[15] = pair[0];
            simdBuf[16] = pair[1];
            ASSERT_EQ(IsValidUtf8(simdBuf), expected);
        }
    }

    // 3. RFC 3629 code-point boundaries, overlongs, surrogates, and > U+10FFFF placed at
    //    every offset 0..80 inside a 96-byte buffer (crossing 16B and 64B chunk edges) and
    //    right at EOF.
    //
    struct Case
    {
        std::string_view seq;
        bool valid;
    };

    constexpr Case kCases[] = {
        {std::string_view("\x00", 1), true},             // U+0000
        {"\x7f", true},                                  // U+007F
        {"\xc0\x80", false},                             // overlong NUL
        {"\xc1\xbf", false},                             // overlong 2-byte max
        {"\xc2\x80", true},                              // U+0080 min 2-byte
        {"\xdf\xbf", true},                              // U+07FF max 2-byte
        {"\xe0\x80\x80", false},                         // overlong 3-byte
        {"\xe0\x9f\xbf", false},                         // overlong 3-byte boundary
        {"\xe0\xa0\x80", true},                          // U+0800 min 3-byte
        {"\xed\x9f\xbf", true},                          // U+D7FF before surrogates
        {"\xed\xa0\x80", false},                         // U+D800 min surrogate
        {"\xed\xaf\xbf", false},                         // U+DBFF high surrogate
        {"\xed\xb0\x80", false},                         // U+DC00 low surrogate
        {"\xed\xbf\xbf", false},                         // U+DFFF max surrogate
        {"\xee\x80\x80", true},                          // U+E000 after surrogates
        {"\xef\xbf\xbf", true},                          // U+FFFF max 3-byte
        {"\xf0\x80\x80\x80", false},                     // overlong 4-byte
        {"\xf0\x8f\xbf\xbf", false},                     // overlong 4-byte boundary
        {"\xf0\x90\x80\x80", true},                      // U+10000 min 4-byte
        {"\xf4\x8f\xbf\xbf", true},                      // U+10FFFF max Unicode
        {"\xf4\x90\x80\x80", false},                     // U+110000 out of range
        {"\xf4\xbf\xbf\xbf", false},                     // 0xF4 high cont out of range
        {"\xf5\x80\x80\x80", false},                     // 0xF5 invalid lead
        {"\xff\xbf\xbf\xbf", false},                     // 0xFF invalid lead
        {"\xc2\xa2\x80", false},                         // 2-byte + extra cont
        {"\xe2\x82\xac\x80", false},                     // 3-byte + extra cont
        {"\xf0\x9f\x8c\x8d\x80", false},                 // 4-byte + extra cont
    };

    for (auto const& tc : kCases)
    {
        EXPECT_EQ(IsValidUtf8Scalar(tc.seq.data(), tc.seq.size()), tc.valid);
        EXPECT_EQ(IsValidUtf8(tc.seq), tc.valid);

        for (size_t offset = 0; offset <= 80; ++offset)
        {
            // Surrounded by ASCII (including 64-byte trailing ASCII fast-skip run!).
            //
            std::string surrounded(offset, 'a');
            surrounded.append(tc.seq);
            surrounded.append(72, 'z');
            ASSERT_EQ(IsValidUtf8(surrounded), tc.valid);

            // Placed right at EOF across all tail lengths 0..15.
            //
            std::string atEof(offset, 'a');
            atEof.append(tc.seq);
            ASSERT_EQ(IsValidUtf8(atEof), tc.valid);
        }

        // Every strict non-empty prefix of a multi-byte sequence is truncated and MUST fail
        // both at EOF and when followed by a 16-byte or 64-byte pure-ASCII run.
        //
        if (tc.valid && tc.seq.size() > 1)
        {
            for (size_t prefixLen = 1; prefixLen < tc.seq.size(); ++prefixLen)
            {
                std::string_view truncated = tc.seq.substr(0, prefixLen);
                for (size_t offset = 0; offset <= 70; ++offset)
                {
                    std::string eofTrunc(offset, 'a');
                    eofTrunc.append(truncated);
                    ASSERT_FALSE(IsValidUtf8(eofTrunc));

                    std::string asciiAfterTrunc(offset, 'a');
                    asciiAfterTrunc.append(truncated);
                    asciiAfterTrunc.append(70, 'b');
                    ASSERT_FALSE(IsValidUtf8(asciiAfterTrunc));
                }
            }
        }
    }

    // 4. End-to-end Close(code, reason) exercising >= 16-byte SIMD UTF-8 validation.
    //
    {
        Script okScript;
        Owned<Ws> okWs(okScript);
        std::string validReason = "graceful shutdown \xe2\x82\xac \xf0\x9f\x8c\x8d complete";
        EXPECT_TRUE(okWs->Close(1000, validReason));
        EXPECT_FALSE(okScript.sent.empty());

        Script badScript;
        Owned<Ws> badWs(badScript);
        std::string invalidReason(31, 'a');
        invalidReason.append("\xed\xa0\x80"); // surrogate crossing bytes 31..33
        EXPECT_FALSE(badWs->Close(1000, invalidReason));
        EXPECT_TRUE(badScript.sent.empty());
    }
}
} // namespace
