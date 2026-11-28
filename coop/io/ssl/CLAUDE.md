# coop/io/ssl/ — SSL/TLS Internals

Two BIO modes for TLS connections:

## Memory BIO (default)

OpenSSL uses memory BIOs decoupled from the socket. All I/O goes through staging buffers:
`SSL_write -> wbio -> FlushWrite -> io::Send`. Works with any socket type (TCP, AF_UNIX).
Requires a caller-provided staging buffer (16KB recommended).
```cpp
ssl::Connection conn(sslCtx, desc, buffer, sizeof(buffer));
```

## Socket BIO (`ssl::SocketBio` tag)

OpenSSL operates on the real socket fd via `SSL_set_fd`. The handshake uses `io::Poll` for
cooperative waiting on WANT_READ/WANT_WRITE. After handshake, if kTLS activates,
sending bypasses OpenSSL; receiving keeps OpenSSL record/alert interpretation while the
kernel handles decryption. Bare TCP EOF is a truncation error, and only authenticated
`close_notify` is a clean TLS close. No staging buffer needed.
```cpp
sslCtx.EnableKTLS();  // must be called before creating connections
ssl::Connection conn(sslCtx, desc, ssl::SocketBio{});
conn.Handshake();     // probes kTLS activation (sets m_ktlsTx, m_ktlsRx)
```

## kTLS Activation Requirements

TCP socket (not AF_UNIX), `EnableKTLS()` on the ssl::Context, kernel `tls` module loaded, and a
cipher suite the kernel supports. TLS 1.3 typically gets TX only; TLS 1.2 can get both TX+RX.
Falls back gracefully — socket BIO without kTLS still works, just uses `SSL_write`/`SSL_read` +
`io::Poll` instead of the memory BIO staging path.

## TCP_NODELAY

Set automatically in the socket BIO constructor. This is critical: kTLS frames each `write()` as
a complete TLS record, and Nagle's algorithm delays sending small TCP segments. The interaction is
catastrophic — without `TCP_NODELAY`, kTLS is 500x slower than plaintext on loopback at 16KB
messages. With `TCP_NODELAY`, kTLS performs within ~10% of memory BIO at 16KB (187us vs 169us
in benchmarks).

## Data Path Dispatch

In `ssl::Send` and `ssl::Recv`:
1. `m_ktlsTx` true -> direct socket writes + `io::Poll` on EAGAIN. kTLS RX uses
   `SSL_read` over the kernel-decrypting socket BIO to retain TLS control-record semantics.
2. `m_buffer == nullptr` (socket BIO, no kTLS) -> `SSL_write`/`SSL_read` + `io::Poll`
3. `m_buffer != nullptr` (memory BIO) -> existing `FlushWrite`/`FeedRead` path

`ssl::Recv(..., timeout)` / `RecvKill(..., timeout)` bound each nested socket wait.
A zero timeout waits until data, kill, or error. HTTP `TlsTransport` forwards
`ServerConfiguration::timeout` through this path so idle TLS keep-alive matches
plaintext (`-ETIMEDOUT` ends the connection loop).

Both kTLS and socket BIO paths use direct syscalls with `io::Poll` fallback, avoiding uring
for the common case where the syscall succeeds immediately. This is critical for throughput —
routing every send through `io::Send` (uring SQE/CQE) adds ~20us per-op overhead that
dominates the crypto savings kTLS provides.

Timed `ssl::SendKill` accepts at most 16 KiB of plaintext per call. Memory BIO
sends report success only after the encrypted output reaches the socket. Socket BIO sends
track actual BIO socket-write progress, including prefixes written before WANT_WRITE.
Positive writes refresh the inactivity budget; readiness and encryption alone do not.
The same budget covers nested output flushes and WANT_READ/WANT_WRITE waits, and kill-aware
variants retain the context's absolute deadline. A failed send terminates the write stream;
staging bytes removed from the write BIO must not be retried. Timed TLS file sends use
16 KiB cooperative file reads and retain that budget through the subsequent TLS write.
kTLS timed file sends retain zero-copy through the runtime pipe pool and async splice.
Failed writes set `Connection::m_writeFailed`; every later public Send/Sendfile returns
`-EPIPE`. `TrySend` performs one nonwaiting terminal write for cancellation cleanup with kTLS.
Userspace TLS refuses with `-EAGAIN` before consuming plaintext because a terminal
nonwaiting call cannot guarantee draining a partial ciphertext record. Both outcomes
prohibit later sends. `SSL_ERROR_SYSCALL` preserves its errno.

## Client authentication policy

Client contexts preserve OpenSSL's `SSL_VERIFY_NONE` default. Opt-in helpers keep trust,
verification, and routing identity separate: `Context::AddTrustedCertificate` loads one PEM
trust anchor without I/O, `LoadDefaultVerifyPaths` explicitly opts into filesystem-backed trust,
and `EnablePeerVerification` enables OpenSSL chain verification. Configure the context before
creating connections. Per-connection `SetVerifyHost`/`SetVerifyIp` select DNS/IP authentication;
`SetServerName` sets DNS SNI independently. None adds object state or data-path branches, and
`m_ctx`/`m_ssl` remain available for custom policy. See `docs/tls_client.md` for checked setup and
lifetimes. `coop_tls_config_tests` exercises real memory-BIO TLS handshakes without initializing
io_uring; scheduler, socket BIO, and kTLS integration still require runtime tests.
