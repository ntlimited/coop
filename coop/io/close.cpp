#define COOP_IO_KEEP_ARGS
#include "close.h"

#include <cerrno>

#include "coop/coordinator.h"
#include "coop/detail/asan_fiber.h"
#include "coop/self.h"

#include "descriptor.h"
#include "handle.h"
#include "uring.h"

#if COOP_HAVE_TSAN
extern "C" void __sanitizer_syscall_pre_impl_close(long fd);
#endif

namespace coop
{

namespace io
{

namespace
{

inline void PrepClose(struct io_uring_sqe* sqe, int fd)
{
#if COOP_HAVE_TSAN
    // IORING_OP_CLOSE bypasses libc's close() interceptor; notify TSan's fd table before the
    // kernel releases the descriptor number for reuse on other threads.
    //
    if (fd >= 0)
    {
        __sanitizer_syscall_pre_impl_close(fd);
    }
#endif
    io_uring_prep_close(sqe, fd);
}

} // end anonymous namespace

COOP_IO_IMPLEMENTATIONS(Close, PrepClose, CLOSE_ARGS)

} // end namespace coop::io
} // end namespace coop
