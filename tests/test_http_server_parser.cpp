#include <gtest/gtest.h>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <limits>
#include <new>
#include <stdexcept>
#include <span>
#include <string>
#include <vector>

#include "coop/http/connection.h"
#include "coop/http/detail/server_impl.hpp"
#include "coop/http/status.h"
#include "coop/perf/patch.h"
#include "coop/perf/sampler.h"
#include "coop/io/uring.h"

namespace
{
struct Script
{
    std::vector<std::string> packets;
    size_t packet = 0, offset = 0, reads = 0;
    int terminal = 0;
    int sendError = 0;
    int fileError = 0;
    size_t fileLimit = SIZE_MAX;
    std::vector<std::pair<off_t, size_t>> fileSends;
    std::string sent;
    const void* lastSendData = nullptr;
};
struct Transport
{
    static constexpr bool kSpliceable = false;
    Script* script;
    coop::io::Descriptor* descriptor;
    coop::io::Descriptor& Descriptor() { return *descriptor; }
    int Recv(void* data, size_t size, int, coop::time::Interval)
    {
        ++script->reads;
        if (script->reads > 100000) throw std::runtime_error("receive loop did not terminate");
        if (script->packet == script->packets.size()) return script->terminal;
        auto& packet = script->packets[script->packet];
        size_t count = std::min(size, packet.size() - script->offset);
        if (!count) throw std::runtime_error("zero-length receive");
        memcpy(data, packet.data() + script->offset, count);
        script->offset += count;
        if (script->offset == packet.size()) { ++script->packet; script->offset = 0; }
        return static_cast<int>(count);
    }
    int SendAll(const void* data, size_t size)
    {
        if (script->sendError) return script->sendError;
        script->lastSendData = data;
        script->sent.append(static_cast<const char*>(data), size);
        return static_cast<int>(size);
    }
    int SendfileAll(int, off_t offset, size_t count)
    {
        script->fileSends.emplace_back(offset, count);
        if (script->fileError) return script->fileError;
        EXPECT_LE(count, static_cast<size_t>(INT_MAX));
        return static_cast<int>(std::min(count, script->fileLimit));
    }
    int Send(const void* data, size_t size, coop::time::Interval)
    {
        return SendAll(data, size);
    }
    int Sendfile(int fd, off_t offset, size_t count, coop::time::Interval)
    {
        return SendfileAll(fd, offset, count);
    }
};
using Connection = coop::http::Connection<Transport>;
struct Parser
{
    // The real descriptor borrows a sentinel fd from an uninitialized ring. No operation
    // initializes or enters the kernel; all parser input/output uses the static transport.
    coop::io::Uring ring;
    coop::io::Descriptor descriptor{coop::io::borrowed, -1, &ring};
    Script script;
    Connection* conn;
    explicit Parser(std::vector<std::string> packets, size_t receive = 128,
                    coop::http::ServerParserOptions options = {}, coop::Cooperator* co = nullptr)
    : script{std::move(packets)}
    , conn(new (::operator new(sizeof(Connection) + Connection::ExtraBytes(receive, 64)))
        Connection(Transport{&script, &descriptor}, nullptr, co, receive, 64,
                   std::chrono::seconds(30), options))
    {}
    ~Parser() { conn->~Connection(); ::operator delete(conn); }
    std::string Body()
    {
        std::string result;
        while (auto chunk = conn->NextBody())
        {
            EXPECT_EQ(chunk.Error(), 0);
            result.append(static_cast<const char*>(chunk->data), chunk->size);
        }
        return result;
    }
};
std::vector<std::string> Bytes(const std::string& input)
{
    std::vector<std::string> packets;
    for (char c : input) packets.emplace_back(1, c);
    return packets;
}
const std::string next = "GET /next HTTP/1.1\r\nHost: example.test\r\n\r\n";

TEST(HttpServerParser, RejectsMissingAndDuplicateHostAtHeaderCompletion)
{
    for (const char* fields : {"", "Host: first.test\r\nHost: second.test\r\n"})
    {
        Parser parser({std::string("GET / HTTP/1.1\r\n") + fields + "\r\n"});
        EXPECT_FALSE(parser.conn->SkipBody());
        EXPECT_EQ(parser.conn->ParseError(), 400);
        EXPECT_FALSE(parser.conn->KeepAlive());
        Parser inspected({std::string("GET / HTTP/1.1\r\n") + fields + "\r\n"});
        EXPECT_EQ(inspected.conn->InspectRequestHead(), nullptr);
        EXPECT_EQ(inspected.conn->ParseError(), 400);
    }
}

TEST(HttpServerParser, HeaderOwsMatchesInspectionAcrossEverySplit)
{
    std::string spaces;
    for (size_t i = 0; i < 100; ++i) spaces += " \t";
    const std::vector<std::pair<std::string, std::string>> fields = {
        {"Host", "allowed.test"}, {"Origin", "https://allowed.test"},
        {"Empty", ""}, {"Interior", "one" + spaces + "two"},
        {"Content-Length", "5"}};
    std::string head = "POST /upload HTTP/1.1\r\n";
    for (const auto& [name, value] : fields)
        head += name + ": \t" + value + spaces + "\r\n";
    head += "Skipped: one" + spaces + "two" + spaces + "\r\n\r\n";
    for (bool inspect : {false, true})
    for (size_t split = 0; split < head.size(); ++split)
    {
        SCOPED_TRACE(inspect);
        SCOPED_TRACE(split);
        auto packets = split ? std::vector<std::string>{head.substr(0, split),
                                                        head.substr(split) + "hello" + next}
                             : Bytes(head + "hello" + next);
        Parser parser(std::move(packets), 32);
        if (inspect)
        {
            auto* snapshot = parser.conn->InspectRequestHead();
            ASSERT_NE(snapshot, nullptr);
            for (const auto& [name, value] : fields)
            {
                auto* field = snapshot->FindUniqueHeader(name);
                ASSERT_NE(field, nullptr);
                EXPECT_EQ(field->value, value);
            }
        }
        ASSERT_NE(parser.conn->GetRequestLine(), nullptr);
        for (const auto& [name, value] : fields)
        {
            ASSERT_STREQ(parser.conn->NextHeaderName(), name.c_str());
            std::string actual;
            bool complete = false;
            while (auto* part = parser.conn->ReadHeaderValue())
            {
                actual.append(static_cast<const char*>(part->data), part->size);
                if (part->complete) { complete = true; break; }
            }
            ASSERT_TRUE(complete);
            EXPECT_EQ(actual, value);
        }
        EXPECT_EQ(parser.Body(), "hello");
        ASSERT_TRUE(parser.conn->Reset());
        ASSERT_NE(parser.conn->GetRequestLine(), nullptr);
        EXPECT_EQ(parser.conn->GetRequestLine()->target, "/next");
        EXPECT_TRUE(parser.conn->SkipBody());
    }
}

TEST(HttpServerParser, HeaderOwsStillChargesWireBytesAndValidatesFraming)
{
    Parser invalid(Bytes("POST / HTTP/1.1\r\nHost: example.test\r\n"
                         "Content-Length: 1 \t2 \t\r\n\r\n"), 32);
    EXPECT_FALSE(invalid.conn->SkipBody());
    EXPECT_EQ(invalid.conn->ParseError(), 400);

    coop::http::ServerParserOptions options;
    options.maxHeaderBytes = 80;
    Parser oversized(Bytes("GET / HTTP/1.1\r\nHost: example.test" +
                            std::string(100, ' ') + "\r\n\r\n"), 32, options);
    EXPECT_FALSE(oversized.conn->SkipBody());
    EXPECT_EQ(oversized.conn->ParseError(), 431);

    for (const char* ending : {"", "\r", "\rX"})
    {
        Parser broken(Bytes("GET / HTTP/1.1\r\nHost: example.test" +
                             std::string(100, ' ') + ending), 32);
        ASSERT_STREQ(broken.conn->NextHeaderName(), "Host");
        bool complete = false;
        while (auto* part = broken.conn->ReadHeaderValue()) complete |= part->complete;
        EXPECT_FALSE(complete);
        EXPECT_NE(broken.conn->Error(), 0);
    }
}

TEST(HttpServerParser, InspectRequestHeadPreservesArgumentsHeadersBodyAndPipeline)
{
    const std::string head = "POST /upload?q=one&other=two HTTP/1.1\r\n"
                             "Host: allowed.test\r\nOrigin: https://allowed.test\r\n"
                             "X-Duplicate: first\r\nx-duplicate: second\r\n"
                             "Empty: \t \r\n"
                             "Content-Length: 5\r\n\r\n";
    for (size_t split = 1; split < head.size(); ++split)
    {
        SCOPED_TRACE(split);
        Parser parser({head.substr(0, split), head.substr(split) + "hello" + next}, 64);
        auto* inspected = parser.conn->InspectRequestHead();
        ASSERT_NE(inspected, nullptr);
        EXPECT_EQ(inspected->method, "POST");
        EXPECT_EQ(inspected->target, "/upload?q=one&other=two");
        ASSERT_NE(inspected->FindHeader("hOsT"), nullptr);
        EXPECT_EQ(inspected->FindHeader("HOST")->value, "allowed.test");
        ASSERT_NE(inspected->FindHeader("Origin"), nullptr);
        EXPECT_EQ(inspected->FindHeader("Origin")->value, "https://allowed.test");
        EXPECT_EQ(inspected->headers.size(), 6);
        EXPECT_EQ(inspected->headers[2].value, "first");
        EXPECT_EQ(inspected->headers[3].value, "second");
        ASSERT_NE(inspected->FindHeader("empty"), nullptr);
        EXPECT_TRUE(inspected->FindHeader("Empty")->value.empty());
        EXPECT_EQ(inspected->FindHeader("Absent"), nullptr);
        EXPECT_EQ(parser.conn->InspectRequestHead(), inspected);
        EXPECT_FALSE(parser.conn->SetParserOptions({}));
        ASSERT_NE(parser.conn->GetRequestLine(), nullptr);
        EXPECT_EQ(parser.conn->GetRequestLine()->target, inspected->target);
        ASSERT_STREQ(parser.conn->NextArgName(), "q");
        auto* argument = parser.conn->ReadArgValue();
        ASSERT_NE(argument, nullptr);
        EXPECT_EQ(std::string_view(static_cast<const char*>(argument->data), argument->size), "one");
        ASSERT_STREQ(parser.conn->NextArgName(), "other");
        parser.conn->SkipArgValue();
        ASSERT_STREQ(parser.conn->NextHeaderName(), "Host");
        auto* header = parser.conn->ReadHeaderValue();
        ASSERT_NE(header, nullptr);
        EXPECT_EQ(std::string_view(static_cast<const char*>(header->data), header->size), "allowed.test");
        EXPECT_EQ(parser.Body(), "hello");
        EXPECT_EQ(inspected->target, "/upload?q=one&other=two");
        EXPECT_EQ(inspected->FindHeader("origin")->value, "https://allowed.test");
        ASSERT_TRUE(parser.conn->Reset());
        auto* second = parser.conn->InspectRequestHead();
        ASSERT_NE(second, nullptr);
        EXPECT_EQ(second->target, "/next");
        EXPECT_TRUE(parser.conn->SkipBody());
    }
}

TEST(HttpServerParser, RequestHeadLookupDistinguishesDuplicatesAndReleasePreservesReplay)
{
    Parser parser({"POST /?q=one HTTP/1.1\r\nHost: allowed.test\r\n"
                   "Origin: first\r\nORIGIN: second\r\nContent-Length: 5\r\n\r\nhello" + next});
    auto* head = parser.conn->InspectRequestHead(1024 * 1024);
    ASSERT_NE(head, nullptr);
    EXPECT_EQ(head->CountHeaders("oRiGiN"), 2);
    EXPECT_EQ(head->FindHeader("origin")->value, "first");
    EXPECT_EQ(head->FindUniqueHeader("origin"), nullptr);
    EXPECT_EQ(head->CountHeaders("Absent"), 0);
    EXPECT_EQ(head->FindUniqueHeader("Absent"), nullptr);
    EXPECT_EQ(head->FindUniqueHeader("Host")->value, "allowed.test");
    parser.conn->ReleaseRequestHead();
    EXPECT_EQ(parser.conn->InspectRequestHead(), nullptr);
    EXPECT_EQ(parser.conn->GetRequestLine()->target, "/?q=one");
    EXPECT_STREQ(parser.conn->NextArgName(), "q");
    EXPECT_NE(parser.conn->ReadArgValue(), nullptr);
    EXPECT_EQ(parser.Body(), "hello");
    ASSERT_TRUE(parser.conn->Reset());
    ASSERT_NE(parser.conn->InspectRequestHead(), nullptr);
    EXPECT_EQ(parser.conn->GetRequestLine()->path, "/next");
}

TEST(HttpServerParser, InspectRequestHeadAfterRequestLineAndBeforeIteration)
{
    Parser parser(Bytes("GET /search?q=value HTTP/1.1\r\nHost: example.test\r\n\r\n"), 64);
    ASSERT_NE(parser.conn->GetRequestLine(), nullptr);
    ASSERT_NE(parser.conn->InspectRequestHead(), nullptr);
    EXPECT_EQ(parser.conn->GetRequestLine()->path, "/search");
    EXPECT_STREQ(parser.conn->NextArgName(), "q");
    EXPECT_NE(parser.conn->ReadArgValue(), nullptr);
    EXPECT_TRUE(parser.conn->SkipBody());
}

TEST(HttpServerParser, LateHeadInspectionDoesNotRewindConsumedArguments)
{
    Parser parser({"GET /search?q=value&other=two HTTP/1.1\r\nHost: example.test\r\n\r\n"});
    ASSERT_STREQ(parser.conn->NextArgName(), "q");
    EXPECT_EQ(parser.conn->InspectRequestHead(), nullptr);
    EXPECT_EQ(parser.conn->Error(), 0);
    auto* value = parser.conn->ReadArgValue();
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(std::string_view(static_cast<const char*>(value->data), value->size), "value");
    EXPECT_STREQ(parser.conn->NextArgName(), "other");
    EXPECT_TRUE(parser.conn->SkipBody());
}

TEST(HttpServerParser, InspectionPreservesClosePolicyUntilNormalHeaderConsumption)
{
    Parser parser({"GET / HTTP/1.1\r\nConnection: close\r\nHost: example.test\r\n\r\n"});
    ASSERT_NE(parser.conn->GetRequestLine(), nullptr);
    EXPECT_TRUE(parser.conn->KeepAlive());
    ASSERT_NE(parser.conn->InspectRequestHead(), nullptr);
    EXPECT_TRUE(parser.conn->KeepAlive());
    parser.conn->SkipHeaders();
    EXPECT_FALSE(parser.conn->KeepAlive());
    Parser forced({next});
    forced.conn->ForceClose();
    ASSERT_NE(forced.conn->InspectRequestHead(), nullptr);
    EXPECT_FALSE(forced.conn->KeepAlive());
}

TEST(HttpServerParser, InspectRequestHeadStreamsLargeFieldsAndEnforcesItsOwnCap)
{
    const std::string head = "GET / HTTP/1.1\r\nX-Large: " + std::string(4000, 'v') +
                             "\r\nHost: allowed.test\r\n\r\n";
    Parser parser(Bytes(head + next), 32);
    auto* inspected = parser.conn->InspectRequestHead(head.size());
    ASSERT_NE(inspected, nullptr);
    ASSERT_NE(inspected->FindHeader("x-large"), nullptr);
    EXPECT_EQ(inspected->FindHeader("x-large")->value.size(), 4000);
    EXPECT_TRUE(parser.conn->SkipBody());
    ASSERT_TRUE(parser.conn->Reset());
    EXPECT_EQ(parser.conn->GetRequestLine()->path, "/next");
    Parser limited(Bytes(head), 32);
    EXPECT_EQ(limited.conn->InspectRequestHead(head.size() - 1), nullptr);
    EXPECT_EQ(limited.conn->ParseError(), 431);
    EXPECT_NE(limited.script.sent.find("431"), std::string::npos);
}

TEST(HttpServerParser, InspectRequestHeadRejectsMalformedFramingBeforeBodyRead)
{
    for (const std::string fields : {"Content-Length: 1\r\nTransfer-Encoding: chunked\r\n",
                                    "Bad Name: value\r\n", "Content-Length: invalid\r\n"})
    {
        Parser parser({"POST / HTTP/1.1\r\nHost: example.test\r\n" + fields + "\r\n", "body-not-read"}, 128);
        EXPECT_EQ(parser.conn->InspectRequestHead(), nullptr);
        EXPECT_EQ(parser.conn->ParseError(), 400);
        EXPECT_EQ(parser.script.packet, 1);
        EXPECT_NE(parser.script.sent.find("400"), std::string::npos);
    }
}

TEST(HttpServerParser, RejectRequestClosesWithoutConsumingAndDoesNotAppendAnotherResponse)
{
    Parser parser({"POST / HTTP/1.1\r\nContent-Length: 100\r\nHost: example.test\r\n\r\n", "body-not-read"});
    ASSERT_NE(parser.conn->InspectRequestHead(), nullptr);
    ASSERT_TRUE(parser.conn->RejectRequest(403));
    EXPECT_TRUE(parser.conn->RequestRejected());
    EXPECT_FALSE(parser.conn->KeepAlive());
    EXPECT_FALSE(parser.conn->Complete());
    EXPECT_FALSE(parser.conn->Reset());
    EXPECT_EQ(parser.script.packet, 1);
    EXPECT_NE(parser.script.sent.find("403"), std::string::npos);
    const std::string sent = parser.script.sent;
    EXPECT_TRUE(parser.conn->RejectRequest(403));
    EXPECT_EQ(parser.script.sent, sent);
    Parser formatted({next});
    ASSERT_NE(formatted.conn->GetRequestLine(), nullptr);
    formatted.conn->ForceClose();
    ASSERT_TRUE(formatted.conn->BeginResponse(405));
    ASSERT_TRUE(formatted.conn->AppendHeader("Allow", "POST"));
    ASSERT_TRUE(formatted.conn->AppendHeader("Content-Length", size_t(0)));
    ASSERT_TRUE(formatted.conn->EndHeaders());
    const std::string response = formatted.script.sent;
    EXPECT_TRUE(formatted.conn->coop::http::ConnectionBase::RejectRequest(405, true));
    EXPECT_EQ(formatted.script.sent, response);
    EXPECT_TRUE(formatted.conn->RejectRequest(405, true));
    EXPECT_EQ(formatted.script.sent, response);
    Parser failed({next});
    ASSERT_NE(failed.conn->GetRequestLine(), nullptr);
    failed.script.sendError = -ETIMEDOUT;
    EXPECT_FALSE(failed.conn->RejectRequest(403));
    EXPECT_FALSE(failed.conn->RejectRequest(403));
    EXPECT_TRUE(failed.conn->SendError());
    EXPECT_TRUE(failed.script.sent.empty());
}

TEST(HttpServerParser, EmptyQueryAndChunkedBodyKeepImmutableHeadAndPipeline)
{
    const std::string head = "POST /target? HTTP/1.1\r\nHost: allowed.test\r\n"
                             "Transfer-Encoding: chunked\r\n\r\n";
    const std::string tail = "3\r\none\r\n2\r\n!!\r\n0\r\nX-Final: value\r\n\r\n" + next;
    for (size_t split = 1; split != head.size() + tail.size(); ++split)
    {
        SCOPED_TRACE(split);
        const std::string wire = head + tail;
        Parser parser({wire.substr(0, split), wire.substr(split)}, 32);
        const auto* inspected = parser.conn->InspectRequestHead();
        ASSERT_NE(inspected, nullptr);
        EXPECT_EQ(inspected->target, "/target?");
        EXPECT_TRUE(inspected->query.empty());
        EXPECT_EQ(parser.Body(), "one!!");
        EXPECT_TRUE(parser.conn->Complete());
        EXPECT_EQ(inspected->FindHeader("HOST")->value, "allowed.test");
        ASSERT_TRUE(parser.conn->Reset());
        const auto* second = parser.conn->InspectRequestHead();
        ASSERT_NE(second, nullptr);
        EXPECT_EQ(second->target, "/next");
        EXPECT_TRUE(parser.conn->SkipBody());
    }
}

TEST(HttpServerParser, CapExtremesAndCallerErrorPolicyStayTerminal)
{
    for (size_t cap : {size_t(0), std::numeric_limits<size_t>::max()})
    {
        Parser parser({next});
        EXPECT_EQ(parser.conn->InspectRequestHead(cap), nullptr);
        EXPECT_EQ(parser.conn->ParseError(), 431);
        EXPECT_FALSE(parser.conn->Reset());
        EXPECT_NE(parser.script.sent.find("431"), std::string::npos);
    }
    coop::http::ServerParserOptions options;
    options.errorResponse = coop::http::ParserErrorResponse::Caller;
    Parser parser({"POST / HTTP/1.1\r\nContent-Length: bad\r\nHost: example.test\r\n\r\n", "body"}, 64, options);
    EXPECT_EQ(parser.conn->InspectRequestHead(), nullptr);
    EXPECT_EQ(parser.conn->ParseError(), 400);
    EXPECT_NE(parser.script.sent.find("400"), std::string::npos);
    EXPECT_EQ(parser.script.packet, 1);
    EXPECT_EQ(parser.conn->GetParserOptions().errorResponse,
              coop::http::ParserErrorResponse::Caller);
}

TEST(HttpServerParser, FirstInspectionAfterHeaderPullDoesNotConsumeMore)
{
    Parser parser({"POST / HTTP/1.1\r\nHost: allowed.test\r\nContent-Length: 4\r\n\r\nbody"});
    ASSERT_STREQ(parser.conn->NextHeaderName(), "Host");
    EXPECT_EQ(parser.conn->InspectRequestHead(), nullptr);
    EXPECT_EQ(parser.conn->Error(), 0);
    auto* value = parser.conn->ReadHeaderValue();
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(std::string_view(static_cast<const char*>(value->data), value->size), "allowed.test");
    EXPECT_EQ(parser.Body(), "body");
    EXPECT_TRUE(parser.conn->Complete());
}

TEST(HttpServerParser, FixedLengthAtEveryTransportSplitPreservesPipeline)
{
    const std::string wire = "POST /upload HTTP/1.1\r\nContent-Length: 5\r\nHost: example.test\r\n\r\nhello" + next;
    for (size_t split = 1; split < wire.size(); ++split)
    {
        SCOPED_TRACE(split);
        Parser parser({wire.substr(0, split), wire.substr(split)});
        EXPECT_EQ(parser.Body(), "hello");
        EXPECT_TRUE(parser.conn->Complete());
        EXPECT_TRUE(parser.conn->NextBody().Complete());
        ASSERT_TRUE(parser.conn->Reset());
        ASSERT_NE(parser.conn->GetRequestLine(), nullptr);
        EXPECT_EQ(parser.conn->GetRequestLine()->path, "/next");
    }
}
TEST(HttpServerParser, ChunkedAtEverySplitPreservesBorrowedPayloadAndPipeline)
{
    const std::string wire = "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\nHost: example.test\r\n\r\n"
                             "3;key=\"a\\\"b\"\r\nabc\r\n2\r\nde\r\n0\r\nX-End: yes\r\n\r\n" + next;
    for (size_t split = 1; split < wire.size(); ++split)
    {
        SCOPED_TRACE(split);
        Parser parser({wire.substr(0, split), wire.substr(split)}, 64);
        EXPECT_EQ(parser.Body(), "abcde");
        EXPECT_TRUE(parser.conn->Complete());
        ASSERT_TRUE(parser.conn->Reset());
        ASSERT_NE(parser.conn->GetRequestLine(), nullptr);
        EXPECT_EQ(parser.conn->GetRequestLine()->path, "/next");
    }
    Parser parser(Bytes(wire), 32);
    EXPECT_EQ(parser.Body(), "abcde");
    EXPECT_TRUE(parser.conn->Complete());
}
TEST(HttpServerParser, BodySpanIsReturnedBeforeReadingItsChunkDelimiter)
{
    Parser parser({"POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\nHost: example.test\r\n\r\n3\r\nabc",
                   "\r\n0\r\n\r\n"});
    auto result = parser.conn->NextBody();
    ASSERT_TRUE(result);
    EXPECT_EQ(std::string_view(static_cast<const char*>(result->data), result->size), "abc");
    EXPECT_EQ(parser.script.reads, 1);
    EXPECT_FALSE(parser.conn->Complete());
    EXPECT_TRUE(parser.conn->NextBody().Complete());
}
TEST(HttpServerParser, EveryTruncatedRequestFailsAndCannotReset)
{
    const std::string wire = "POST / HTTP/1.1\r\nContent-Length: 3\r\nHost: example.test\r\n\r\nabc";
    for (size_t length = 1; length < wire.size(); ++length)
    {
        SCOPED_TRACE(length);
        Parser parser({wire.substr(0, length)});
        parser.Body();
        EXPECT_EQ(parser.conn->Error(), -ECONNRESET);
        EXPECT_FALSE(parser.conn->Complete());
        EXPECT_FALSE(parser.conn->Reusable());
        EXPECT_FALSE(parser.conn->SkipBody());
        EXPECT_FALSE(parser.conn->Reset());
        size_t reads = parser.script.reads;
        EXPECT_FALSE(parser.conn->NextBody());
        EXPECT_EQ(parser.script.reads, reads);
    }
}
TEST(HttpServerParser, EveryTruncatedChunkAndTrailerFails)
{
    const std::string head = "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\nHost: example.test\r\n\r\n";
    const std::string body = "3\r\nabc\r\n0\r\nTrailer: value\r\n\r\n";
    for (size_t length = 0; length < body.size(); ++length)
    {
        SCOPED_TRACE(length);
        Parser parser({head + body.substr(0, length)});
        parser.Body();
        EXPECT_EQ(parser.conn->Error(), -ECONNRESET);
        EXPECT_FALSE(parser.conn->Complete());
        EXPECT_FALSE(parser.conn->Reset());
    }
}
TEST(HttpServerParser, TransportErrorRemainsDistinctFromTruncation)
{
    Parser parser({"POST / HTTP/1.1\r\nContent-Length: 3\r\nHost: example.test\r\n\r\na"});
    parser.script.terminal = -ETIMEDOUT;
    EXPECT_EQ(parser.Body(), "a");
    EXPECT_EQ(parser.conn->NextBody().Error(), -ETIMEDOUT);
    EXPECT_FALSE(parser.conn->KeepAlive());
    EXPECT_FALSE(parser.conn->Reset());
}
TEST(HttpServerParser, ContentLengthOverflowAndAmbiguityRejected)
{
    for (const std::string value : {"9223372036854775808", "9999999999999999999", "-1", "1a", "1,2", "1 2", "1,"})
    {
        SCOPED_TRACE(value);
        Parser parser(Bytes("POST / HTTP/1.1\r\nContent-Length: " + value + "\r\n\r\n"));
        parser.Body();
        EXPECT_NE(parser.conn->Error(), 0);
        EXPECT_EQ(parser.conn->ParseError(), 400);
        EXPECT_NE(parser.script.sent.find("400"), std::string::npos);
        EXPECT_FALSE(parser.conn->Reset());
    }
    Parser maximum({"POST / HTTP/1.1\r\nContent-Length: 9223372036854775807\r\nHost: example.test\r\n\r\n"});
    EXPECT_EQ(maximum.conn->ContentLength(), INT64_MAX);
    EXPECT_EQ(maximum.conn->Error(), 0);
}
TEST(HttpServerParser, RepeatedAndCommaJoinedLengthsMustAgree)
{
    Parser parser(Bytes("POST / HTTP/1.1\r\nContent-Length: 03, 3\r\nContent-Length: 3\r\nHost: example.test\r\n\r\nabc"));
    EXPECT_EQ(parser.Body(), "abc");
    EXPECT_TRUE(parser.conn->Reusable());
    Parser conflict({"POST / HTTP/1.1\r\nContent-Length: 3\r\nTransfer-Encoding: chunked\r\nHost: example.test\r\n\r\n"});
    conflict.Body();
    EXPECT_EQ(conflict.conn->ParseError(), 400);
}
TEST(HttpServerParser, ConnectionTokensStreamWithoutFixedScratchLimit)
{
    Parser parser(Bytes("GET / HTTP/1.1\r\nHost: example.test\r\nConnection: " + std::string(600, 'x') + ", ClOsE\r\n\r\n"), 32);
    EXPECT_TRUE(parser.conn->SkipBody());
    EXPECT_FALSE(parser.conn->KeepAlive());
    EXPECT_FALSE(parser.conn->Reset());
    Parser ten({"GET / HTTP/1.0\r\nConnection: keep-alive\r\n\r\n"});
    EXPECT_TRUE(ten.conn->SkipBody());
    EXPECT_TRUE(ten.conn->Reusable());
    Parser tenClose({"GET / HTTP/1.0\r\n\r\n"});
    EXPECT_TRUE(tenClose.conn->SkipBody());
    EXPECT_FALSE(tenClose.conn->Reusable());
}
TEST(HttpServerParser, Http10ResponseVersionSurvivesBufferMovement)
{
    Parser parser(Bytes("GET / HTTP/1.0\r\nConnection: keep-alive\r\nX: " +
                        std::string(100, 'x') + "\r\n\r\n"), 32);
    ASSERT_TRUE(parser.conn->SkipBody());
    EXPECT_EQ(parser.conn->GetRequestVersion(), "HTTP/1.0");
    ASSERT_TRUE(parser.conn->BeginResponse(299, "Custom"));
    ASSERT_TRUE(parser.conn->AppendHeader("Content-Length", size_t(0)));
    ASSERT_TRUE(parser.conn->EndHeaders());
    EXPECT_EQ(parser.script.sent,
              "HTTP/1.0 299 Custom\r\nContent-Length: 0\r\nConnection: keep-alive\r\n\r\n");
}
TEST(HttpServerParser, TransferCodingListsAreOpaqueUntilFinalChunked)
{
    Parser parser(Bytes("POST / HTTP/1.1\r\nTransfer-Encoding: gzip; p=\"opaque\", chunked\r\nHost: example.test\r\n\r\n1\r\nx\r\n0\r\n\r\n"));
    EXPECT_EQ(parser.Body(), "x");
    EXPECT_TRUE(parser.conn->Complete());
    for (const std::string value : {"gzip", "chunked, gzip", "chunked, chunked", "chunked; x=y"})
    {
        Parser bad({"POST / HTTP/1.1\r\nTransfer-Encoding: " + value + "\r\n\r\n"});
        bad.Body();
        EXPECT_EQ(bad.conn->ParseError(), 400);
    }
}
TEST(HttpServerParser, LimitsAreExplicitAndPersistAcrossReset)
{
    coop::http::ServerParserOptions options;
    options.maxHeaderCount = 1;
    Parser parser({next + "GET / HTTP/1.1\r\nX: y\r\nHost: example.test\r\n\r\n"}, 128, options);
    EXPECT_TRUE(parser.conn->SkipBody());
    ASSERT_TRUE(parser.conn->Reset());
    EXPECT_FALSE(parser.conn->SkipBody());
    EXPECT_EQ(parser.conn->ParseError(), 431);
    options.maxHeaderCount = SIZE_MAX;
    options.maxHeaderBytes = SIZE_MAX;
    options.maxChunkSize = SIZE_MAX;
    std::string many = "GET / HTTP/1.1\r\nHost: example.test\r\n";
    for (int i = 0; i < 150; ++i) many += "X: " + std::string(100, 'a') + "\r\n";
    Parser unlimited({many + "\r\n"}, 64, options);
    EXPECT_TRUE(unlimited.conn->SkipBody());
    EXPECT_FALSE(unlimited.conn->SetParserOptions({}));
}
TEST(HttpServerParser, ChunkAndTrailerBudgetsAreEnforced)
{
    coop::http::ServerParserOptions options;
    options.maxChunkSize = 2;
    Parser chunk({"POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\nHost: example.test\r\n\r\n3\r\nabc\r\n0\r\n\r\n"}, 128, options);
    EXPECT_FALSE(chunk.conn->SkipBody());
    EXPECT_EQ(chunk.conn->ParseError(), 413);
    options.maxHeaderCount = 2;
    Parser trailer({"POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\nHost: example.test\r\n\r\n0\r\nX: y\r\n\r\n"}, 128, options);
    EXPECT_FALSE(trailer.conn->SkipBody());
    EXPECT_EQ(trailer.conn->ParseError(), 431);
}
TEST(HttpServerParser, LongExtensionsAndTrailersStreamThroughSmallBuffer)
{
    Parser parser({"POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\nHost: example.test\r\n\r\n1;a=" + std::string(300, 'x') +
                   "\r\nz\r\n0\r\nLong: " + std::string(300, 'v') + "\r\n\r\n"}, 32);
    EXPECT_EQ(parser.Body(), "z");
    EXPECT_TRUE(parser.conn->Complete());
}
TEST(HttpServerParser, CallerOwnsErrorResponseButCannotResumeParsing)
{
    coop::http::ServerParserOptions options;
    options.errorResponse = coop::http::ParserErrorResponse::Caller;
    Parser parser({"POST / HTTP/1.1\r\nContent-Length: nope\r\nHost: example.test\r\n\r\n"}, 128, options);
    EXPECT_FALSE(parser.conn->SkipBody());
    EXPECT_TRUE(parser.script.sent.empty());
    EXPECT_EQ(parser.conn->ParseError(), 400);
    EXPECT_TRUE(parser.conn->Send(422, "text/plain", "custom", 6));
    EXPECT_NE(parser.script.sent.find("422"), std::string::npos);
    EXPECT_FALSE(parser.conn->Reset());
    EXPECT_EQ(parser.conn->NextBody().Error(), -EPROTO);
}
TEST(HttpServerParser, ResetNeverDrainsIncompleteRequest)
{
    Parser parser({"POST / HTTP/1.1\r\nContent-Length: 3\r\nHost: example.test\r\n\r\n", "abc"});
    EXPECT_EQ(parser.conn->ContentLength(), 3);
    size_t reads = parser.script.reads;
    EXPECT_FALSE(parser.conn->Reset());
    EXPECT_EQ(parser.script.reads, reads);
    EXPECT_TRUE(parser.conn->SkipBody());
    EXPECT_TRUE(parser.conn->Reset());
}
TEST(HttpServerParser, SendFailureIsStickyAndPreventsReuse)
{
    Parser parser({next});
    EXPECT_TRUE(parser.conn->SkipBody());
    parser.script.sendError = -EPIPE;
    EXPECT_FALSE(parser.conn->Send(200, "text/plain", "ok", 2));
    EXPECT_EQ(parser.conn->Error(), -EPIPE);
    EXPECT_FALSE(parser.conn->Send(200, "text/plain", "again", 5));
    EXPECT_FALSE(parser.conn->Reusable());
}
TEST(HttpServerParser, MalformedRequestLineAndHeaderGrammarFail)
{
    for (const std::string wire : {"BOGUS\r\n\r\n", "BOGUS\r\nX: hello world\r\n\r\n", "GET / HTTP/9.1\r\n\r\n", "GET / HTTP/1.1\r\nBad Name: v\r\nHost: example.test\r\n\r\n",
                                  "GET / HTTP/1.1\r\nX: value\nwrong\r\nHost: example.test\r\n\r\n"})
    {
        Parser parser({wire});
        EXPECT_FALSE(parser.conn->SkipBody());
        EXPECT_EQ(parser.conn->ParseError(), 400);
    }
}
TEST(HttpServerParser, FileSendSplitsCountsAndRejectsInvalidRangesBeforeFlush)
{
    Parser parser({next});
    EXPECT_TRUE(parser.conn->Sendfile(123, 0, 0));
    EXPECT_TRUE(parser.script.fileSends.empty());
    const size_t count = static_cast<size_t>(INT_MAX) + 4;
    ASSERT_TRUE(parser.conn->Sendfile(123, 5, count));
    constexpr size_t maxWrite = 16384;
    const size_t calls = (count + maxWrite - 1) / maxWrite;
    ASSERT_EQ(parser.script.fileSends.size(), calls);
    EXPECT_EQ(parser.script.fileSends.front(), std::make_pair(off_t(5), maxWrite));
    EXPECT_EQ(parser.script.fileSends.back(),
              std::make_pair(off_t(5 + (calls - 1) * maxWrite), count % maxWrite));
    Parser bad({next});
    ASSERT_TRUE(bad.conn->BeginResponse(200));
    EXPECT_FALSE(bad.conn->Sendfile(123, std::numeric_limits<off_t>::max(), 1));
    EXPECT_EQ(bad.conn->Error(), -EOVERFLOW);
    EXPECT_EQ(bad.conn->ParseError(), 0);
    EXPECT_TRUE(bad.script.sent.empty());
    EXPECT_TRUE(bad.script.fileSends.empty());
    Parser failed({next});
    failed.script.fileError = -ENOSPC;
    EXPECT_FALSE(failed.conn->Sendfile(123, 0, 10));
    EXPECT_EQ(failed.conn->Error(), -ENOSPC);
    EXPECT_TRUE(failed.conn->SendError());
    EXPECT_EQ(failed.conn->ParseError(), 0);
}
TEST(HttpServerParser, QueryFlagDoesNotTurnHttpVersionIntoAnotherArgument)
{
    Parser parser({"GET /?value=x&flag HTTP/1.1\r\nX: y\r\nHost: example.test\r\n\r\n"});
    ASSERT_STREQ(parser.conn->NextArgName(), "value");
    auto* value = parser.conn->ReadArgValue();
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(std::string_view(static_cast<const char*>(value->data), value->size), "x");
    ASSERT_STREQ(parser.conn->NextArgName(), "flag");
    EXPECT_EQ(parser.conn->NextArgName(), nullptr);
    ASSERT_STREQ(parser.conn->NextHeaderName(), "X");
    EXPECT_TRUE(parser.conn->SkipBody());
}
TEST(HttpServerParser, HeaderByteLimitCountsWireFieldsExactly)
{
    coop::http::ServerParserOptions options;
    options.maxHeaderBytes = 26; // X: y\r\n and Host: example.test\r\n
    Parser fits(Bytes("GET / HTTP/1.1\r\nX: y\r\nHost: example.test\r\n\r\n"), 32, options);
    EXPECT_TRUE(fits.conn->SkipBody());
    options.maxHeaderBytes = 25;
    Parser fails(Bytes("GET / HTTP/1.1\r\nX: y\r\nHost: example.test\r\n\r\n"), 32, options);
    EXPECT_FALSE(fails.conn->SkipBody());
    EXPECT_EQ(fails.conn->ParseError(), 431);
}

TEST(HttpServerParser, EmptyTransferEncodingFailsWithoutConsumingPipeline)
{
    for (const std::string value : {"", " \t ", ", ,\t,"})
    {
        for (int contentLength = 0; contentLength != 3; ++contentLength)
        {
            const std::string length = "Content-Length: 0\r\n";
            const std::string wire = "POST / HTTP/1.1\r\nHost: example.test\r\n" +
                (contentLength == 1 ? length : "") + "Transfer-Encoding:" + value + "\r\n" +
                (contentLength == 2 ? length : "") + "\r\n" + next;
            SCOPED_TRACE(wire);
            for (auto response : {coop::http::ParserErrorResponse::Automatic,
                                  coop::http::ParserErrorResponse::Caller})
            {
                coop::http::ServerParserOptions options;
                options.errorResponse = response;
                // Exercise whole input, byte fragments, and every two-packet boundary.
                for (size_t split = 0; split <= wire.size(); ++split)
                {
                    SCOPED_TRACE(split);
                    auto packets = split == 0 ? Bytes(wire) :
                        split == wire.size() ? std::vector<std::string>{wire} :
                        std::vector<std::string>{wire.substr(0, split), wire.substr(split)};
                    Parser parser(std::move(packets), 64, options);
                    EXPECT_FALSE(parser.conn->SkipBody());
                    EXPECT_EQ(parser.conn->Error(), -EPROTO);
                    EXPECT_EQ(parser.conn->ParseError(), 400);
                    EXPECT_FALSE(parser.conn->Complete());
                    EXPECT_FALSE(parser.conn->Reusable());
                    EXPECT_FALSE(parser.conn->KeepAlive());
                    const size_t reads = parser.script.reads;
                    const std::string sent = parser.script.sent;
                    EXPECT_FALSE(parser.conn->Reset());
                    EXPECT_FALSE(parser.conn->SkipBody());
                    EXPECT_EQ(parser.conn->NextBody().Error(), -EPROTO);
                    EXPECT_EQ(parser.script.reads, reads);
                    EXPECT_EQ(parser.script.sent, sent);
                    if (response == coop::http::ParserErrorResponse::Automatic)
                        EXPECT_NE(sent.find("400"), std::string::npos);
                    else
                        EXPECT_TRUE(sent.empty());
                }
            }
        }
    }
}
TEST(HttpServerParser, EmptyListMembersPreserveValidTransferCodingsAndReset)
{
    for (const std::string fields : {
        "Transfer-Encoding: , gzip; p=\"opaque\", , chunked, \r\n",
        "Transfer-Encoding: , \r\nTransfer-Encoding: chunked\r\n",
        "Transfer-Encoding: chunked\r\nTransfer-Encoding: , \r\n"})
    {
        SCOPED_TRACE(fields);
        const std::string wire = "POST / HTTP/1.1\r\nHost: example.test\r\n" + fields + "\r\n1\r\nx\r\n0\r\n\r\n" +
            "POST /next HTTP/1.1\r\nContent-Length: 1\r\nHost: example.test\r\n\r\ny";
        for (auto packets : {std::vector<std::string>{wire}, Bytes(wire)})
        {
            Parser parser(std::move(packets), 64);
            EXPECT_EQ(parser.Body(), "x");
            ASSERT_TRUE(parser.conn->Reusable());
            ASSERT_TRUE(parser.conn->Reset());
            EXPECT_EQ(parser.Body(), "y");
            EXPECT_TRUE(parser.conn->Reusable());
        }
    }
}

TEST(HttpServerParser, ContentLengthQueriesPreserveAbsentZeroAndChunkedFraming)
{
    for (const std::string fields : {"", "Content-Length: 0\r\n",
                                     "Transfer-Encoding: chunked\r\n"})
    {
        SCOPED_TRACE(fields);
        const bool chunked = fields.find("chunked") != std::string::npos;
        const int64_t expected = fields == "Content-Length: 0\r\n" ? 0 : -1;
        const std::string body = chunked ? "1\r\nx\r\n0\r\n\r\n" : "";
        const std::string wire = "POST / HTTP/1.1\r\nHost: example.test\r\n" + fields + "\r\n" + body + next;
        for (size_t split = 1; split < wire.size(); ++split)
        {
            SCOPED_TRACE(split);
            Parser parser({wire.substr(0, split), wire.substr(split)});
            EXPECT_EQ(parser.conn->ContentLength(), expected);
            const size_t reads = parser.script.reads;
            EXPECT_EQ(parser.conn->ContentLength(), expected);
            EXPECT_EQ(parser.script.reads, reads);
            EXPECT_EQ(parser.conn->Error(), 0);
            EXPECT_EQ(parser.Body(), chunked ? "x" : "");
            ASSERT_TRUE(parser.conn->Reset());
            EXPECT_EQ(parser.conn->ContentLength(), -1);
            EXPECT_TRUE(parser.conn->Complete());
        }
    }
}

TEST(HttpServerParser, ContentLengthQueryValidatesAllHeadersAfterPartialIteration)
{
    for (const std::string later : {"Content-Length: 1\r\n", "Content-Length: nope\r\n",
                                    "Transfer-Encoding: chunked\r\n"})
    {
        const std::string wire = "POST / HTTP/1.1\r\nContent-Length: 0\r\n" + later + "\r\n";
        for (size_t split = 1; split < wire.size(); ++split)
        {
            SCOPED_TRACE(later);
            SCOPED_TRACE(split);
            Parser parser({wire.substr(0, split), wire.substr(split), next});
            ASSERT_STREQ(parser.conn->NextHeaderName(), "Content-Length");
            parser.conn->SkipHeaderValue();
            EXPECT_EQ(parser.conn->ContentLength(), -1);
            EXPECT_EQ(parser.conn->ParseError(), 400);
            EXPECT_LT(parser.conn->Error(), 0);
            EXPECT_FALSE(parser.conn->Complete());
            EXPECT_FALSE(parser.conn->Reusable());
            const size_t reads = parser.script.reads;
            EXPECT_EQ(parser.conn->ContentLength(), -1);
            EXPECT_FALSE(parser.conn->Reset());
            EXPECT_EQ(parser.script.reads, reads);
        }
    }
}

}

