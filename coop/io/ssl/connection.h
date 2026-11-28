#pragma once

#include <cstddef>
#include <openssl/ssl.h>

#include "coop/time/interval.h"

namespace coop
{

namespace io
{

struct Descriptor;
namespace detail { struct SendProgress; }

namespace ssl
{

struct Context;

// Tag type to select the socket BIO constructor. When used, OpenSSL operates on the real socket fd
// instead of memory BIOs. Required for kTLS (kernel TLS offload) — after handshake, the kernel
// handles encryption/decryption transparently so io::Send/io::Recv bypass OpenSSL entirely.
//
struct SocketBio {};

// Connection wraps a single TLS session over an existing io::Descriptor. Two modes:
//
// **Memory BIO mode** (default): Decouples OpenSSL from the socket. All I/O goes through coop's
// io_uring path via staging buffers:
//   Plaintext out:  SSL_write() -> wbio (memory) -> FlushWrite() -> io::Send -> uring -> kernel
//   Plaintext in:   kernel -> uring -> io::Recv -> FeedRead() -> rbio (memory) -> SSL_read()
//
// **Socket BIO mode** (SocketBio tag): OpenSSL operates on the real fd. Handshake uses socket
// readiness waits, and explicit kill-aware variants are available for callers that want prompt
// cancellation. If kTLS activates, Send/Recv bypass OpenSSL on the data path entirely. Falls back
// to SSL_write/SSL_read + readiness waits if kTLS doesn't activate.
//
struct Connection
{
    Connection(Connection const&) = delete;
    Connection(Connection&&) = delete;

    // Recommended minimum buffer size for the I/O staging buffer (memory BIO mode only).
    //
    static constexpr size_t BUFFER_SIZE = 16384;

    // Memory BIO constructor — requires caller-provided staging buffer.
    //
    Connection(Context& ctx, Descriptor& desc, char* buffer, size_t bufferSize);

    // Socket BIO constructor — OpenSSL operates on the real fd. No staging buffer needed.
    // Enables kTLS if the ssl::Context has EnableKTLS() set and the kernel supports it.
    //
    Connection(Context& ctx, Descriptor& desc, SocketBio);

    ~Connection();

    // Configure before handshake. These setters copy into OpenSSL's session configuration;
    // they retain no caller buffers, perform no I/O, and add no data-path work. They do not
    // enable peer verification: use Context::EnablePeerVerification() before construction or
    // SSL_set_verify(m_ssl, ...) for a per-connection policy. m_ssl remains the escape hatch.
    // Empty/null inputs fail rather than silently disabling identity checks.
    //
    // SNI selects the server's virtual host; it does not authenticate that host. Pass a DNS
    // name, without a port. Omit SNI when connecting to a literal IP address.
    //
    [[nodiscard]] bool SetServerName(const char* dnsName);

    // Choose one identity kind for a connection. DNS matching uses OpenSSL's hostname rules
    // (customizable through SSL_set_hostflags); IP matching checks IP subjectAltName entries.
    // These setters do not clear other identities installed through these helpers or m_ssl.
    // IP input is an unbracketed IPv4/IPv6 literal without a port or zone identifier.
    //
    [[nodiscard]] bool SetVerifyHost(const char* dnsName);
    [[nodiscard]] bool SetVerifyIp(const char* address);

    // Perform the TLS handshake. Dispatches to the appropriate handshake implementation based
    // on the BIO mode. Returns 0 on success, negative on error.
    //
    int Handshake();
    int HandshakeKill();

    // Send the local close_notify alert without waiting for the peer's reply. The caller
    // then closes its descriptor. A positive timeout bounds the entire flush; cancellation
    // and context deadlines are observed. An already cancelled caller gets one
    // nonwaiting alert attempt. Failure prohibits retrying the alert.
    //
    int ShutdownWriteKill(time::Interval timeout);

    SSL*         m_ssl;
    Descriptor&  m_desc;

    // kTLS activation flags — set after successful socket BIO handshake. When true, Send/Recv
    // bypass OpenSSL and use io::Send/io::Recv directly (kernel handles crypto).
    //
    bool m_ktlsTx = false;
    bool m_ktlsRx = false;

    // A failed encrypted write cannot be retried without corrupting record order.
    bool m_writeFailed = false;
    bool m_finalSendAttempted = false;

  private:
    friend int TrySend(Connection&, const void*, size_t);
    friend int TrySend(Connection&, const void*, size_t, io::detail::SendProgress*);
    friend int Send(Connection&, const void*, size_t);
    friend int SendKill(Connection&, const void*, size_t);
    friend int SendAll(Connection&, const void*, size_t);
    friend int SendAllKill(Connection&, const void*, size_t);
    friend int SendImpl(Connection&, const void*, size_t, bool, time::Interval,
                        io::detail::SendProgress*);
    friend int Recv(Connection&, void*, size_t);
    friend int Recv(Connection&, void*, size_t, time::Interval);
    friend int RecvKill(Connection&, void*, size_t);
    friend int RecvKill(Connection&, void*, size_t, time::Interval);
    friend int RecvImpl(Connection&, void*, size_t, bool, time::Interval);

    // Socket BIO handshake — drives SSL_do_handshake with readiness waits. The kill-aware public
    // variant routes through the same implementation with kill-aware waits enabled. After
    // completion, probes for kTLS activation and sets m_ktlsTx/m_ktlsRx.
    //
    int HandshakeSocketBio(bool killAware);

    // Memory BIO handshake — drives SSL_do_handshake via FlushWrite/FeedRead.
    //
    int HandshakeMemoryBio(bool killAware);

    // Push any pending encrypted data from OpenSSL's write BIO out through the descriptor. Called
    // after any SSL operation that may produce output (handshake steps, SSL_write, shutdown).
    // Memory BIO mode only.
    //
    int FlushWrite(bool killAware = false, time::Interval timeout = {},
                   io::detail::SendProgress* progress = nullptr);

    // Pull encrypted data from the descriptor into OpenSSL's read BIO. Called when an SSL operation
    // returns SSL_ERROR_WANT_READ, meaning it needs more ciphertext to proceed.
    // Memory BIO mode only. A positive timeout bounds the socket wait; zero means wait until
    // data, kill, or error.
    //
    int FeedRead(bool killAware = false, time::Interval timeout = {});

    BIO* m_rbio;
    BIO* m_wbio;

    char* m_buffer;
    size_t m_bufferSize;
    bool m_shutdownWriteFailed = false;
};

// Shared by the encrypted buffer and cooperative file-send implementations so
// file reads cannot restart a partially spent write-inactivity budget.
//
int SendImpl(Connection&, const void*, size_t, bool, time::Interval,
             io::detail::SendProgress*);

} // end namespace coop::io::ssl
} // end namespace coop::io
} // end namespace coop
