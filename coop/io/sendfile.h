#pragma once

#include <cerrno>
#include <sys/types.h>

#include "coop/time/interval.h"

namespace coop
{

namespace io
{

struct Descriptor;
namespace detail { struct SendProgress; }

// Send file data directly from a file descriptor to a socket. Uses the sendfile() syscall
// with io::Poll fallback on EAGAIN. The socket must be non-blocking.
//
// Returns socket-accepted bytes, 0 at EOF before any progress, or negative errno.
// A queued SIGPIPE is consumed without discarding a positive syscall count.
//
int Sendfile(Descriptor& desc, int in_fd, off_t offset, size_t count);

// Loop Sendfile until all `count` bytes are sent, EOF, or an error. A delivered prefix
// is returned even when a later iteration fails; resume at offset + returned bytes.
//
int SendfileAll(Descriptor& desc, int in_fd, off_t offset, size_t count);

// Kill-aware variants check kill and the context deadline before each syscall, including
// retries. Return -ECANCELED when cancelled before progress; All preserves an accepted
// prefix if cancellation follows progress. Resuming in that cancelled context returns
// -ECANCELED without sending more bytes.
//
int SendfileKill(Descriptor& desc, int in_fd, off_t offset, size_t count);

// Timed partial progress: at most 16 KiB through a pooled zero-copy splice path.
// Source page acquisition runs asynchronously. kTLS stages at most 16383 bytes and
// flushes records with MSG_NOSIGNAL. Positive timeout bounds inactivity;
// zero adds no inactivity limit. Every wait observes kill and the current context's
// deadline. Returns completed socket bytes, zero at EOF, or negative errno.
// Closed output returns -EPIPE without raising SIGPIPE. A negative result may follow
// a partial write; callers must terminate the stream.
//
int SendfileKill(Descriptor& desc, int in_fd, off_t offset, size_t count,
                 time::Interval timeout);
// Share socket progress and policy wakeups across nested file/transport waits.
int SendfileKill(Descriptor& desc, int in_fd, off_t offset, size_t count,
                 detail::SendProgress& progress);
int SendfileAllKill(Descriptor& desc, int in_fd, off_t offset, size_t count);

} // end namespace coop::io
} // end namespace coop