TEST(HttpServerParser, FileSendAdvancesByPartialProgress)
{
    Parser parser({next});
    parser.script.fileLimit = 7;
    ASSERT_TRUE(parser.conn->Sendfile(123, 5, 100));
    ASSERT_EQ(parser.script.fileSends.size(), 15u);
    EXPECT_EQ(parser.script.fileSends[1].first, 12);
    EXPECT_EQ(parser.script.fileSends.back(), std::make_pair(off_t(103), size_t(2)));
}

TEST(HttpServerParser, StatusDispatchRejectsBodyBeforeSamplerResponse)
{
    Parser parser({"GET /api/sampler HTTP/1.1\r\nTransfer-Encoding: chunked\r\nHost: example.test\r\n\r\n",
                   "invalid chunk\r\n"});
    ASSERT_NE(parser.conn->GetRequestLine(), nullptr);
    EXPECT_TRUE(coop::http::StatusDispatch(*parser.conn, "/api/sampler"));
    EXPECT_NE(parser.script.sent.find("400 Bad Request\r\n"), std::string::npos);
    EXPECT_EQ(parser.script.sent.find("200 OK\r\n"), std::string::npos);
    EXPECT_NE(parser.script.sent.find("Connection: close\r\n"), std::string::npos);
    EXPECT_EQ(parser.script.reads, 1);
    EXPECT_FALSE(parser.conn->KeepAlive());
    EXPECT_FALSE(parser.conn->Reset());
}

