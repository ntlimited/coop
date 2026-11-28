#include "recv.h"

#include <cerrno>
#include <poll.h>
#include <unistd.h>
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <spdlog/spdlog.h>

#include "connection.h"
#include "coop/io/descriptor.h"
#include "coop/io/poll.h"

namespace coop
{

namespace io
{

namespace ssl
{

// Cooperative wait for socket readiness. A positive timeout bounds the wait and returns
// -ETIMEDOUT; zero waits until readiness, kill, or error. Negative results (timeout, kill,
// hard error) propagate so HTTP keep-alive can exit instead of hanging.
//
static int WaitSocket(Descriptor& desc, unsigned mask, bool killAware, time::Interval timeout)
{
    if (timeout.count() > 0)
    {
        return killAware
            ? io::PollKill(desc, mask, timeout)
            : io::Poll(desc, mask, timeout);
    }
    return killAware ? io::PollKill(desc, mask) : io::Poll(desc, mask);
}

// Socket BIO recv — SSL_read operates on the real fd, readiness waits for cooperative waiting.
// OpenSSL also interprets kTLS control records and authenticated close_notify.
// Kernel decryption remains enabled; a bare socket EOF is never a clean TLS close.
//
static int RecvSocketBio(Connection& conn, void* buf, size_t size, bool killAware,
                         time::Interval timeout)
{
    SPDLOG_TRACE("ssl socket-bio recv fd={} maxsize={}", conn.m_desc.m_fd, size);
    for (;;)
    {
        // Another connection can leave an error while this context waits for readiness.
        ERR_clear_error();
        int ret = SSL_read(conn.m_ssl, buf, size);
        if (ret > 0)
        {
            SPDLOG_TRACE("ssl socket-bio recv fd={} read={}", conn.m_desc.m_fd, ret);
            return ret;
        }

        int err = SSL_get_error(conn.m_ssl, ret);
        switch (err)
        {
        case SSL_ERROR_WANT_READ:
        {
            SPDLOG_TRACE("ssl socket-bio recv fd={} WANT_READ", conn.m_desc.m_fd);
            int r = WaitSocket(conn.m_desc, POLLIN, killAware, timeout);
            if (r < 0) return r;
            break;
        }

        case SSL_ERROR_WANT_WRITE:
        {
            // TLS control records can require output before more input.
            //
            SPDLOG_TRACE("ssl socket-bio recv fd={} WANT_WRITE", conn.m_desc.m_fd);
            int r = WaitSocket(conn.m_desc, POLLOUT, killAware, timeout);
            if (r < 0) return r;
            break;
        }

        case SSL_ERROR_ZERO_RETURN:
            return 0;

        default:
            spdlog::warn("ssl socket-bio recv fd={} error={}", conn.m_desc.m_fd, err);
            return -1;
        }
    }
}

// Receive plaintext data from a TLS connection. Dispatches based on connection mode:
//
//   Socket BIO:  SSL_read on real fd + readiness waits, including kTLS RX
//   Memory BIO:  FeedRead -> rbio -> SSL_read (existing path)
//
// A positive timeout bounds each nested socket wait in this Recv (keep-alive idle is one
// wait). Zero means wait until data, kill, or error. Returns bytes read on success,
// negative on error (including -ETIMEDOUT / -ECANCELED), 0 on clean shutdown.
//
int RecvImpl(Connection& conn, void* buf, size_t size, bool killAware, time::Interval timeout)
{
    // Socket BIO retains TLS record/alert interpretation even with kernel decryption.
    // Reading the socket directly would lose close_notify and accept truncated streams.
    //
    if (conn.m_buffer == nullptr)
    {
        return RecvSocketBio(conn, buf, size, killAware, timeout);
    }

    // Memory BIO: existing path
    //
    SPDLOG_TRACE("ssl recv fd={} maxsize={}", conn.m_desc.m_fd, size);
    for (;;)
    {
        int ret = SSL_read(conn.m_ssl, buf, size);
        if (ret > 0)
        {
            SPDLOG_TRACE("ssl recv fd={} read={}", conn.m_desc.m_fd, ret);
            return ret;
        }

        int err = SSL_get_error(conn.m_ssl, ret);
        switch (err)
        {
        case SSL_ERROR_WANT_READ:
            SPDLOG_TRACE("ssl recv fd={} WANT_READ", conn.m_desc.m_fd);
            if (int w = conn.FlushWrite(killAware, timeout); w < 0)
            {
                return w;
            }
            if (int n = conn.FeedRead(killAware, timeout); n <= 0)
            {
                return n < 0 ? n : -1;
            }
            break;

        case SSL_ERROR_WANT_WRITE:
            // TLS control output can require draining before the read continues.
            //
            SPDLOG_TRACE("ssl recv fd={} WANT_WRITE", conn.m_desc.m_fd);
            if (int w = conn.FlushWrite(killAware, timeout); w < 0)
            {
                return w;
            }
            break;

        case SSL_ERROR_ZERO_RETURN:
            return 0;

        default:
            spdlog::warn("ssl recv fd={} error={}", conn.m_desc.m_fd, err);
            return -1;
        }
    }
}

int Recv(Connection& conn, void* buf, size_t size)
{
    return RecvImpl(conn, buf, size, false, {});
}

int Recv(Connection& conn, void* buf, size_t size, time::Interval timeout)
{
    return RecvImpl(conn, buf, size, false, timeout);
}

int RecvKill(Connection& conn, void* buf, size_t size)
{
    return RecvImpl(conn, buf, size, true, {});
}

int RecvKill(Connection& conn, void* buf, size_t size, time::Interval timeout)
{
    return RecvImpl(conn, buf, size, true, timeout);
}

} // end namespace coop::io::ssl
} // end namespace coop::io
} // end namespace coop
