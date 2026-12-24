#pragma once

#include "coop/http/connection.h"
#include "coop/http/response_constants.h"

#include <algorithm>
#include <array>
#include <climits>
#include <limits>
#include <new>
#include <stdexcept>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <strings.h>

#include "coop/context.h"
#include "coop/cooperator.h"
#include "coop/http/detail/simd_scan.h"
#include "coop/self.h"
#include "coop/io/detail/yield_budget.h"
#include "coop/io/detail/send_progress.h"
#include "coop/io/splice.h"
#include "coop/io/uring.h"
#include "coop/io/write.h"

namespace coop
{
namespace http
{

namespace detail
{
inline constexpr auto& kServerTokens = kTokenTable;
inline bool ServerToken(unsigned char c) { return IsTokenChar(c); }
inline bool ServerOws(unsigned char c) { return IsOwsChar(c); }
inline bool ServerValueChar(unsigned char c) { return IsValueChar(c); }
inline unsigned char ServerLower(unsigned char c) { return AsciiLower(c); }
} // namespace detail

template<typename Derived>
ConnectionImpl<Derived>::ConnectionImpl(io::Descriptor& desc, Context* ctx, Cooperator* co,
                                        time::Interval timeout, ServerParserOptions options,
                                        void* connectionState)
: m_desc(desc)
, m_connectionState(connectionState)
, m_ctx(ctx)
, m_co(co)
, m_timeout(timeout)
, m_sendLen(0)
, m_sendSinceYield(0)
, m_phase(REQUEST_LINE)
, m_contentLength(-1)
, m_chunkedBody(false)
, m_bodyRemaining(0)
, m_requestLine{}
, m_chunk{}
, m_requestLineEpoch(0)
, m_requestLineParsed(false)
, m_chunkedDone(false)
, m_valueConsumed(true)
, m_pendingContentLength(false)
, m_pendingTransferEncoding(false)
, m_pendingConnection(false)
, m_chunkedHeadersPending(false)
, m_chunkedStatus(0)
, m_chunkedContentType(nullptr)
, m_keepAlive(true)
, m_http10(false)
, m_closeDelimitedResponse(false)
, m_closeDelimitedComplete(false)
, m_responseContentLength(false)
, m_clientClose(false)
, m_sendError(false)
, m_parseError(0)
, m_responseBegun(false)
, m_headerCount(0)
, m_headerBytes(0)
, m_haveContentLength(false)
, m_haveTransferEncoding(false)
, m_noBodyRejected(false)
, m_options(options)
, m_error(0)
, m_fieldNumber(0)
, m_fieldState(0)
, m_tokenLength(0)
, m_tokenMatches(7)
, m_lastTokenChunked(false)
, m_valueStarted(false)
, m_needChunkCrlf(false)
{
}

template<typename Derived>
bool ConnectionImpl<Derived>::Reset()
{
    // A failed request is not a request boundary: the bytes still buffered belong to a
    // message this parser could not frame, so re-reading them as the next request is the
    // step that turns a framing bug into a smuggled request. Reset is a no-op instead;
    // the connection is already close-framed and its loop exits.
    //
    if (!Reusable()) return false;

    Compact();

    ResetRequestParser();
    m_sendLen = 0;
    m_chunkedHeadersPending = false;
    m_chunkedStatus = 0;
    m_chunkedContentType = nullptr;
    m_clientClose = false;
    m_sendError = false;
    m_responseBegun = false;
    m_noBodyRejected = false;
    m_closeDelimitedResponse = false;
    m_closeDelimitedComplete = false;
    m_responseContentLength = false;
    m_headReady = false;
    m_headReleased = false;
    m_head = {};
    std::vector<char>().swap(m_headBytes);
    std::vector<char>().swap(m_headReplay);
    std::vector<RequestHeader>().swap(m_headHeaders);
    return true;
}

template<typename Derived>
void ConnectionImpl<Derived>::ResetRequestParser()
{
    m_phase = REQUEST_LINE;
    m_contentLength = -1;
    m_chunkedBody = false;
    m_bodyRemaining = 0;
    m_requestLine = {};
    m_chunk = {};
    m_requestLineParsed = false;
    m_chunkedDone = false;
    m_valueConsumed = true;
    m_pendingContentLength = false;
    m_pendingTransferEncoding = false;
    m_pendingConnection = false;
    m_hostSeen = false;
    m_headerCount = 0;
    m_headerBytes = 0;
    m_haveContentLength = false;
    m_haveTransferEncoding = false;
    m_fieldNumber = 0;
    m_fieldState = 0;
    m_tokenLength = 0;
    m_tokenMatches = 7;
    m_lastTokenChunked = false;
    m_valueStarted = false;
    m_headerOwsReturned = false;
    std::vector<char>().swap(m_headerOws);
    m_needChunkCrlf = false;
    m_keepAlive = true;
    m_http10 = false;
    m_headRequest = false;
}

template<typename Derived>
bool ConnectionImpl<Derived>::Fail(int error)
{
    if (m_error) return false;
    if (error == -EPROTO || error == -EOVERFLOW || error == -EMSGSIZE)
        FailRequest(error == -EMSGSIZE ? 431 : 400);
    m_error = error;
    m_phase = DONE;
    m_clientClose = true;
    return false;
}

template<typename Derived>
bool ConnectionImpl<Derived>::FailIo(int error)
{
    if (!m_error) m_error = error;
    m_phase = DONE;
    m_clientClose = true;
    return false;
}

template<typename Derived>
void ConnectionImpl<Derived>::Compact()
{
    assert(!m_headReplayActive && "validated request heads cannot require a refill");
    detail::ParserBuffer<Derived>::Compact();
}

template<typename Derived>
int ConnectionImpl<Derived>::RecvMore()
{
    assert(!m_headReplayActive && "validated request heads cannot require a refill");
    if (m_error) return m_error;
    int n = detail::ParserBuffer<Derived>::RecvMore();
    if (n == -EMSGSIZE) Fail(n);
    else if (n <= 0) FailIo(n == 0 ? -ECONNRESET : n);
    return n;
}

template<typename Derived>
bool ConnectionImpl<Derived>::Receive()
{
    Compact();
    return RecvMore() > 0;
}

template<typename Derived>
bool ConnectionImpl<Derived>::Ensure(size_t size)
{
    while (m_bufLen - m_parsePos < size) if (!Receive()) return false;
    return !m_error;
}

template<typename Derived>
bool ConnectionImpl<Derived>::ConsumeCrlf()
{
    if (!Ensure(2)) return false;
    if (Win()[m_parsePos] != '\r' || Win()[m_parsePos + 1] != '\n') return Fail(-EPROTO);
    m_parsePos += 2;
    return true;
}

// -------------------------------------------------------------------------------------
// Buffer management
// -------------------------------------------------------------------------------------

template<typename Derived>
bool ConnectionImpl<Derived>::RecvAborted() const
{
    auto* ctx = coop::GetCooperator() ? Self() : nullptr;
    if (!ctx) return false;
    if (!ctx->IsKilled() && ctx->DeadlineUs() != 0 && ctx->RemainingUs() <= 0)
        ctx->KillSelf(KillCause::Deadline);
    return ctx->IsKilled();
}

// -------------------------------------------------------------------------------------
// Framing enforcement
// -------------------------------------------------------------------------------------

namespace detail
{

// Reason phrase and body for the statuses a framing failure can answer with. 431 is not
// in the pre-compiled status table, so its phrase is supplied here rather than falling
// back to the status-class default.
//
struct ServerFailureText
{
    const char* reason;
    const char* body;
};

inline ServerFailureText ServerTextForFailure(int status)
{
    switch (status)
    {
        case 413: return { "Payload Too Large", "Payload Too Large\n" };
        case 431: return { "Request Header Fields Too Large",
                           "Request Header Fields Too Large\n" };
        default:  return { "Bad Request", "Bad Request\n" };
    }
}

} // namespace detail

// End the request: answer the peer once with `status` and make every later parse and
// response call a no-op. A request whose framing cannot be trusted has no safe partial
// interpretation — not the body prefix that did arrive, and not the bytes behind it.
//
template<typename Derived>
bool ConnectionImpl<Derived>::FailRequest(int status)
{
    if (m_parseError != 0) return false;

    m_phase                   = DONE;
    m_valueConsumed           = true;
    m_chunkedDone             = false;
    m_bodyRemaining           = 0;
    m_contentLength           = 0;
    m_keepAlive               = false;
    m_clientClose             = true;
    m_pendingContentLength    = false;
    m_pendingTransferEncoding = false;
    m_pendingConnection       = false;

    // A handler that already began a response owns the bytes on the wire; a status line
    // cannot be spliced into the middle of one. Its response is left truncated and the
    // connection closes, which is the only signal left to give.
    //
    if (m_options.errorResponse == ParserErrorResponse::Automatic &&
        !m_responseBegun && !m_sendError)
    {
        detail::ServerFailureText text = detail::ServerTextForFailure(status);
        size_t bodyLen = strlen(text.body);

        if (BeginResponse(status, text.reason)
            && AppendHeader("Content-Type", std::string_view("text/plain"))
            && AppendHeader("Content-Length", bodyLen)
            && EndHeaders())
        {
            if (!m_headRequest) SendRawBytes(text.body, bodyLen);
        }
    }

    m_parseError = status;
    if (!m_error) m_error = -EPROTO;
    return false;
}

// Header and trailer lines are charged against one cumulative budget. The recv buffer
// bounds a single line, but the parser compacts and refills as it scans, so without an
// explicit budget a peer can stream header bytes for as long as it likes.
//
template<typename Derived>
bool ConnectionImpl<Derived>::ChargeHeaderBytes(size_t bytes)
{
    if (bytes > m_options.maxHeaderBytes - m_headerBytes)
    {
        return FailRequest(431);
    }
    m_headerBytes += bytes;
    return true;
}

// Framing metadata is recognized incrementally in the very spans exposed to callers.
// Token matching retains only a mask and a saturating length, never an owning copy or
// a header-sized scratch buffer. Arbitrarily long unknown connection/transfer tokens
// therefore cost constant state.
//
template<typename Derived>
bool ConnectionImpl<Derived>::FinishHeaderToken()
{
    if (!m_tokenLength) return Fail(-EPROTO);
    bool chunked = (m_tokenMatches & 1) && m_tokenLength == 7;
    if (m_pendingTransferEncoding)
    {
        if (m_chunkedBody) return Fail(-EPROTO); // chunked must occur once, last
        m_chunkedBody = chunked;
        m_lastTokenChunked = chunked;
    }
    else
    {
        if ((m_tokenMatches & 2) && m_tokenLength == 5) m_clientClose = true;
        if ((m_tokenMatches & 4) && m_tokenLength == 10) m_keepAlive = true;
    }
    m_tokenLength = 0;
    m_tokenMatches = 7;
    return true;
}

template<typename Derived>
bool ConnectionImpl<Derived>::FeedHeaderValue(const char* data, size_t size, bool final)
{
    // Exact single-span common values need no token DFA. The equality itself checks
    // the whole grammar; fragmented values, lists and parameters use the same
    // incremental recognizer below. Trailing OWS is part of field syntax, not a token.
    //
    if (final && m_fieldState == 0 && (m_pendingConnection || m_pendingTransferEncoding))
    {
        size_t length = size;
        while (length && (data[length - 1] == ' ' || data[length - 1] == '\t')) --length;
        if (m_pendingConnection)
        {
            if (length == 10 && detail::EqualsLowerLiteral(data, "keep-alive"))
            {
                m_keepAlive = true;
                return true;
            }
            if (length == 5 && detail::EqualsLowerLiteral(data, "close"))
            {
                m_clientClose = true;
                return true;
            }
        }
        else if (length == 7 && detail::EqualsLowerLiteral(data, "chunked"))
        {
            if (m_chunkedBody) return Fail(-EPROTO);
            m_chunkedBody = true;
            return true;
        }
    }
    if (m_pendingContentLength)
    {
        for (size_t i = 0; i < size; ++i)
        {
            const char c = data[i];
            if (c >= '0' && c <= '9')
            {
                if (m_fieldState == 2) return Fail(-EPROTO);
                const uint64_t digit = c - '0';
                if (m_fieldNumber > (uint64_t(INT64_MAX) - digit) / 10)
                    return Fail(-EOVERFLOW);
                m_fieldNumber = m_fieldNumber * 10 + digit;
                m_fieldState = 1;
            }
            else if (c == ' ' || c == '\t')
            {
                if (m_fieldState == 1) m_fieldState = 2;
            }
            else if (c == ',' && m_fieldState)
            {
                if (m_contentLength >= 0 && uint64_t(m_contentLength) != m_fieldNumber)
                    return Fail(-EPROTO);
                m_contentLength = static_cast<int64_t>(m_fieldNumber);
                m_fieldNumber = 0;
                m_fieldState = 0;
            }
            else return Fail(-EPROTO);
        }
        if (final)
        {
            if (!m_fieldState) return Fail(-EPROTO);
            if (m_contentLength >= 0 && uint64_t(m_contentLength) != m_fieldNumber)
                return Fail(-EPROTO);
            m_contentLength = static_cast<int64_t>(m_fieldNumber);
        }
        return true;
    }
    if (!m_pendingTransferEncoding && !m_pendingConnection) return true;

    // 0 token start, 1 token, 2 after token; 3 parameter name start, 4 name,
    // 5 equals, 6 value start, 7 token value, 8 after parameter, 9 quoted, 10 escape.
    //
    for (size_t i = 0; i < size; ++i)
    {
        unsigned char c = static_cast<unsigned char>(data[i]);
        if (m_fieldState == 9)
        {
            if (c == '"') m_fieldState = 8;
            else if (c == '\\') m_fieldState = 10;
            continue;
        }
        if (m_fieldState == 10) { m_fieldState = 9; continue; }
        const bool ows = c == ' ' || c == '\t';
        if (m_fieldState == 0 || m_fieldState == 1)
        {
            if (detail::ServerToken(c))
            {
                static constexpr const char* tokens[] = {"chunked", "close", "keep-alive"};
                for (unsigned t = 0; t != 3; ++t)
                {
                    if ((m_tokenMatches & (1u << t)) &&
                        detail::ServerLower(c) != static_cast<unsigned char>(tokens[t][m_tokenLength]))
                        m_tokenMatches &= ~(1u << t);
                }
                if (m_tokenLength < 11) ++m_tokenLength;
                m_fieldState = 1;
                continue;
            }
            if (m_fieldState == 0)
            {
                if (ows || c == ',') continue; // recipients ignore empty list members
                return Fail(-EPROTO);
            }
            if (!FinishHeaderToken()) return false;
            m_fieldState = 2;
        }
        if (m_fieldState == 2 || m_fieldState == 8)
        {
            if (ows) continue;
            if (c == ',') { m_fieldState = 0; continue; }
            if (c == ';' && m_pendingTransferEncoding && !m_lastTokenChunked)
            {
                m_fieldState = 3;
                continue;
            }
            return Fail(-EPROTO);
        }
        if (m_fieldState == 3)
        {
            if (ows) continue;
            if (!detail::ServerToken(c)) return Fail(-EPROTO);
            m_fieldState = 4;
        }
        else if (m_fieldState == 4)
        {
            if (detail::ServerToken(c)) continue;
            if (ows) { m_fieldState = 5; continue; }
            if (c != '=') return Fail(-EPROTO);
            m_fieldState = 6;
        }
        else if (m_fieldState == 5)
        {
            if (ows) continue;
            if (c != '=') return Fail(-EPROTO);
            m_fieldState = 6;
        }
        else if (m_fieldState == 6)
        {
            if (ows) continue;
            if (c == '"') { m_fieldState = 9; continue; }
            if (!detail::ServerToken(c)) return Fail(-EPROTO);
            m_fieldState = 7;
        }
        else if (m_fieldState == 7)
        {
            if (detail::ServerToken(c)) continue;
            m_fieldState = 8;
            if (ows) continue;
            if (c == ';') { m_fieldState = 3; continue; }
            if (c == ',') { m_fieldState = 0; continue; }
            return Fail(-EPROTO);
        }
    }
    if (final)
    {
        if (m_fieldState == 1)
        {
            if (!FinishHeaderToken()) return false;
            m_fieldState = 2;
        }
        if (m_fieldState != 0 && m_fieldState != 2 && m_fieldState != 7 && m_fieldState != 8)
            return Fail(-EPROTO);
    }
    return true;
}

// Called once the blank line closing the header block has been consumed.
//
template<typename Derived>
bool ConnectionImpl<Derived>::FinishHeaders()
{
    // Content-Length and Transfer-Encoding are two different answers to "where does this
    // body end". Accepting both lets two readers of the same bytes disagree about the
    // message boundary, and the trailing bytes then become a request nobody sent
    // (RFC 9112 6.3). There is no reading that is safe to guess at.
    //
    if (!m_http10 && !m_hostSeen) return FailRequest(400);
    if (m_contentLength >= 0 && m_haveTransferEncoding)
    {
        return FailRequest(400);
    }
    if (m_haveTransferEncoding && !m_chunkedBody) return Fail(-EPROTO);
    m_haveContentLength = m_contentLength >= 0;
    m_phase = BODY;
    if (!m_chunkedBody)
    {
        m_bodyRemaining = m_contentLength > 0 ? static_cast<size_t>(m_contentLength) : 0;
        if (!m_bodyRemaining) m_phase = DONE;
    }
    if (m_headReplayActive && !m_headValidating) RestoreHeadTail();
    return true;
}

template<typename Derived>
void ConnectionImpl<Derived>::RestoreHeadTail()
{
    this->m_winBase = m_headTailBase;
    m_bufLen = m_headTailLength;
    m_parsePos = m_headTailPosition;
    ++m_bufEpoch;
    m_headReplayActive = false;
    std::vector<char>().swap(m_headReplay);
}

template<typename Derived>
const RequestHead* ConnectionImpl<Derived>::InspectRequestHead(size_t maxBytes)
{
    if (m_headReady) return m_headReleased ? nullptr : &m_head;
    if (m_error || m_noBodyRejected) return nullptr;
    const bool parsedLine = m_requestLineParsed;
    if (m_phase != REQUEST_LINE &&
        (m_phase != ARGS || m_requestLineEpoch != m_bufEpoch)) return nullptr;
    if (parsedLine)
    {
        const char* cursor = m_requestLine.query.data() ? m_requestLine.query.data()
                            : m_requestLine.path.data() + m_requestLine.path.size();
        if (m_parsePos != static_cast<size_t>(cursor - Win())) return nullptr;
    }
    if (RecvAborted()) { FailIo(-ECANCELED); return nullptr; }
    const bool priorClose = m_clientClose;

    struct PolicyGuard
    {
        ParserErrorResponse& policy;
        ParserErrorResponse saved;
        ~PolicyGuard() { policy = saved; }
    } guard{m_options.errorResponse, m_options.errorResponse};
    m_options.errorResponse = ParserErrorResponse::Automatic;

    // Capture only the head. Recv may already have buffered body/pipelined bytes;
    // retain that original parse window rather than copying or interpreting its tail.
    //
    if (parsedLine) m_parsePos = m_requestLine.method.data() - Win();
    if (maxBytes > m_headBytes.max_size()) { FailRequest(431); return nullptr; }
    try
    {
        // Geometric growth follows actual bytes, rather than charging every short
        // request for the entire configured cap.
        m_headBytes.reserve(std::min(maxBytes, size_t(256)));
        unsigned ending = 0;
        static constexpr char delimiter[] = "\r\n\r\n";
        auto* running = coop::GetCooperator() ? Self() : nullptr;
        io::detail::YieldBudget budget(running);
        while (ending != 4)
        {
            if (m_headBytes.size() == maxBytes) { FailRequest(431); return nullptr; }
            if (m_parsePos == m_bufLen && !Receive()) return nullptr;
            char c = Win()[m_parsePos++];
            if (m_headBytes.size() == m_headBytes.capacity())
                m_headBytes.reserve(std::min(maxBytes, m_headBytes.capacity() +
                                                        m_headBytes.capacity() / 2 + 1));
            m_headBytes.push_back(c);
            ending = c == delimiter[ending] ? ending + 1 : c == '\r' ? 1 : 0;
            if (running) budget.Charge(1);
            if ((m_headBytes.size() & 4095) == 0 && RecvAborted())
            {
                FailIo(-ECANCELED);
                return nullptr;
            }
        }

        m_headTailBase = this->m_winBase;
        m_headTailLength = m_bufLen;
        m_headTailPosition = m_parsePos;
        m_headReplay = m_headBytes;
        m_headHeaders.reserve(std::min(m_options.maxHeaderCount, m_headBytes.size() / 4));
        this->m_winBase = m_headReplay.data();
        m_bufLen = m_headReplay.size();
        m_parsePos = 0;
        ++m_bufEpoch;
        m_headReplayActive = true;
        m_headValidating = true;
        ResetRequestParser();

        // The normal parser validates grammar, budgets and ambiguous framing before
        // admission. Map its views to the untouched snapshot before tokenization.
        //
        auto raw = [&](std::string_view view)
        {
            if (!view.data()) return std::string_view{};
            return std::string_view(m_headBytes.data() + (view.data() - m_headReplay.data()),
                                    view.size());
        };
        auto* line = GetRequestLine();
        if (!line) { RestoreHeadTail(); return nullptr; }
        m_head = {raw(line->method), raw(line->version), raw(line->path),
                  raw(line->query), raw(line->target), {}};
        while (auto* name = NextHeaderName())
        {
            auto* value = ReadHeaderValue();
            if (!value || !value->complete) { RestoreHeadTail(); return nullptr; }
            std::string_view text(static_cast<const char*>(value->data), value->size);
            m_headHeaders.push_back({raw(name), raw(text)});
        }
        if (m_error || m_phase < BODY) { RestoreHeadTail(); return nullptr; }
        m_head.headers = m_headHeaders;

        // Replay is ordinary parser input: callers still see every query argument and
        // header, and FinishHeaders restores exactly the saved body/pipeline window.
        //
        std::copy(m_headBytes.begin(), m_headBytes.end(), m_headReplay.begin());
        m_parsePos = 0;
        ++m_bufEpoch;
        ResetRequestParser();
        m_headValidating = false;
        m_clientClose = priorClose;
        m_headReady = true;
        if (parsedLine) GetRequestLine();
        return &m_head;
    }
    catch (const std::bad_alloc&)
    {
        if (m_headReplayActive) RestoreHeadTail();
        RejectRequest(503);
        return nullptr;
    }
}

template<typename Derived>
void ConnectionImpl<Derived>::ReleaseRequestHead()
{
    if (!m_headReady) return;
    m_headReleased = true;
    m_head = {};
    std::vector<char>().swap(m_headBytes);
    std::vector<RequestHeader>().swap(m_headHeaders);
}

template<typename Derived>
bool ConnectionImpl<Derived>::RejectRequest(int status, bool responseStarted)
{
    if (m_noBodyRejected) return m_responseBegun && !m_sendError;
    ForceClose();
    if (status < 400 || status > 599) status = 500;
    if (responseStarted) m_responseBegun = true;
    bool sent = !m_sendError;
    if (!m_responseBegun)
        sent = Send(status, "text/plain", std::string_view(response::DefaultReason(status)));
    if (!sent) m_sendError = true;
    m_noBodyRejected = true;
    if (!m_error) m_error = -ECONNABORTED;
    m_phase = DONE;
    return sent;
}

// -------------------------------------------------------------------------------------
// Phase 1: Request line
// -------------------------------------------------------------------------------------

template<typename Derived>
RequestLine* ConnectionImpl<Derived>::GetRequestLine()
{
    if (m_error) return nullptr;
    if (m_requestLineParsed)
    {
        if (m_requestLine.method.empty())
        {
            return nullptr;
        }

        // The memoized views point into recv-buffer bytes that Compact() has since
        // discarded — serving them would read reused memory. Callers must copy what
        // they need before header/body parsing (see connection.h).
        //
        if (m_requestLineEpoch != m_bufEpoch)
        {
            assert(false && "RequestLine views invalidated by parsing — "
                            "copy method/path/target before parsing headers");
            return nullptr;
        }
        return &m_requestLine;
    }
    m_requestLineParsed = true;

    while (true)
    {
        char* base = Win();
        size_t avail = m_bufLen > m_parsePos ? m_bufLen - m_parsePos : 0;

        // Single-pass request-line fast path: classify method and request-target directly
        // over the buffered window, verifying the trailing "HTTP/1.x\r\n" literal in place.
        // Incomplete or malformed lines fall through to the CR framing check below so
        // truncated streams still wait for more bytes before reporting -EPROTO.
        //
        size_t crChecked = 0;
        if (avail >= 14)
        {
            char* p = base + m_parsePos;
            size_t methodLen = detail::ScanTokenChars(p, avail);
            if (methodLen == avail)
            {
                Compact();
                if (RecvMore() <= 0) return nullptr;
                continue;
            }
            crChecked = methodLen;
            if (methodLen > 0 && p[methodLen] == ' ')
            {
                char* targetStart = p + methodLen + 1;
                size_t rem = avail - methodLen - 1;
                size_t pathLen = detail::ScanPathChars(targetStart, rem);
                crChecked = static_cast<size_t>((targetStart + pathLen) - p);
                char* targetEnd = nullptr;
                char* queryStart = nullptr;
                if (pathLen > 0 && pathLen < rem && targetStart[pathLen] == ' ')
                {
                    targetEnd = targetStart + pathLen;
                }
                else if (pathLen < rem && targetStart[pathLen] == '?')
                {
                    queryStart = targetStart + pathLen + 1;
                    size_t qRem = rem - pathLen - 1;
                    size_t queryLen = detail::ScanTargetChars(queryStart, qRem);
                    crChecked = static_cast<size_t>((queryStart + queryLen) - p);
                    if (queryLen < qRem && queryStart[queryLen] == ' ')
                    {
                        targetEnd = queryStart + queryLen;
                    }
                }
                if (targetEnd)
                {
                    crChecked = static_cast<size_t>((targetEnd + 1) - p);
                    if (static_cast<size_t>((base + m_bufLen) - targetEnd) >= 11)
                    {
                        char* ver = targetEnd + 1;
                        if (memcmp(ver, "HTTP/1.", 7) == 0 &&
                            (ver[7] == '1' || ver[7] == '0') &&
                            ver[8] == '\r' && ver[9] == '\n')
                        {
                            m_requestLine.method = std::string_view(p, methodLen);
                            m_headRequest = methodLen == 4 && memcmp(p, "HEAD", 4) == 0;
                            m_requestLine.version = std::string_view(ver, 8);
                            m_http10 = ver[7] == '0';
                            m_keepAlive = ver[7] == '1';
                            m_requestLine.path = std::string_view(targetStart, pathLen);
                            if (queryStart)
                            {
                                m_requestLine.query = std::string_view(
                                    queryStart, static_cast<size_t>(targetEnd - queryStart));
                                m_requestLine.target = std::string_view(
                                    targetStart, static_cast<size_t>(targetEnd - targetStart));
                                m_parsePos = static_cast<size_t>(queryStart - base);
                            }
                            else
                            {
                                m_requestLine.query = {};
                                m_requestLine.target = m_requestLine.path;
                                m_parsePos = static_cast<size_t>(targetEnd - base);
                            }
                            m_requestLineEpoch = m_bufEpoch;
                            m_phase = ARGS;
                            return &m_requestLine;
                        }
                    }
                }
            }
        }

        char* cr = avail > crChecked
            ? detail::FindByte(base + m_parsePos + crChecked, avail - crChecked, '\r')
            : nullptr;

        if (cr && cr + 1 < base + m_bufLen)
        {
            // A bare CR does not end a line. Waiting for more data would spin until the
            // peer disconnected, so the request line is simply malformed.
            //
            if (cr[1] != '\n') { Fail(-EPROTO); return nullptr; }

            if (!ParseRequestLine()) return nullptr;
            m_requestLineEpoch = m_bufEpoch;
            m_phase = ARGS;
            return &m_requestLine;
        }

        Compact();
        if (RecvMore() <= 0) return nullptr;
    }
}

template<typename Derived>
bool ConnectionImpl<Derived>::ParseRequestLine()
{
    char* base = Win();
    char* p = base + m_parsePos;
    char* end = detail::FindByte(p, m_bufLen - m_parsePos, '\r');
    if (!end) return Fail(-EPROTO);

    // Scan and validate method token up to the first space in a single pass.
    //
    size_t lineRemaining = static_cast<size_t>(end - p);
    size_t methodLen = detail::ScanTokenChars(p, lineRemaining);
    if (methodLen == 0 || methodLen == lineRemaining || p[methodLen] != ' ')
    {
        return Fail(-EPROTO);
    }
    m_requestLine.method = std::string_view(p, methodLen);
    m_headRequest = m_requestLine.method == "HEAD";
    p += methodLen + 1;
    size_t pathStart = static_cast<size_t>(p - base);

    size_t targetAvail = static_cast<size_t>(end - p);
    char* targetEnd = detail::FindByte(p, targetAvail, ' ');
    if (!targetEnd || targetEnd == p) return Fail(-EPROTO);
    std::string_view version(targetEnd + 1, static_cast<size_t>(end - targetEnd - 1));
    if (version != "HTTP/1.1" && version != "HTTP/1.0") return Fail(-EPROTO);
    m_requestLine.version = version;
    m_http10 = version == "HTTP/1.0";
    m_keepAlive = version == "HTTP/1.1";

    size_t targetLen = static_cast<size_t>(targetEnd - p);
    size_t pathLen = detail::ScanPathChars(p, targetLen);
    if (pathLen < targetLen && p[pathLen] == '?')
    {
        char* queryPtr = p + pathLen + 1;
        size_t queryLen = targetLen - pathLen - 1;
        if (detail::ScanTargetChars(queryPtr, queryLen) != queryLen) return Fail(-EPROTO);
        m_requestLine.path = std::string_view(p, pathLen);
        m_requestLine.query = std::string_view(queryPtr, queryLen);
        m_requestLine.target = std::string_view(p, targetLen);
        m_parsePos = pathStart + pathLen + 1;
        return true;
    }
    if (pathLen != targetLen) return Fail(-EPROTO);

    m_requestLine.path = std::string_view(p, pathLen);
    m_requestLine.query = {};
    m_requestLine.target = m_requestLine.path;
    m_parsePos = pathStart + pathLen;
    return true;
}

// -------------------------------------------------------------------------------------
// Phase advancement
// -------------------------------------------------------------------------------------

template<typename Derived>
bool ConnectionImpl<Derived>::AdvanceToPhase(Phase target)
{
    while (m_phase < target)
    {
        Phase before = m_phase;
        switch (m_phase)
        {
            case REQUEST_LINE:
                if (!GetRequestLine()) return false;
                break;

            case ARGS:
                SkipArgs();
                break;

            case HEADERS:
                SkipHeaders();
                break;

            case BODY:
                SkipBody();
                break;

            case DONE:
                return false;
        }

        // A skip step that made no progress hit EOF/error mid-phase (e.g. the peer
        // closed while the header block was incomplete). Without this, the phase never
        // advances and the loop spins on recv-returns-EOF. Treat it as terminal.
        //
        if (m_phase == before)
        {
            m_phase = DONE;
            return false;
        }
    }
    return true;
}

template<typename Derived>
void ConnectionImpl<Derived>::SkipToHeaders()
{
    while (true)
    {
        size_t avail = m_bufLen - m_parsePos;
        char* nl = avail > 0
            ? detail::FindByte(Win() + m_parsePos, avail, '\n')
            : nullptr;

        if (nl)
        {
            m_parsePos = (nl - Win()) + 1;
            m_phase = HEADERS;
            m_valueConsumed = true;
            return;
        }

        Compact();
        if (RecvMore() <= 0)
        {
            m_phase = DONE;
            return;
        }
    }
}

// -------------------------------------------------------------------------------------
// Phase 2: GET args (query string)
// -------------------------------------------------------------------------------------

template<typename Derived>
const char* ConnectionImpl<Derived>::NextArgName()
{
    if (m_phase < ARGS)
    {
        if (!AdvanceToPhase(ARGS)) return nullptr;
    }
    if (m_phase > ARGS) return nullptr;

    if (!m_valueConsumed)
    {
        SkipArgValue();
    }

    if (m_parsePos >= m_bufLen || Win()[m_parsePos] == ' ' || Win()[m_parsePos] == '\r')
    {
        SkipToHeaders();
        return nullptr;
    }

    size_t nameStart = m_parsePos;

    while (true)
    {
        for (size_t i = (nameStart == m_parsePos ? m_parsePos : m_parsePos); i < m_bufLen; i++)
        {
            char c = Win()[i];
            if (c == '=' || c == '&' || c == ' ' || c == '\r')
            {
                m_requestLineEpoch = m_bufEpoch - 1; // raw target/query now change in place
                Win()[i] = '\0';
                const char* name = Win() +nameStart;
                m_parsePos = i;

                if (c == '=')
                {
                    m_parsePos++;
                    m_valueConsumed = false;
                }
                else
                {
                    if (c == '&') m_parsePos++;
                    else SkipToHeaders();
                    m_valueConsumed = true;
                }

                return name;
            }
        }

        Compact();
        nameStart = m_parsePos;
        if (RecvMore() <= 0) return nullptr;
    }
}

template<typename Derived>
Chunk* ConnectionImpl<Derived>::ReadArgValue()
{
    if (m_valueConsumed) return nullptr;

    size_t valueStart = m_parsePos;

    for (size_t i = m_parsePos; i < m_bufLen; i++)
    {
        char c = Win()[i];
        if (c == '&' || c == ' ' || c == '\r')
        {
            m_chunk.data = Win() +valueStart;
            m_chunk.size = i - valueStart;
            m_chunk.complete = true;

            m_parsePos = i;
            if (c == '&') m_parsePos++;
            m_valueConsumed = true;
            return &m_chunk;
        }
    }

    size_t available = m_bufLen - valueStart;
    if (available > 0)
    {
        m_chunk.data = Win() +valueStart;
        m_chunk.size = available;
        m_chunk.complete = false;

        m_parsePos = m_bufLen;
        return &m_chunk;
    }

    if (RecvMore() <= 0)
    {
        m_valueConsumed = true;
        return nullptr;
    }

    return ReadArgValue();
}

template<typename Derived>
void ConnectionImpl<Derived>::SkipArgValue()
{
    if (m_valueConsumed) return;

    while (true)
    {
        for (size_t i = m_parsePos; i < m_bufLen; i++)
        {
            char c = Win()[i];
            if (c == '&' || c == ' ' || c == '\r')
            {
                m_parsePos = i;
                if (c == '&') m_parsePos++;
                m_valueConsumed = true;
                return;
            }
        }

        Compact();
        if (RecvMore() <= 0)
        {
            m_valueConsumed = true;
            return;
        }
    }
}

template<typename Derived>
void ConnectionImpl<Derived>::SkipArgs()
{
    if (m_phase < ARGS)
    {
        if (!AdvanceToPhase(ARGS)) return;
    }
    if (m_phase != ARGS) return;

    SkipToHeaders();
}

// -------------------------------------------------------------------------------------
// Phase 3: Headers
// -------------------------------------------------------------------------------------

template<typename Derived>
const char* ConnectionImpl<Derived>::NextHeaderName()
{
    if (m_phase < HEADERS && !AdvanceToPhase(HEADERS)) return nullptr;
    if (m_phase != HEADERS || m_error) return nullptr;
    if (!m_valueConsumed) SkipHeaderValue();
    if (m_error) return nullptr;
    if (!Ensure(2)) return nullptr;
    if (Win()[m_parsePos] == '\r')
    {
        if (!ConsumeCrlf()) return nullptr;
        FinishHeaders();
        return nullptr;
    }
    if (m_headerCount == m_options.maxHeaderCount) { FailRequest(431); return nullptr; }
    ++m_headerCount;
    while (true)
    {
        char* start = Win() + m_parsePos;
        size_t available = m_bufLen - m_parsePos;
        const size_t length = detail::ScanTokenChars(start, available);
        if (length == available)
        {
            if (!Receive()) return nullptr;
            continue;
        }
        if (length == 0 || start[length] != ':')
        {
            Fail(-EPROTO);
            return nullptr;
        }
        char* colon = start + length;
        m_pendingContentLength = length == 14 &&
            detail::EqualsLowerLiteral(start, "content-length");
        m_pendingTransferEncoding = length == 17 &&
            detail::EqualsLowerLiteral(start, "transfer-encoding");
        m_pendingConnection = length == 10 &&
            detail::EqualsLowerLiteral(start, "connection");
        if (length == 4 && detail::EqualsLowerLiteral(start, "host"))
        {
            if (m_hostSeen) { FailRequest(400); return nullptr; }
            m_hostSeen = true;
        }
        // An empty coding list is still Transfer-Encoding framing metadata.
        // Record field presence independently of successful token recognition.
        //
        if (m_pendingTransferEncoding) m_haveTransferEncoding = true;
        if (!ChargeHeaderBytes(length + 3)) return nullptr;
        *colon = '\0';
        m_parsePos += length + 1;
        if (m_pendingContentLength)
        {
            m_fieldNumber = 0;
            m_fieldState = 0;
        }
        else if (m_pendingTransferEncoding || m_pendingConnection)
        {
            m_fieldState = 0;
            m_tokenLength = 0;
            m_tokenMatches = 7;
            m_lastTokenChunked = false;
        }
        m_valueConsumed = false;
        m_valueStarted = false;
        return start;
    }
}

template<typename Derived>
Chunk* ConnectionImpl<Derived>::ReadHeaderValue()
{
    if (m_headerOwsReturned)
    {
        // The previously returned view expires at this pull.
        std::vector<char>().swap(m_headerOws);
        m_headerOwsReturned = false;
    }
    if (m_valueConsumed || m_error) return nullptr;
    auto holdOws = [&](const char* data, size_t size)
    {
        if (!size) return true;
        try
        {
            // These bytes have already been charged to the cumulative wire budget.
            // Grow geometrically without reserving beyond that configured budget.
            const size_t limit = std::min(m_options.maxHeaderBytes, m_headerOws.max_size());
            if (size > limit - m_headerOws.size()) throw std::length_error("header OWS");
            const size_t required = m_headerOws.size() + size;
            if (required > m_headerOws.capacity())
            {
                const size_t capacity = m_headerOws.capacity();
                const size_t growth = std::min(limit - capacity, capacity / 2 + 1);
                m_headerOws.reserve(std::max(required, capacity + growth));
            }
            m_headerOws.insert(m_headerOws.end(), data, data + size);
            return true;
        }
        catch (const std::bad_alloc&) { RejectRequest(503); return false; }
        catch (const std::length_error&) { RejectRequest(503); return false; }
    };
    while (true)
    {
        if (m_parsePos == m_bufLen && !Receive()) return nullptr;
        if (!m_valueStarted)
        {
            while (m_parsePos < m_bufLen && detail::ServerOws(Win()[m_parsePos]))
            {
                if (!ChargeHeaderBytes(1)) return nullptr;
                ++m_parsePos;
            }
            if (m_parsePos == m_bufLen) continue;
            m_valueStarted = true;
        }
        if (!m_headerOws.empty())
        {
            size_t end = m_parsePos;
            while (end < m_bufLen && detail::ServerOws(Win()[end])) ++end;
            const size_t size = end - m_parsePos;
            if (!ChargeHeaderBytes(size) ||
                !FeedHeaderValue(Win() + m_parsePos, size, false) ||
                !holdOws(Win() + m_parsePos, size)) return nullptr;
            m_parsePos = end;
            if (end == m_bufLen) continue;
            if (Win()[end] != '\r')
            {
                // A following value byte proves this is interior whitespace. Return
                // it separately without consuming that byte or feeding the wire twice.
                m_chunk = {m_headerOws.data(), m_headerOws.size(), false};
                m_headerOwsReturned = true;
                return &m_chunk;
            }
        }
        size_t start = m_parsePos;
        size_t end = start + detail::ScanValueChars(Win() + start, m_bufLen - start);
        if (end < m_bufLen && Win()[end] != '\r')
        {
            Fail(-EPROTO);
            return nullptr;
        }
        const bool haveCrlf = end + 1 < m_bufLen;
        if (end < m_bufLen && haveCrlf && Win()[end + 1] != '\n')
        {
            Fail(-EPROTO);
            return nullptr;
        }
        if (end == start && !haveCrlf)
        {
            if (!Receive()) return nullptr;
            continue;
        }
        // Framing validation and budgets always use the original wire value. Only the
        // borrowed application view omits leading/trailing OWS (RFC 9110 section 5.5).
        if (!ChargeHeaderBytes(end - start)) return nullptr;
        if (!FeedHeaderValue(Win() + start, end - start, haveCrlf)) return nullptr;
        size_t valueEnd = end;
        while (valueEnd > start && detail::ServerOws(Win()[valueEnd - 1])) --valueEnd;
        m_parsePos = end;
        if (haveCrlf)
        {
            std::vector<char>().swap(m_headerOws);
            m_parsePos += 2;
            m_valueConsumed = true;
        }
        else if (!holdOws(Win() + valueEnd, end - valueEnd)) return nullptr;
        if (!haveCrlf && valueEnd == start) continue;
        // Never refill after forming a view, including when CRLF is split. A suffix
        // that might be trailing OWS is withheld until the next bytes settle it.
        m_chunk = {Win() + start, valueEnd - start, haveCrlf};
        return &m_chunk;
    }
}

template<typename Derived>
void ConnectionImpl<Derived>::SkipHeaderValue()
{
    if (m_valueConsumed) return;

    // Skipping is reading and discarding: the same CRLF discipline, the same budget, and
    // the same capture of the values that decide the body's framing.
    //
    while (true)
    {
        Chunk* c = ReadHeaderValue();
        if (!c || c->complete) break;
    }
}

template<typename Derived>
void ConnectionImpl<Derived>::SkipHeaders()
{
    if (m_phase < HEADERS)
    {
        if (!AdvanceToPhase(HEADERS)) return;
    }
    if (m_phase != HEADERS) return;

    while (NextHeaderName() != nullptr)
    {
        SkipHeaderValue();
    }
}

// -------------------------------------------------------------------------------------
// Phase 4: Body
// -------------------------------------------------------------------------------------

template<typename Derived>
int64_t ConnectionImpl<Derived>::ContentLength()
{
    // Later fields can contradict an earlier length. Report only validated metadata,
    // preserving absence independently of the request's implicit empty body.
    //
    if (m_phase < BODY) AdvanceToPhase(BODY);
    return m_error ? -1 : m_contentLength;
}

template<typename Derived>
bool ConnectionImpl<Derived>::RequireNoBody()
{
    if (m_error) return false;

    // Explicit admission owns the refusal, including malformed framing discovered while
    // parsing headers. Restore caller policy afterwards; a refusal remains terminal.
    //
    auto policy = m_options.errorResponse;
    m_options.errorResponse = ParserErrorResponse::Automatic;
    bool accepted = (m_phase >= BODY || AdvanceToPhase(BODY)) && !m_error;
    if (accepted && (m_contentLength > 0 || m_haveTransferEncoding))
        accepted = FailRequest(400);
    m_options.errorResponse = policy;

    if (!accepted) m_noBodyRejected = true;
    return accepted;
}

template<typename Derived>
BodyResult ConnectionImpl<Derived>::NextBody()
{
    Chunk* chunk = ReadBody();
    return {chunk, m_error};
}

template<typename Derived>
Chunk* ConnectionImpl<Derived>::ReadBody()
{
    if (m_error) return nullptr;
    if (m_phase == DONE) return nullptr;
    if (m_phase == BODY && !m_chunkedBody && !m_bodyRemaining)
    {
        m_phase = DONE;
        return nullptr;
    }
    if (RecvAborted()) { FailIo(-ECANCELED); return nullptr; }
    if (m_phase < BODY && !AdvanceToPhase(BODY)) return nullptr;
    if (m_phase != BODY) return nullptr;
    if (m_chunkedBody) return ReadChunkedBody();
    if (!m_bodyRemaining) { m_phase = DONE; return nullptr; }
    if (m_parsePos == m_bufLen && !Receive()) return nullptr;
    size_t size = std::min(m_bufLen - m_parsePos, m_bodyRemaining);
    m_chunk = {Win() + m_parsePos, size, size == m_bodyRemaining};
    m_parsePos += size;
    m_bodyRemaining -= size;
    if (!m_bodyRemaining) m_phase = DONE;
    return &m_chunk;
}

// Disk writes are explicit caller-requested work. Keep their errno instead of masking
// a failed sink as a successful/truncated response.
//
inline int ServerWriteAllToFile(io::Descriptor& file, const void* data, size_t size, off_t offset)
{
    auto* p = static_cast<const char*>(data);
    while (size)
    {
        int n = io::WriteKill(file, p, size, static_cast<uint64_t>(offset));
        if (n <= 0) return n < 0 ? n : -EIO;
        p += n;
        offset += n;
        size -= n;
    }
    return 0;
}

template<typename Derived>
int64_t ConnectionImpl<Derived>::ReadBodyToFile(int fileFd, off_t offset)
{
    if (m_error) return m_error;
    if (offset < 0) return -EINVAL;
    if (m_phase == DONE) return 0;
    if (m_phase == BODY && !m_chunkedBody && !m_bodyRemaining)
    {
        m_phase = DONE;
        return 0;
    }
    if (RecvAborted()) { FailIo(-ECANCELED); return m_error; }
    if (m_phase < BODY && !AdvanceToPhase(BODY)) return m_error;
    if (m_phase != BODY) return 0;
    auto& desc = m_desc;
    io::Descriptor file(io::borrowed, fileFd, desc.m_ring);
    int64_t total = 0;

    // Only a fixed-length body permits bounding a kernel splice away from the next
    // response. A recv source already owns the socket stream, so it must be drained
    // through its borrowed windows. TLS and chunked framing use the same pull path.
    //
    if constexpr (Derived::kSpliceable)
    {
        if (!m_chunkedBody && !this->m_source)
        {
            if (m_bodyRemaining > uint64_t(INT64_MAX - offset)) return -EOVERFLOW;
            size_t buffered = std::min(m_bufLen - m_parsePos, m_bodyRemaining);
            if (buffered)
            {
                int error = ServerWriteAllToFile(file, Win() + m_parsePos, buffered, offset);
                if (error) { FailIo(error); return error; }
                m_parsePos += buffered;
                m_bodyRemaining -= buffered;
                total += buffered;
            }
            if (m_bodyRemaining)
            {
                io::PipeLease pipe(desc.m_ring->GetPipePool());
                if (!pipe) { FailIo(-EMFILE); return m_error; }
                io::detail::YieldBudget budget(coop::GetCooperator() ? Self() : nullptr);
                while (m_bodyRemaining)
                {
                    if (RecvAborted()) { FailIo(-ECANCELED); return m_error; }
                    int n = io::SpliceToFileKill(desc, fileFd, offset + total,
                                                pipe.Fds(), m_bodyRemaining);
                    if (n <= 0)
                    {
                        pipe.MarkDirty();
                        FailIo(n == 0 ? -ECONNRESET : n);
                        return m_error;
                    }
                    total += n;
                    m_bodyRemaining -= n;
                    if (m_bodyRemaining) budget.Charge(static_cast<size_t>(n));
                }
            }
            m_phase = DONE;
            return total;
        }
    }
    while (auto* chunk = ReadBody())
    {
        if (chunk->size > uint64_t(INT64_MAX - offset - total))
        {
            FailIo(-EOVERFLOW);
            return m_error;
        }
        int error = ServerWriteAllToFile(file, chunk->data, chunk->size, offset + total);
        if (error) { FailIo(error); return error; }
        total += chunk->size;
    }
    return m_error ? m_error : total;
}
template<typename Derived>
bool ConnectionImpl<Derived>::SkipBody()
{
    while (ReadBody()) {}
    return Complete();
}

// -------------------------------------------------------------------------------------
// Chunked body parsing
// -------------------------------------------------------------------------------------

template<typename Derived>
Chunk* ConnectionImpl<Derived>::ReadChunkedBody()
{
    if (m_needChunkCrlf)
    {
        if (!ConsumeCrlf()) return nullptr;
        m_needChunkCrlf = false;
    }
    if (!m_bodyRemaining)
    {
        size_t size = 0;
        bool digits = false;
        bool extension = false;
        // 0 semicolon, 1 name start, 2 name, 3 after name, 4 value start,
        // 5 token value, 6 after value, 7 quoted value, 8 quoted escape.
        uint8_t extensionState = 0;
        while (true)
        {
            if (!Ensure(1)) return nullptr;
            unsigned char c = static_cast<unsigned char>(Win()[m_parsePos]);
            if (c == '\r')
            {
                if (!digits || (extension && extensionState != 2 && extensionState != 3 &&
                                extensionState != 5 && extensionState != 6) || !ConsumeCrlf())
                {
                    if (!m_error) Fail(-EPROTO);
                    return nullptr;
                }
                break;
            }
            ++m_parsePos;
            if (!extension && digits && (c == ';' || c == ' ' || c == '\t'))
                extension = true;
            if (extension)
            {
                const bool ows = c == ' ' || c == '\t';
                if (!detail::ServerValueChar(c)) { Fail(-EPROTO); return nullptr; }
                if (extensionState == 7)
                {
                    if (c == '"') extensionState = 6;
                    else if (c == '\\') extensionState = 8;
                    continue;
                }
                if (extensionState == 8) { extensionState = 7; continue; }
                if (extensionState == 0 || extensionState == 3 || extensionState == 6)
                {
                    if (ows) continue;
                    if (c == ';') { extensionState = 1; continue; }
                    if (extensionState == 3 && c == '=') { extensionState = 4; continue; }
                    Fail(-EPROTO);
                    return nullptr;
                }
                if (extensionState == 1)
                {
                    if (ows) continue;
                    if (detail::ServerToken(c)) { extensionState = 2; continue; }
                }
                else if (extensionState == 2)
                {
                    if (detail::ServerToken(c)) continue;
                    if (ows) { extensionState = 3; continue; }
                    if (c == '=') { extensionState = 4; continue; }
                    if (c == ';') { extensionState = 1; continue; }
                }
                else if (extensionState == 4)
                {
                    if (ows) continue;
                    if (c == '"') { extensionState = 7; continue; }
                    if (detail::ServerToken(c)) { extensionState = 5; continue; }
                }
                else if (extensionState == 5)
                {
                    if (detail::ServerToken(c)) continue;
                    if (ows) { extensionState = 6; continue; }
                    if (c == ';') { extensionState = 1; continue; }
                }
                Fail(-EPROTO);
                return nullptr;
            }
            int digit = c >= '0' && c <= '9' ? c - '0' :
                        c >= 'a' && c <= 'f' ? c - 'a' + 10 :
                        c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (digit < 0) { Fail(-EPROTO); return nullptr; }
            if (size > (std::numeric_limits<size_t>::max() - digit) / 16)
            {
                Fail(-EOVERFLOW);
                return nullptr;
            }
            digits = true;
            size = size * 16 + digit;
        }
        if (size > m_options.maxChunkSize) { FailRequest(413); return nullptr; }
        if (!size)
        {
            // Trailers are framing, not response headers. Validate and consume them
            // without storing them or allowing them to alter the selected framing.
            // Each line streams, so the caller's buffer size is not a trailer limit.
            //
            while (true)
            {
                if (!Ensure(1)) return nullptr;
                if (Win()[m_parsePos] == '\r')
                {
                    if (!ConsumeCrlf()) return nullptr;
                    m_chunkedDone = true;
                    m_phase = DONE;
                    return nullptr;
                }
                if (m_headerCount == m_options.maxHeaderCount) { FailRequest(431); return nullptr; }
                ++m_headerCount;
                if (!ChargeHeaderBytes(2)) return nullptr;
                bool name = true;
                bool haveName = false;
                while (true)
                {
                    size_t avail = std::min(m_bufLen - m_parsePos,
                                            m_options.maxHeaderBytes - m_headerBytes);
                    if (avail > 0)
                    {
                        size_t run = name
                            ? detail::ScanTokenChars(Win() + m_parsePos, avail)
                            : detail::ScanValueChars(Win() + m_parsePos, avail);
                        if (run > 0)
                        {
                            if (name) haveName = true;
                            m_parsePos += run;
                            m_headerBytes += run;
                        }
                    }
                    if (!Ensure(1)) return nullptr;
                    unsigned char c = static_cast<unsigned char>(Win()[m_parsePos]);
                    if (c == '\r')
                    {
                        if (name || !ConsumeCrlf())
                        {
                            if (!m_error) Fail(-EPROTO);
                            return nullptr;
                        }
                        break;
                    }
                    ++m_parsePos;
                    if (!ChargeHeaderBytes(1)) return nullptr;
                    if (name)
                    {
                        if (c == ':' && haveName) name = false;
                        else if (detail::ServerToken(c)) haveName = true;
                        else { Fail(-EPROTO); return nullptr; }
                    }
                    else if (!detail::ServerValueChar(c)) { Fail(-EPROTO); return nullptr; }
                }
            }
        }
        m_bodyRemaining = size;
    }
    if (m_parsePos == m_bufLen && !Receive()) return nullptr;
    size_t size = std::min(m_bufLen - m_parsePos, m_bodyRemaining);
    m_chunk = {Win() + m_parsePos, size, false};
    m_parsePos += size;
    m_bodyRemaining -= size;
    // Chunk::complete continues to mean the end of this wire chunk, not the entire
    // request. NextBody().Complete()/Complete() report message completion after the
    // zero chunk and trailers. The delimiter is consumed only on the next pull.
    //
    m_chunk.complete = m_bodyRemaining == 0;
    m_needChunkCrlf = m_bodyRemaining == 0;
    return &m_chunk;
}

// -------------------------------------------------------------------------------------
// Write buffer
// -------------------------------------------------------------------------------------

template<typename Derived>
bool ConnectionImpl<Derived>::Append(const void* data, size_t size)
{
    if (m_sendError || ResponseClosed()) return false;
    if (size == 0) return true;

    // Data larger than the entire send buffer: flush what we have, then send directly
    //
    if (size > SendBufSize())
    {
        if (!Flush()) return false;
        return SendRaw(data, size);
    }

    // Would overflow: flush first, then copy
    //
    if (m_sendLen + size > SendBufSize())
    {
        if (!Flush()) return false;
    }

    memcpy(SendBuf() + m_sendLen, data, size);
    m_sendLen += size;
    return true;
}

template<typename Derived>
bool ConnectionImpl<Derived>::Flush()
{
    if (m_sendError) return false;
    if (m_sendLen == 0) return true;

    bool ok = SendRaw(SendBuf(), m_sendLen);
    m_sendLen = 0;
    return ok;
}

template<typename Derived>
bool ConnectionImpl<Derived>::AppendUInt(size_t val)
{
    // Hand-rolled itoa: max 20 digits for uint64_t. Write backwards then memcpy forward.
    //
    char tmp[20];
    int pos = sizeof(tmp);

    if (val == 0)
    {
        tmp[--pos] = '0';
    }
    else
    {
        while (val > 0)
        {
            tmp[--pos] = '0' + (val % 10);
            val /= 10;
        }
    }

    return Append(tmp + pos, sizeof(tmp) - pos);
}

template<typename Derived>
bool ConnectionImpl<Derived>::AppendHex(size_t val)
{
    static constexpr char HEX[] = "0123456789abcdef";
    char tmp[16];
    int pos = sizeof(tmp);

    if (val == 0)
    {
        tmp[--pos] = '0';
    }
    else
    {
        while (val > 0)
        {
            tmp[--pos] = HEX[val & 0xf];
            val >>= 4;
        }
    }

    return Append(tmp + pos, sizeof(tmp) - pos);
}

template<typename Derived>
template<size_t N>
bool ConnectionImpl<Derived>::AppendLiteral(const char (&s)[N])
{
    return Append(s, N - 1);
}

template<typename Derived>
bool ConnectionImpl<Derived>::AppendConnectionTrailer()
{
    // An early HTTP/1.0 response cannot promise persistence before request headers opt in.
    if (m_http10 && !m_keepAlive) m_clientClose = true;
    if (m_keepAlive && !m_clientClose)
    {
        return AppendLiteral(response::CONN_KEEP_ALIVE);
    }
    return AppendLiteral(response::CONN_CLOSE);
}

// Status line for any code: pre-compiled fragment when the code is in the table and no
// custom reason is given, runtime-formatted otherwise.
//
template<typename Derived>
bool ConnectionImpl<Derived>::AppendStatusLine(int status, std::string_view reason)
{
    assert(status >= 100 && status <= 999);
    if (m_http10 && status < 200)
    {
        m_sendError = true;
        return false;
    }

    // Every response path emits its status line here, so this is where a response starts
    // existing as far as a later framing failure is concerned.
    //
    m_responseBegun = true;

    if (reason.empty())
    {
        auto sl = response::StatusLine(status);
        if (sl.data)
        {
            if (!m_http10) return Append(sl.data, sl.size);
            constexpr size_t prefix = sizeof(response::HTTP11_PREFIX) - 1;
            return AppendLiteral(response::HTTP10_PREFIX) &&
                   Append(sl.data + prefix, sl.size - prefix);
        }
        reason = response::DefaultReason(status);
    }

    if (m_http10)
    {
        if (!AppendLiteral(response::HTTP10_PREFIX)) return false;
    }
    else if (!AppendLiteral(response::HTTP11_PREFIX)) return false;
    if (!AppendUInt(static_cast<size_t>(status))) return false;
    if (!AppendLiteral(" ")) return false;
    if (!Append(reason.data(), reason.size())) return false;
    return AppendLiteral(response::CRLF);
}

// -------------------------------------------------------------------------------------
// Response
// -------------------------------------------------------------------------------------

template<typename Derived>
bool ConnectionImpl<Derived>::SendRaw(const void* data, size_t size)
{
    if (m_finalSendAttempted) { m_sendError = true; FailIo(-EPIPE); return false; }
    if (m_sendError || ResponseClosed()) return false;

    auto* p = static_cast<const char*>(data);
    io::detail::SendProgress progress(coop::GetCooperator() ? Self() : nullptr,
                                       m_timeout, &m_sendSinceYield, m_sendPolicy);
    while (size)
    {
        time::Interval timeout;
        int result = progress.Check(timeout);
        size_t part = std::min(size, io::detail::SendProgress::MAX_WRITE);
        bool finalAttempt = result == -ECANCELED && !progress.PolicyFailed()
            && !m_finalSendAttempted;
        if (finalAttempt)
        {
            // A bounded final attempt must cover the whole remaining buffer. Refuse
            // an oversized remainder before any new prefix reaches the transport.
            //
            m_finalSendAttempted = true;
            if (part != size) { m_sendError = true; FailIo(-ECANCELED); return false; }
            result = TransportTrySend(p, part, progress);
        }
        else if (result == 0) result = TransportSend(p, part, timeout, progress);

        if (finalAttempt && (result <= 0 || static_cast<size_t>(result) != part))
        {
            m_sendError = true;
            FailIo(-ECANCELED);
            return false;
        }
        if (result <= 0 || static_cast<size_t>(result) > part)
        {
            m_sendError = true;
            FailIo(result < 0 ? result : -EIO);
            return false;
        }
        p += result;
        size -= result;
    }
    return true;
}

// Append the common header block: status line, Content-Type, Content-Length, Connection.
//
template<typename Derived>
bool ConnectionImpl<Derived>::SendHeaders(int status, const char* contentType,
                                           size_t contentLength)
{
    if (m_sendError || ResponseClosed()) return false;

    if (!AppendStatusLine(status, {})) return false;
    if (!AppendLiteral(response::CONTENT_TYPE)) return false;
    if (!Append(contentType, strlen(contentType))) return false;
    if (!AppendLiteral(response::CONTENT_LENGTH)) return false;
    if (!AppendUInt(contentLength)) return false;
    if (!AppendLiteral(response::CRLF)) return false;
    if (!AppendConnectionTrailer()) return false;
    return Flush();
}

template<typename Derived>
bool ConnectionImpl<Derived>::Send(int status, const char* contentType,
                                    std::span<const std::byte> bytes)
{
    const void* body = bytes.data();
    size_t size = bytes.size();
    if (m_sendError || ResponseClosed()) return false;

    if (!AppendStatusLine(status, {})) return false;
    if (!AppendLiteral(response::CONTENT_TYPE)) return false;
    if (!Append(contentType, strlen(contentType))) return false;
    if (!AppendLiteral(response::CONTENT_LENGTH)) return false;
    if (!AppendUInt(size)) return false;
    if (!AppendLiteral(response::CRLF)) return false;
    if (!AppendConnectionTrailer()) return false;

    if (size == 0 || m_headRequest)
    {
        return Flush();
    }

    // Small body: coalesce headers + body into one send
    //
    if (m_sendLen + size <= SendBufSize())
    {
        if (!Append(body, size)) return false;
        return Flush();
    }

    // Large body: flush headers, then send body directly
    //
    if (!Flush()) return false;
    return SendRaw(body, size);
}

template<typename Derived>
bool ConnectionImpl<Derived>::BeginChunked(int status, const char* contentType)
{
    if (m_sendError || ResponseClosed()) return false;
    if (m_http10 && status < 200) { m_sendError = true; return false; }

    if (m_http10 && !m_headRequest)
    {
        m_clientClose = true;
        m_closeDelimitedResponse = true;
        m_closeDelimitedComplete = false;
    }
    m_chunkedHeadersPending = true;
    m_chunkedStatus = status;
    m_chunkedContentType = contentType;
    return true;
}

// Chunked response headers, deferred from BeginChunked until the first chunk (or EndChunked)
// so the status line and headers coalesce with the first data flush.
//
template<typename Derived>
bool ConnectionImpl<Derived>::AppendChunkedHeaders()
{
    m_chunkedHeadersPending = false;

    if (!AppendStatusLine(m_chunkedStatus, {})) return false;
    if (!AppendLiteral(response::CONTENT_TYPE)) return false;
    if (!Append(m_chunkedContentType, strlen(m_chunkedContentType))) return false;
    if (!AppendLiteral(response::CRLF)) return false;
    if (!m_http10 && !AppendLiteral(response::TRANSFER_ENCODING_CHUNKED)) return false;
    return AppendConnectionTrailer();
}

template<typename Derived>
bool ConnectionImpl<Derived>::SendChunk(const void* data, size_t size)
{
    if (m_sendError || ResponseClosed()) return false;
    if (size == 0) return false;

    if (m_chunkedHeadersPending && !AppendChunkedHeaders())
    {
        return false;
    }

    if (m_headRequest) return Flush();
    if (m_http10) return Append(data, size) && Flush();

    if (!AppendHex(size)) return false;
    if (!AppendLiteral(response::CRLF)) return false;
    if (!Append(data, size)) return false;
    if (!AppendLiteral(response::CRLF)) return false;
    return Flush();
}

template<typename Derived>
bool ConnectionImpl<Derived>::EndChunked()
{
    if (m_sendError || ResponseClosed()) return false;

    if (m_chunkedHeadersPending && !AppendChunkedHeaders())
    {
        return false;
    }

    if (!m_http10 && !m_headRequest && !AppendLiteral(response::CHUNKED_TERMINATOR))
        return false;
    bool sent = Flush();
    if (m_http10 && sent) m_closeDelimitedComplete = true;
    return sent;
}

template<typename Derived>
bool ConnectionImpl<Derived>::EndChunked(const void* lastChunkData, size_t lastChunkSize)
{
    if (m_sendError || ResponseClosed()) return false;
    if (lastChunkSize == 0 || m_headRequest) return EndChunked();

    if (m_chunkedHeadersPending && !AppendChunkedHeaders())
    {
        return false;
    }

    if (m_http10)
    {
        bool sent = Append(lastChunkData, lastChunkSize) && Flush();
        if (sent) m_closeDelimitedComplete = true;
        return sent;
    }

    if (!AppendHex(lastChunkSize)) return false;
    if (!AppendLiteral(response::CRLF)) return false;
    if (!Append(lastChunkData, lastChunkSize)) return false;
    if (!AppendLiteral(response::CRLF)) return false;
    if (!AppendLiteral(response::CHUNKED_TERMINATOR)) return false;
    return Flush();
}

template<typename Derived>
bool ConnectionImpl<Derived>::Sendfile(int fileFd, off_t offset, size_t count)
{
    if (m_headRequest) return !m_sendError && !ResponseClosed() && Flush();
    if (m_finalSendAttempted) { m_sendError = true; FailIo(-EPIPE); return false; }
    if (m_sendError || ResponseClosed()) return false;
    if (offset < 0) return FailIo(-EINVAL);
    if (count > static_cast<uint64_t>(std::numeric_limits<off_t>::max() - offset))
        return FailIo(-EOVERFLOW);
    if (count)
    {
        auto* ctx = coop::GetCooperator() ? Self() : nullptr;
        if (ctx && !ctx->IsKilled() && ctx->DeadlineUs() != 0 && ctx->RemainingUs() <= 0)
            ctx->KillSelf(KillCause::Deadline);
        if (ctx && ctx->IsKilled()) return false;
    }
    if (!Flush()) return false;
    io::detail::SendProgress progress(coop::GetCooperator() ? Self() : nullptr,
                                       m_timeout, &m_sendSinceYield, m_sendPolicy);
    bool enteredTransport = false;
    while (count)
    {
        time::Interval timeout;
        int result = progress.Check(timeout);
        size_t take = std::min(count, io::detail::SendProgress::MAX_WRITE);
        // Files cannot use the immediate final-buffer attempt. Before any file bytes
        // enter the transport, leave that allowance available for a small raw write.
        //
        if (result == -ECANCELED && !progress.PolicyFailed() && !enteredTransport) return false;
        if (result == 0)
        {
            enteredTransport = true;
            result = TransportSendfile(fileFd, offset, take, timeout, progress);
        }
        if (result <= 0 || static_cast<size_t>(result) > take)
        {
            m_sendError = true;
            return FailIo(result < 0 ? result : -EIO);
        }
        count -= result;
        offset += result;
    }
    return true;
}

// -------------------------------------------------------------------------------------
// Component response API — status line / headers / body as separate steps, for proxying
// and responses the composed methods don't cover
// -------------------------------------------------------------------------------------

template<typename Derived>
bool ConnectionImpl<Derived>::BeginResponse(int status, std::string_view reason)
{
    if (m_sendError || ResponseClosed()) return false;
    m_responseContentLength = false;
    return AppendStatusLine(status, reason);
}

template<typename Derived>
bool ConnectionImpl<Derived>::AppendHeader(const char* name, std::string_view value)
{
    if (m_http10 && (!strcasecmp(name, "Transfer-Encoding") || !strcasecmp(name, "Trailer")))
    {
        m_sendError = true;
        return false;
    }
    if (m_http10 && !strcasecmp(name, "Content-Length")) m_responseContentLength = true;
    if (!Append(name, strlen(name))) return false;
    if (!AppendLiteral(": ")) return false;
    if (!Append(value.data(), value.size())) return false;
    return AppendLiteral(response::CRLF);
}

template<typename Derived>
bool ConnectionImpl<Derived>::AppendHeader(const char* name, size_t value)
{
    if (m_http10 && (!strcasecmp(name, "Transfer-Encoding") || !strcasecmp(name, "Trailer")))
    {
        m_sendError = true;
        return false;
    }
    if (m_http10 && !strcasecmp(name, "Content-Length")) m_responseContentLength = true;
    if (!Append(name, strlen(name))) return false;
    if (!AppendLiteral(": ")) return false;
    if (!AppendUInt(value)) return false;
    return AppendLiteral(response::CRLF);
}

template<typename Derived>
bool ConnectionImpl<Derived>::EndHeaders()
{
    if (m_http10 && !m_responseContentLength && !m_headRequest) m_clientClose = true;
    if (!AppendConnectionTrailer()) return false;
    return Flush();
}

// -------------------------------------------------------------------------------------
// SendRawBytes — for protocol upgrade (101 Switching Protocols)
// -------------------------------------------------------------------------------------

template<typename Derived>
bool ConnectionImpl<Derived>::SendRawBytes(const void* data, size_t size)
{
    if (!Flush()) return false;
    return SendRaw(data, size);
}

} // end namespace coop::http
} // end namespace coop