TEST(HttpServerParser, NoBodyGuardPrecedesHandlerAndNeverReadsBody)
{
    for (const char* framing : {"Content-Length: 1\r\n", "Transfer-Encoding: chunked\r\n",
                                "Transfer-Encoding: gzip, chunked\r\n"})
    {
        for (auto policy : {coop::http::ParserErrorResponse::Automatic,
                            coop::http::ParserErrorResponse::Caller})
        {
            SCOPED_TRACE(framing);
            coop::http::ServerParserOptions options;
            options.errorResponse = policy;
            std::string head = "GET /no-body HTTP/1.1\r\nHost: example.test\r\n" + std::string(framing) + "\r\n";
            Parser parser({head, "invalid chunk\r\n"}, 128, options);
            bool handlerRan = false;
            auto dispatch = [&]
            {
                if (!parser.conn->RequireNoBody()) return;
                handlerRan = true;
                parser.conn->Send(200, "text/plain", "ok");
            };
            dispatch();
            EXPECT_FALSE(handlerRan);
            EXPECT_EQ(parser.script.reads, 1);
            EXPECT_EQ(parser.conn->ParseError(), 400);
            EXPECT_EQ(parser.conn->Error(), -EPROTO);
            EXPECT_FALSE(parser.conn->KeepAlive());
            EXPECT_FALSE(parser.conn->SkipBody());
            EXPECT_FALSE(parser.conn->Reset());
            EXPECT_NE(parser.script.sent.find("400 Bad Request\r\n"), std::string::npos);
            EXPECT_NE(parser.script.sent.find("Connection: close\r\n"), std::string::npos);
            std::string response = parser.script.sent;
            EXPECT_FALSE(parser.conn->RequireNoBody());
            EXPECT_FALSE(parser.conn->Send(200, "text/plain", "late"));
            EXPECT_EQ(parser.script.sent, response);
        }
    }
}

TEST(HttpServerParser, NoBodyGuardAcceptsAbsentAndZeroLengthAndPreservesPipeline)
{
    for (const char* framing : {"", "Content-Length: 0\r\n"})
    {
        std::string request = "GET /no-body HTTP/1.1\r\nHost: example.test\r\n" + std::string(framing) + "\r\n";
        for (size_t split = 1; split < request.size(); ++split)
        {
            SCOPED_TRACE(split);
            Parser parser({request.substr(0, split), request.substr(split) + next});
            EXPECT_TRUE(parser.conn->RequireNoBody());
            EXPECT_TRUE(parser.conn->Complete());
            EXPECT_TRUE(parser.conn->KeepAlive());
            EXPECT_TRUE(parser.script.sent.empty());
            ASSERT_TRUE(parser.conn->Reset());
            ASSERT_NE(parser.conn->GetRequestLine(), nullptr);
            EXPECT_EQ(parser.conn->GetRequestLine()->path, "/next");
        }
    }
}

TEST(HttpServerParser, AllNoBodyStatusRoutesRejectFramingBeforeTheirHandler)
{
    for (const char* path : {"/api/status", "/api/perf", "/api/perf/enable",
            "/api/perf/disable", "/api/sampler", "/api/sampler/start", "/api/sampler/stop",
            "/api/sampler/samples", "/api/sampler/folded", "/api/health", "/api/cooperators",
            "/api/cooperators/perf", "/api/epoch", "/api/epoch/all", "/api/contexts/stacks",
            "/api/contexts/dump"})
    {
        SCOPED_TRACE(path);
        const bool mutates = std::string_view(path) == "/api/perf/enable" ||
            std::string_view(path) == "/api/perf/disable" ||
            std::string_view(path) == "/api/sampler/start" ||
            std::string_view(path) == "/api/sampler/stop";
        Parser parser({std::string(mutates ? "POST " : "GET ") + path +
                       "?families=io&hz=17&stacks=1 HTTP/1.1\r\nContent-Length: 1\r\n\r\n",
                       "x"});
        ASSERT_NE(parser.conn->GetRequestLine(), nullptr);
        EXPECT_TRUE(coop::http::StatusDispatch(*parser.conn, path));
        EXPECT_NE(parser.script.sent.find("400 Bad Request\r\n"), std::string::npos);
        EXPECT_EQ(parser.script.sent.find("200 OK\r\n"), std::string::npos);
        EXPECT_EQ(parser.script.reads, 1);
    }
}

TEST(HttpServerParser, StatusQueryOptionsSurviveNoBodyValidation)
{
    auto original = coop::perf::EnabledFamilies();
    coop::perf::SetFamilies({});
    Parser enable({"POST /api/perf/enable?families=io HTTP/1.1\r\nHost: example.test\r\n\r\n"});
    ASSERT_NE(enable.conn->GetRequestLine(), nullptr);
    EXPECT_TRUE(coop::http::StatusDispatch(*enable.conn, "/api/perf/enable"));
    EXPECT_NE(enable.script.sent.find("200 OK\r\n"), std::string::npos);
#if COOP_PERF_MODE == 2
    EXPECT_EQ(coop::perf::EnabledFamilies(), coop::perf::Family::IO);
#endif
    Parser disable({"POST /api/perf/disable?families=io HTTP/1.1\r\nHost: example.test\r\n\r\n"});
    ASSERT_NE(disable.conn->GetRequestLine(), nullptr);
    EXPECT_TRUE(coop::http::StatusDispatch(*disable.conn, "/api/perf/disable"));
    EXPECT_NE(disable.script.sent.find("200 OK\r\n"), std::string::npos);
#if COOP_PERF_MODE == 2
    EXPECT_EQ(coop::perf::EnabledFamilies(), coop::perf::Family{});
#endif
    coop::perf::SetFamilies(original);
}

TEST(HttpServerParser, SymbolizeStatusRouteRetainsItsRequestBody)
{
    Parser parser({"POST /api/sampler/symbolize HTTP/1.1\r\nContent-Length: 3\r\nHost: example.test\r\n\r\n0x0"});
    ASSERT_NE(parser.conn->GetRequestLine(), nullptr);
    EXPECT_TRUE(coop::http::StatusDispatch(*parser.conn, "/api/sampler/symbolize"));
    EXPECT_NE(parser.script.sent.find("200 OK\r\n"), std::string::npos);
    EXPECT_TRUE(parser.conn->Complete());
}

TEST(HttpServerParser, NoBodyGuardOwnsNewHeaderFailuresAndRestoresCallerPolicy)
{
    for (const char* framing : {"Transfer-Encoding:\r\n", "Transfer-Encoding: gzip\r\n",
            "Transfer-Encoding: chunked;invalid\r\n", "Transfer-Encoding: chunked, gzip\r\n",
            "Content-Length: invalid\r\n"})
    {
        SCOPED_TRACE(framing);
        coop::http::ServerParserOptions options;
        options.errorResponse = coop::http::ParserErrorResponse::Caller;
        Parser parser({"GET /no-body HTTP/1.1\r\nHost: example.test\r\n" + std::string(framing) + "\r\n",
                       "invalid chunk\r\n"}, 128, options);
        bool handlerRan = false;
        if (parser.conn->RequireNoBody()) handlerRan = true;
        EXPECT_FALSE(handlerRan);
        EXPECT_EQ(parser.script.reads, 1);
        EXPECT_EQ(parser.conn->ParseError(), 400);
        EXPECT_EQ(parser.conn->Error(), -EPROTO);
        EXPECT_EQ(parser.conn->GetParserOptions().errorResponse, options.errorResponse);
        EXPECT_FALSE(parser.conn->KeepAlive());
        EXPECT_FALSE(parser.conn->Reset());
        EXPECT_NE(parser.script.sent.find("400 Bad Request\r\n"), std::string::npos);
        EXPECT_NE(parser.script.sent.find("Connection: close\r\n"), std::string::npos);
        std::string response = parser.script.sent;
        EXPECT_FALSE(parser.conn->RequireNoBody());
        EXPECT_FALSE(parser.conn->Send(200, "text/plain", "late"));
        EXPECT_EQ(parser.script.sent, response);
    }

    coop::http::ServerParserOptions options;
    options.errorResponse = coop::http::ParserErrorResponse::Caller;
    options.maxHeaderCount = 0;
    Parser limited({"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n"}, 128, options);
    EXPECT_FALSE(limited.conn->RequireNoBody());
    EXPECT_EQ(limited.conn->ParseError(), 431);
    EXPECT_NE(limited.script.sent.find("431 Request Header Fields Too Large\r\n"),
              std::string::npos);
    EXPECT_EQ(limited.conn->GetParserOptions().errorResponse, options.errorResponse);
}

TEST(HttpServerParser, NoBodyGuardPreservesExistingFailureAndAvoidsSecondResponse)
{
    coop::http::ServerParserOptions options;
    options.errorResponse = coop::http::ParserErrorResponse::Caller;
    Parser failed({"GET / HTTP/1.1\r\nTransfer-Encoding:\r\nHost: example.test\r\n\r\n"}, 128, options);
    failed.conn->SkipHeaders();
    ASSERT_EQ(failed.conn->ParseError(), 400);
    EXPECT_TRUE(failed.script.sent.empty());
    EXPECT_FALSE(failed.conn->RequireNoBody());
    EXPECT_TRUE(failed.script.sent.empty());
    EXPECT_EQ(failed.conn->GetParserOptions().errorResponse, options.errorResponse);

    for (const char* framing : {"Transfer-Encoding: chunked\r\n", "Transfer-Encoding:\r\n"})
    {
        SCOPED_TRACE(framing);
        Parser started({"GET / HTTP/1.1\r\n" + std::string(framing) + "\r\n"}, 128, options);
        ASSERT_NE(started.conn->GetRequestLine(), nullptr);
        ASSERT_TRUE(started.conn->Send(200, "text/plain", "started"));
        std::string response = started.script.sent;
        EXPECT_FALSE(started.conn->RequireNoBody());
        EXPECT_EQ(started.conn->ParseError(), 400);
        EXPECT_FALSE(started.conn->KeepAlive());
        EXPECT_FALSE(started.conn->Send(200, "text/plain", "late"));
        EXPECT_EQ(started.script.sent, response);
    }
}

TEST(HttpServerParser, LegacyNoBodyAdmissionDefaultsToRefusalWithoutReading)
{
    Parser parser({"GET / HTTP/1.1\r\nHost: example.test\r\n\r\n"});
    EXPECT_FALSE(parser.conn->coop::http::ConnectionBase::RequireNoBody());
    EXPECT_FALSE(parser.conn->KeepAlive());
    EXPECT_EQ(parser.script.reads, 0);
    EXPECT_TRUE(parser.script.sent.empty());
}

TEST(HttpServerParser, Http10FixedLengthKeepAliveRetainsPersistence)
{
    Parser parser({"GET / HTTP/1.0\r\nConnection: keep-alive\r\n\r\n" + next});
    EXPECT_TRUE(parser.conn->GetRequestVersion().empty());
    ASSERT_TRUE(parser.conn->SkipBody());
    EXPECT_EQ(parser.conn->GetRequestVersion(), "HTTP/1.0");
    ASSERT_TRUE(parser.conn->Send(200, "text/plain", "hello"));
    EXPECT_NE(parser.script.sent.find("HTTP/1.0 200 OK\r\n"), std::string::npos);
    EXPECT_NE(parser.script.sent.find("Content-Length: 5\r\n"), std::string::npos);
    EXPECT_NE(parser.script.sent.find("Connection: keep-alive\r\n"), std::string::npos);
    EXPECT_TRUE(parser.conn->Reusable());
    ASSERT_TRUE(parser.conn->Reset());
    EXPECT_TRUE(parser.conn->GetRequestVersion().empty());
    ASSERT_NE(parser.conn->GetRequestLine(), nullptr);
    EXPECT_EQ(parser.conn->GetRequestLine()->path, "/next");
    EXPECT_EQ(parser.conn->GetRequestVersion(), "HTTP/1.1");
}

TEST(HttpServerParser, Http10DisallowedHeadersAndInformationalResponsesAreSticky)
{
    for (const char* name : {"Transfer-Encoding", "Trailer"})
    {
        for (bool numeric : {false, true})
        {
            Parser parser({"GET / HTTP/1.0\r\n\r\n"});
            ASSERT_TRUE(parser.conn->SkipBody());
            ASSERT_TRUE(parser.conn->BeginResponse(200));
            EXPECT_FALSE(numeric ? parser.conn->AppendHeader(name, size_t(1))
                                 : parser.conn->AppendHeader(name, "chunked"));
            EXPECT_TRUE(parser.conn->SendError());
            EXPECT_FALSE(parser.conn->SendRawBytes("corrupt", 7));
            EXPECT_FALSE(parser.conn->EndHeaders());
            EXPECT_TRUE(parser.script.sent.empty());
        }
    }
    for (int status : {100, 101, 103, 199})
    {
        Parser parser({"GET / HTTP/1.0\r\n\r\n"});
        ASSERT_TRUE(parser.conn->SkipBody());
        EXPECT_FALSE(parser.conn->BeginResponse(status));
        EXPECT_TRUE(parser.conn->SendError());
        EXPECT_FALSE(parser.conn->Send(200, "text/plain", "late"));
        EXPECT_TRUE(parser.script.sent.empty());
    }
}

TEST(HttpServerParser, Http10ComponentResponseWithoutLengthCloses)
{
    Parser parser({"GET / HTTP/1.0\r\nConnection: keep-alive\r\n\r\n"});
    ASSERT_TRUE(parser.conn->SkipBody());
    ASSERT_TRUE(parser.conn->BeginResponse(200));
    ASSERT_TRUE(parser.conn->EndHeaders());
    EXPECT_NE(parser.script.sent.find("Connection: close\r\n"), std::string::npos);
    EXPECT_FALSE(parser.conn->Reusable());
}

TEST(HttpServerParser, Http10EarlyFixedResponseChoosesClosureWithoutConsumingHeaders)
{
    Parser parser({"GET /?needed=value HTTP/1.0\r\nConnection: keep-alive\r\n\r\n"});
    ASSERT_NE(parser.conn->GetRequestLine(), nullptr);
    ASSERT_TRUE(parser.conn->Send(200, "text/plain", "hello"));
    EXPECT_NE(parser.script.sent.find("Connection: close\r\n"), std::string::npos);
    ASSERT_STREQ(parser.conn->NextArgName(), "needed");
    auto value = parser.conn->ReadArgValue();
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(std::string_view(static_cast<const char*>(value->data), value->size), "value");
    EXPECT_TRUE(parser.conn->SkipBody());
    EXPECT_FALSE(parser.conn->KeepAlive());
    EXPECT_FALSE(parser.conn->Reset());
}

TEST(HttpServerParser, SendBorrowsAnExactTextView)
{
    Parser parser({"GET / HTTP/1.1\r\nHost: example.test\r\n\r\n"});
    const char text[] = {'x', 'a', '\0', 'b', 'z'};
    coop::http::ConnectionBase& conn = *parser.conn;
    ASSERT_TRUE(conn.Send(200, "text/plain", std::string_view(text + 1, 3)));
    EXPECT_NE(parser.script.sent.find("Content-Length: 3\r\n"), std::string::npos);
    EXPECT_EQ(parser.script.sent.substr(parser.script.sent.find("\r\n\r\n") + 4),
              std::string(text + 1, 3));
}

TEST(HttpServerParser, SendBorrowsBinaryStorageWithoutAnOwningAdapter)
{
    Parser parser({"GET / HTTP/1.1\r\nHost: example.test\r\n\r\n"});
    std::byte body[128]{};
    body[0] = std::byte{0xff};
    body[127] = std::byte{0x7f};
    ASSERT_TRUE(parser.conn->Send(200, "application/octet-stream",
                                 std::span<const std::byte>(body)));
    EXPECT_EQ(parser.script.lastSendData, body);
    EXPECT_NE(parser.script.sent.find("Content-Length: 128\r\n"), std::string::npos);
    EXPECT_EQ(parser.script.sent.substr(parser.script.sent.find("\r\n\r\n") + 4),
              std::string(reinterpret_cast<const char*>(body), sizeof(body)));
}

namespace
{
struct RestoreProcessControls
{
    coop::perf::Family families = coop::perf::EnabledFamilies();
    bool sampling = coop::perf::IsSampling();
    int hz = coop::perf::SamplingHz();
    bool stacks = coop::perf::IsStackMode();
    ~RestoreProcessControls()
    {
        coop::perf::SetFamilies(families);
        coop::perf::StopSampling();
        if (sampling) coop::perf::StartSampling(hz, stacks);
    }
};
}

TEST(HttpServerParser, MutatingStatusRoutesRequirePostBeforeActing)
{
    RestoreProcessControls restore;
    for (const char* path : {"/api/perf/enable", "/api/perf/disable",
                            "/api/sampler/start", "/api/sampler/stop"})
    {
        for (const char* method : {"GET", "HEAD", "PUT"})
        for (bool framed : {false, true})
        {
            SCOPED_TRACE(path);
            SCOPED_TRACE(method);
            SCOPED_TRACE(framed);
            coop::perf::SetFamilies(std::string_view(path) == "/api/perf/enable"
                ? coop::perf::Family{} : coop::perf::Family::IO);
            coop::perf::StopSampling();
            if (std::string_view(path) == "/api/sampler/stop")
                ASSERT_TRUE(coop::perf::StartSampling(2));
            const bool sampling = coop::perf::IsSampling();
            const auto families = coop::perf::EnabledFamilies();
            Parser parser({std::string(method) + " " + path +
                "?hz=2&families=io HTTP/1.1\r\n" +
                (framed ? "Transfer-Encoding: chunked\r\n" : "") + "\r\n", "invalid"});
            ASSERT_NE(parser.conn->GetRequestLine(), nullptr);
            EXPECT_TRUE(coop::http::StatusDispatch(*parser.conn, path));
            EXPECT_NE(parser.script.sent.find("405 Method Not Allowed\r\n"), std::string::npos);
            EXPECT_NE(parser.script.sent.find("Allow: POST, OPTIONS\r\n"), std::string::npos);
            EXPECT_FALSE(parser.conn->KeepAlive());
            EXPECT_EQ(coop::perf::IsSampling(), sampling);
            EXPECT_EQ(coop::perf::EnabledFamilies(), families);
            EXPECT_EQ(parser.script.reads, 1);
        }
    }
}

TEST(HttpServerParser, PostSamplerControlsRetainTheirQueryAndAction)
{
    RestoreProcessControls restore;
    coop::perf::StopSampling();
    Parser start({"POST /api/sampler/start?hz=2 HTTP/1.1\r\nHost: example.test\r\n\r\n"});
    ASSERT_NE(start.conn->GetRequestLine(), nullptr);
    ASSERT_TRUE(coop::http::StatusDispatch(*start.conn, "/api/sampler/start"));
    EXPECT_NE(start.script.sent.find("200 OK\r\n"), std::string::npos);
    EXPECT_TRUE(coop::perf::IsSampling());
    EXPECT_EQ(coop::perf::SamplingHz(), 2);
    Parser stop({"POST /api/sampler/stop HTTP/1.1\r\nHost: example.test\r\n\r\n"});
    ASSERT_NE(stop.conn->GetRequestLine(), nullptr);
    ASSERT_TRUE(coop::http::StatusDispatch(*stop.conn, "/api/sampler/stop"));
    EXPECT_NE(stop.script.sent.find("200 OK\r\n"), std::string::npos);
    EXPECT_FALSE(coop::perf::IsSampling());
}

TEST(HttpServerParser, ReadOnlyStatusRouteRequiresGet)
{
    Parser read({"GET /api/sampler HTTP/1.1\r\nHost: example.test\r\n\r\n"});
    ASSERT_NE(read.conn->GetRequestLine(), nullptr);
    EXPECT_TRUE(coop::http::StatusDispatch(*read.conn, "/api/sampler"));
    EXPECT_NE(read.script.sent.find("200 OK\r\n"), std::string::npos);
    Parser post({"POST /api/sampler HTTP/1.1\r\nHost: example.test\r\n\r\n"});
    ASSERT_NE(post.conn->GetRequestLine(), nullptr);
    EXPECT_TRUE(coop::http::StatusDispatch(*post.conn, "/api/sampler"));
    EXPECT_NE(post.script.sent.find("405 Method Not Allowed\r\n"), std::string::npos);
    EXPECT_NE(post.script.sent.find("Allow: GET, HEAD, OPTIONS\r\n"), std::string::npos);
}

TEST(HttpServerParser, HeadReadOnlyRoutesPreserveGetHeadersWithoutContent)
{
    coop::Cooperator co;
    for (const char* path : {"/api/health", "/api/sampler"})
    {
        Parser get({std::string("GET ") + path + " HTTP/1.1\r\nHost: example.test\r\n\r\n"},
                   128, {}, &co);
        ASSERT_NE(get.conn->GetRequestLine(), nullptr);
        ASSERT_TRUE(coop::http::StatusDispatch(*get.conn, path));
        const auto split = get.script.sent.find("\r\n\r\n");
        ASSERT_NE(split, std::string::npos);
        ASSERT_GT(get.script.sent.size(), split + 4);
        Parser head({std::string("HEAD ") + path + " HTTP/1.1\r\nHost: example.test\r\n\r\n"},
                    128, {}, &co);
        ASSERT_NE(head.conn->GetRequestLine(), nullptr);
        ASSERT_TRUE(coop::http::StatusDispatch(*head.conn, path));
        EXPECT_EQ(head.script.sent, get.script.sent.substr(0, split + 4));
        EXPECT_TRUE(head.conn->KeepAlive());
    }
}

TEST(HttpServerParser, HeadSuppressesFixedStreamAndFileContentAndPreservesPipeline)
{
    for (const char* version : {"HTTP/1.0", "HTTP/1.1"})
    for (int form = 0; form != 4; ++form)
    {
        SCOPED_TRACE(version);
        SCOPED_TRACE(form);
        Parser parser({std::string("HEAD / ") + version +
            "\r\nHost: example.test\r\nConnection: keep-alive\r\n\r\n" + next});
        ASSERT_TRUE(parser.conn->SkipBody());
        switch (form)
        {
            case 0: ASSERT_TRUE(parser.conn->Send(200, "text/plain", "content")); break;
            case 1:
                ASSERT_TRUE(parser.conn->BeginChunked(200, "text/plain"));
                ASSERT_TRUE(parser.conn->SendChunk("first", 5));
                ASSERT_TRUE(parser.conn->EndChunked("last", 4));
                break;
            case 2:
                ASSERT_TRUE(parser.conn->BeginChunked(200, "text/plain"));
                ASSERT_TRUE(parser.conn->EndChunked());
                break;
            case 3:
                ASSERT_TRUE(parser.conn->SendHeaders(200, "text/plain", 999));
                ASSERT_TRUE(parser.conn->Sendfile(123, 0, 999));
                EXPECT_TRUE(parser.script.fileSends.empty());
                break;
        }
        const auto split = parser.script.sent.find("\r\n\r\n");
        ASSERT_NE(split, std::string::npos);
        EXPECT_EQ(parser.script.sent.size(), split + 4);
        EXPECT_TRUE(parser.conn->KeepAlive());
        ASSERT_TRUE(parser.conn->Reset());
        ASSERT_NE(parser.conn->GetRequestLine(), nullptr);
        EXPECT_EQ(parser.conn->GetRequestLine()->path, "/next");
        const auto prior = parser.script.sent.size();
        ASSERT_TRUE(parser.conn->Send(200, "text/plain", "get-content"));
        EXPECT_EQ(parser.script.sent.substr(parser.script.sent.find("\r\n\r\n", prior) + 4),
                  "get-content");
    }
}

TEST(HttpServerParser, OptionsDescribesEveryBuiltinRouteWithoutActing)
{
    RestoreProcessControls restore;
    coop::perf::StopSampling();
    coop::perf::SetFamilies(coop::perf::Family::IO);
    const auto families = coop::perf::EnabledFamilies();
    for (const char* path : {"/api/status", "/api/perf", "/api/perf/enable", "/api/perf/disable",
            "/api/sampler", "/api/sampler/start", "/api/sampler/stop", "/api/sampler/samples",
            "/api/sampler/folded", "/api/sampler/symbolize", "/api/health", "/api/cooperators",
            "/api/cooperators/perf", "/api/epoch", "/api/epoch/all", "/api/contexts/stacks",
            "/api/contexts/dump"})
    {
        SCOPED_TRACE(path);
        Parser parser({std::string("OPTIONS ") + path +
            "?families=scheduler&hz=2 HTTP/1.1\r\nHost: example.test\r\n\r\n"});
        ASSERT_NE(parser.conn->GetRequestLine(), nullptr);
        ASSERT_TRUE(coop::http::StatusDispatch(*parser.conn, path));
        EXPECT_NE(parser.script.sent.find("204 No Content\r\n"), std::string::npos);
        EXPECT_NE(parser.script.sent.find("Allow: "), std::string::npos);
        EXPECT_NE(parser.script.sent.find("OPTIONS\r\n"), std::string::npos);
        EXPECT_EQ(parser.script.sent.find("Content-Length:"), std::string::npos);
        EXPECT_EQ(parser.script.sent.size(), parser.script.sent.find("\r\n\r\n") + 4);
        EXPECT_FALSE(coop::perf::IsSampling());
        EXPECT_EQ(coop::perf::EnabledFamilies(), families);
        EXPECT_TRUE(parser.conn->KeepAlive());
    }
}

namespace
{
template<typename Body>
concept CanSendBorrowedBody = requires(coop::http::ConnectionBase& conn, Body&& body)
{
    conn.Send(200, "text/plain", static_cast<Body&&>(body));
};
static_assert(!CanSendBorrowedBody<std::nullptr_t>);
static_assert(CanSendBorrowedBody<std::string_view>);
static_assert(CanSendBorrowedBody<std::string&>);
}

TEST(HttpServerParser, EmptyBracesSendAnEmptyBody)
{
    Parser parser({"GET / HTTP/1.1\r\nHost: example.test\r\n\r\n"});
    ASSERT_NE(parser.conn->GetRequestLine(), nullptr);
    ASSERT_TRUE(parser.conn->Send(200, "text/plain", {}));
    EXPECT_NE(parser.script.sent.find("Content-Length: 0\r\n"), std::string::npos);
    EXPECT_TRUE(parser.script.sent.ends_with("\r\n\r\n"));
}

TEST(HttpServerParser, NullTextPointerIsRefusedWithoutReadingOrSending)
{
    Parser parser({"GET / HTTP/1.1\r\nHost: example.test\r\n\r\n"});
    ASSERT_NE(parser.conn->GetRequestLine(), nullptr);
    const char* text = nullptr;
    EXPECT_FALSE(parser.conn->Send(200, "text/plain", text));
    EXPECT_TRUE(parser.script.sent.empty());
    EXPECT_FALSE(parser.conn->SendError());
    EXPECT_TRUE(parser.conn->Send(200, "text/plain", "ok"));
}

namespace
{
std::vector<std::string> ChunkPackets(const std::string& wire, size_t maxRead)
{
    std::vector<std::string> packets;
    for (size_t pos = 0; pos < wire.size(); pos += maxRead)
    {
        packets.push_back(wire.substr(pos, std::min(maxRead, wire.size() - pos)));
    }
    return packets;
}
}

TEST(HttpServerParser, SimdScannersMatchScalarTruthTablesAtEveryAlignmentAndOffset)
{
    namespace detail = coop::http::detail;

    alignas(64) char buf[128];

    // All-valid spans of lengths 0..65 across unaligned base offsets 0..15.
    //
    for (size_t align = 0; align < 16; ++align)
    {
        for (size_t len = 0; len <= 65; ++len)
        {
            memset(buf, ':', sizeof(buf));
            memset(buf + align, 'a', len);
            EXPECT_EQ(detail::ScanTokenChars(buf + align, len), len);

            memset(buf, '\r', sizeof(buf));
            memset(buf + align, 'v', len);
            EXPECT_EQ(detail::ScanValueChars(buf + align, len), len);

            memset(buf, ' ', sizeof(buf));
            memset(buf + align, 'p', len);
            EXPECT_EQ(detail::ScanTargetChars(buf + align, len), len);
            EXPECT_EQ(detail::ScanPathChars(buf + align, len), len);

            memset(buf, 'x', sizeof(buf));
            EXPECT_EQ(detail::FindByte(buf + align, len, '\r'), nullptr);
            if (len > 0)
            {
                buf[align + len - 1] = '\r';
                EXPECT_EQ(detail::FindByte(buf + align, len, '\r'), buf + align + len - 1);
            }
        }
    }

    // Every byte value 0x00..0xff at every position 0..31 across every alignment 0..15.
    //
    for (size_t align = 0; align < 16; ++align)
    {
        char* p = buf + align;
        for (size_t pos = 0; pos < 32; ++pos)
        {
            for (unsigned b = 0; b < 256; ++b)
            {
                const uint8_t byte = static_cast<uint8_t>(b);

                memset(p, 'T', 40);
                p[pos] = static_cast<char>(byte);
                EXPECT_EQ(detail::ScanTokenChars(p, 40),
                          detail::ServerToken(byte) ? 40 : pos);

                memset(p, 'V', 40);
                p[pos] = static_cast<char>(byte);
                EXPECT_EQ(detail::ScanValueChars(p, 40),
                          detail::ServerValueChar(byte) ? 40 : pos);

                memset(p, 'U', 40);
                p[pos] = static_cast<char>(byte);
                EXPECT_EQ(detail::ScanTargetChars(p, 40),
                          detail::IsTargetChar(byte) ? 40 : pos);

                memset(p, 'P', 40);
                p[pos] = static_cast<char>(byte);
                EXPECT_EQ(detail::ScanPathChars(p, 40),
                          detail::IsPathChar(byte) ? 40 : pos);
            }
        }
    }

    // Exhaustive single-byte mutation check on EqualsLowerLiteral across all 256 bytes.
    //
    auto checkLiteral = []<size_t N>(const char (&lit)[N])
    {
        constexpr size_t kLen = N - 1;
        alignas(16) char sample[32]{};
        for (size_t off = 0; off < 8; ++off)
        {
            memcpy(sample + off, lit, kLen);
            EXPECT_TRUE(detail::EqualsLowerLiteral(sample + off, lit));
            for (size_t pos = 0; pos < kLen; ++pos)
            {
                const uint8_t expected = static_cast<uint8_t>(lit[pos]);
                for (unsigned b = 0; b < 256; ++b)
                {
                    sample[off + pos] = static_cast<char>(b);
                    const bool shouldMatch =
                        detail::AsciiLower(static_cast<uint8_t>(b)) == expected;
                    EXPECT_EQ(detail::EqualsLowerLiteral(sample + off, lit), shouldMatch);
                }
                sample[off + pos] = lit[pos];
            }
        }
    };
    checkLiteral("host");
    checkLiteral("close");
    checkLiteral("chunked");
    checkLiteral("connection");
    checkLiteral("keep-alive");
    checkLiteral("content-length");
    checkLiteral("transfer-encoding");
}

TEST(HttpServerParser, HeaderNamesValuesAndTargetsLengthsZeroThroughSixtyFive)
{
    for (size_t len = 0; len <= 65; ++len)
    {
        SCOPED_TRACE(len);

        // Header name of length `len` (0 is malformed; 1..65 are valid).
        // Avoid length 4 == "host" collision by using 'X' fill.
        //
        std::string name(len, 'X');
        for (size_t i = 0; i < len; ++i)
        {
            static constexpr char kTchars[] =
                "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789!#$%&'*+-.^_`|~";
            name[i] = kTchars[i % (sizeof(kTchars) - 1)];
        }
        const std::string nameReq =
            "GET / HTTP/1.1\r\n" + name + ": ok\r\nHost: example.test\r\n\r\n";
        Parser nameParser({nameReq}, 256);
        if (len == 0)
        {
            EXPECT_FALSE(nameParser.conn->SkipBody());
            EXPECT_EQ(nameParser.conn->ParseError(), 400);
        }
        else
        {
            ASSERT_STREQ(nameParser.conn->NextHeaderName(), name.c_str());
            auto* val = nameParser.conn->ReadHeaderValue();
            ASSERT_NE(val, nullptr);
            EXPECT_TRUE(val->complete);
            EXPECT_EQ(std::string_view(static_cast<const char*>(val->data), val->size), "ok");
            EXPECT_TRUE(nameParser.conn->SkipBody());
        }

        // Header value of length `len` (0..65 all valid; non-whitespace endpoints preserve len).
        //
        std::string value(len, 'v');
        for (size_t i = 0; i < len; ++i)
        {
            if (i > 0 && i + 1 < len && (i % 7 == 0)) value[i] = '\t';
            else if (i > 0 && i + 1 < len && (i % 11 == 0)) value[i] = static_cast<char>(0x80 + (i & 0x7f));
            else value[i] = static_cast<char>('!' + (i % 90));
        }
        const std::string valReq =
            "GET / HTTP/1.1\r\nX-Field: " + value + "\r\nHost: example.test\r\n\r\n";
        Parser valParser({valReq}, 256);
        ASSERT_STREQ(valParser.conn->NextHeaderName(), "X-Field");
        std::string parsedVal;
        while (auto* part = valParser.conn->ReadHeaderValue())
        {
            parsedVal.append(static_cast<const char*>(part->data), part->size);
            if (part->complete) break;
        }
        EXPECT_EQ(parsedVal, value);
        EXPECT_TRUE(valParser.conn->SkipBody());

        // Request path and query of length 1..65.
        //
        if (len >= 1)
        {
            std::string path = "/" + std::string(len - 1, 'p');
            Parser pathParser({"GET " + path + " HTTP/1.1\r\nHost: example.test\r\n\r\n"}, 256);
            auto* rl = pathParser.conn->GetRequestLine();
            ASSERT_NE(rl, nullptr);
            EXPECT_EQ(rl->path, path);
            EXPECT_EQ(rl->target, path);
            EXPECT_TRUE(rl->query.empty());
            EXPECT_TRUE(pathParser.conn->SkipBody());

            std::string query(len, 'q');
            Parser queryParser({"GET /item?" + query + " HTTP/1.1\r\nHost: example.test\r\n\r\n"},
                               256);
            auto* qrl = queryParser.conn->GetRequestLine();
            ASSERT_NE(qrl, nullptr);
            EXPECT_EQ(qrl->path, "/item");
            EXPECT_EQ(qrl->query, query);
            EXPECT_EQ(qrl->target, "/item?" + query);
            EXPECT_TRUE(queryParser.conn->SkipBody());
        }
    }
}

TEST(HttpServerParser, EveryByteValueAtEveryOffsetInHeaderNameValueAndTarget)
{
    namespace detail = coop::http::detail;

    // 1. Header name: test all 256 byte values at every position 0..31.
    //
    for (size_t pos = 0; pos < 32; ++pos)
    {
        for (unsigned b = 0; b < 256; ++b)
        {
            const uint8_t byte = static_cast<uint8_t>(b);
            std::string field = std::string(pos, 'X') + static_cast<char>(byte) +
                                std::string(31 - pos, 'Y');
            const std::string wire =
                "GET / HTTP/1.1\r\n" + field + ": val\r\nHost: example.test\r\n\r\n";
            Parser parser({wire}, 256);
            if (byte == ':')
            {
                if (pos == 0)
                {
                    EXPECT_FALSE(parser.conn->SkipBody()) << "pos=" << pos << " b=" << b;
                    EXPECT_EQ(parser.conn->ParseError(), 400);
                }
                else
                {
                    const char* got = parser.conn->NextHeaderName();
                    ASSERT_NE(got, nullptr) << "pos=" << pos << " b=" << b;
                    EXPECT_EQ(std::string_view(got), std::string_view(field).substr(0, pos));
                    EXPECT_TRUE(parser.conn->SkipBody());
                }
            }
            else if (detail::ServerToken(byte))
            {
                const char* got = parser.conn->NextHeaderName();
                ASSERT_NE(got, nullptr) << "pos=" << pos << " b=" << b;
                EXPECT_EQ(std::string_view(got), field);
                EXPECT_TRUE(parser.conn->SkipBody());
            }
            else
            {
                EXPECT_FALSE(parser.conn->SkipBody()) << "pos=" << pos << " b=" << b;
                EXPECT_EQ(parser.conn->ParseError(), 400);
            }
        }
    }

    // 2. Header value: test all 256 byte values at every position 0..31.
    //
    for (size_t pos = 0; pos < 32; ++pos)
    {
        for (unsigned b = 0; b < 256; ++b)
        {
            const uint8_t byte = static_cast<uint8_t>(b);
            std::string rawVal = std::string(pos, 'v') + static_cast<char>(byte) +
                                 std::string(31 - pos, 'w');
            const std::string wire =
                "GET / HTTP/1.1\r\nX-Test: " + rawVal + "\r\nHost: example.test\r\n\r\n";
            Parser parser({wire}, 256);
            if (detail::ServerValueChar(byte))
            {
                ASSERT_STREQ(parser.conn->NextHeaderName(), "X-Test");
                std::string actual;
                bool complete = false;
                while (auto* part = parser.conn->ReadHeaderValue())
                {
                    actual.append(static_cast<const char*>(part->data), part->size);
                    if (part->complete) { complete = true; break; }
                }
                ASSERT_TRUE(complete) << "pos=" << pos << " b=" << b;
                std::string_view expected(rawVal);
                while (!expected.empty() && detail::ServerOws(expected.front()))
                    expected.remove_prefix(1);
                while (!expected.empty() && detail::ServerOws(expected.back()))
                    expected.remove_suffix(1);
                EXPECT_EQ(actual, expected) << "pos=" << pos << " b=" << b;
                EXPECT_TRUE(parser.conn->SkipBody());
            }
            else
            {
                EXPECT_FALSE(parser.conn->SkipBody()) << "pos=" << pos << " b=" << b;
                EXPECT_EQ(parser.conn->ParseError(), 400);
            }
        }
    }

    // 3. Request target: test all 256 byte values at every position 0..31.
    //
    for (size_t pos = 0; pos < 32; ++pos)
    {
        for (unsigned b = 0; b < 256; ++b)
        {
            const uint8_t byte = static_cast<uint8_t>(b);
            std::string target = "/" + std::string(pos, 'a') + static_cast<char>(byte) +
                                 std::string(31 - pos, 'z');
            const std::string wire =
                "GET " + target + " HTTP/1.1\r\nHost: example.test\r\n\r\n";
            Parser parser({wire}, 256);
            if (detail::IsTargetChar(byte))
            {
                auto* rl = parser.conn->GetRequestLine();
                ASSERT_NE(rl, nullptr) << "pos=" << pos << " b=" << b;
                EXPECT_EQ(rl->target, target);
                if (byte == '?')
                {
                    EXPECT_EQ(rl->path, std::string_view(target).substr(0, pos + 1));
                    EXPECT_EQ(rl->query, std::string_view(target).substr(pos + 2));
                }
                else
                {
                    EXPECT_EQ(rl->path, target);
                    EXPECT_TRUE(rl->query.empty());
                }
                EXPECT_TRUE(parser.conn->SkipBody());
            }
            else
            {
                EXPECT_FALSE(parser.conn->SkipBody()) << "pos=" << pos << " b=" << b;
                EXPECT_EQ(parser.conn->ParseError(), 400);
            }
        }
    }
}

TEST(HttpServerParser, FragmentedSimdBoundariesPreserveHeadersObsTextAndPipeline)
{
    std::string obsValue = "prefix\t";
    obsValue.push_back(static_cast<char>(0x80));
    obsValue.push_back(static_cast<char>(0xa5));
    obsValue.push_back(static_cast<char>(0xff));
    obsValue += std::string(41, 'v');

    const std::string name16(16, 'N');
    const std::string name33(33, 'M');
    const std::string val16(16, 'a');
    const std::string val49(49, 'b');
    const std::string path35 = "/" + std::string(34, 'p');
    const std::string query19(19, 'q');

    const std::string req =
        "POST " + path35 + "?" + query19 + " HTTP/1.1\r\n"
        "HoSt: example.test\r\n" +
        name16 + ": " + val16 + "\r\n" +
        name33 + ": " + val49 + "\r\n"
        "X-Obs: " + obsValue + "\r\n"
        "CoNnEcTiOn: KeEp-AlIvE\r\n"
        "CoNtEnT-LeNgTh: 13\r\n\r\n"
        "Hello, World!" + next;

    for (size_t maxRead : {size_t(1), size_t(7), size_t(15), size_t(16),
                           size_t(17), size_t(31), size_t(32)})
    {
        SCOPED_TRACE(maxRead);
        Parser parser(ChunkPackets(req, maxRead), 256);
        auto* rl = parser.conn->GetRequestLine();
        ASSERT_NE(rl, nullptr);
        EXPECT_EQ(rl->method, "POST");
        EXPECT_EQ(rl->path, path35);
        EXPECT_EQ(rl->query, query19);

        const std::vector<std::pair<std::string, std::string>> expectedHeaders = {
            {"HoSt", "example.test"},
            {name16, val16},
            {name33, val49},
            {"X-Obs", obsValue},
            {"CoNnEcTiOn", "KeEp-AlIvE"},
            {"CoNtEnT-LeNgTh", "13"},
        };
        for (const auto& [expName, expVal] : expectedHeaders)
        {
            const char* gotName = parser.conn->NextHeaderName();
            ASSERT_NE(gotName, nullptr);
            EXPECT_EQ(std::string_view(gotName), expName);
            std::string gotVal;
            while (auto* part = parser.conn->ReadHeaderValue())
            {
                gotVal.append(static_cast<const char*>(part->data), part->size);
                if (part->complete) break;
            }
            EXPECT_EQ(gotVal, expVal);
        }
        EXPECT_EQ(parser.conn->NextHeaderName(), nullptr);
        EXPECT_EQ(parser.Body(), "Hello, World!");
        ASSERT_TRUE(parser.conn->Reusable());
        ASSERT_TRUE(parser.conn->Reset());
        ASSERT_NE(parser.conn->GetRequestLine(), nullptr);
        EXPECT_EQ(parser.conn->GetRequestLine()->path, "/next");
        EXPECT_TRUE(parser.conn->SkipBody());
    }
}
