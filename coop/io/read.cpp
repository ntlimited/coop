#define COOP_IO_KEEP_ARGS
#include "read.h"

#include <cassert>
#include <cerrno>

#include "coop/context.h"
#include "coop/coordinator.h"
#include "coop/self.h"

#include "descriptor.h"
#include "handle.h"
#include "uring.h"

namespace coop
{

namespace io
{

namespace
{

int ResolveHandleRwFlags(Handle& handle, int rwFlags) noexcept
{
    if (auto* desc = detail::HandleExtension::Desc(handle))
    {
        return FilterSupportedRwFlags(*desc, rwFlags);
    }
    return FilterSupportedRwFlags(rwFlags);
}

void PrepReadSqe(struct io_uring_sqe* sqe, int fd, void* buf, size_t size,
                 uint64_t offset, int effectiveRwFlags) noexcept
{
    io_uring_prep_read(sqe, fd, buf, static_cast<unsigned>(size), offset);
    sqe->rw_flags = effectiveRwFlags;
}

void PrepReadFixedSqe(struct io_uring_sqe* sqe, int fd, FixedBuffer buf,
                      size_t size, uint64_t offset, int effectiveRwFlags) noexcept
{
    io_uring_prep_read_fixed(sqe, fd, buf.data, static_cast<unsigned>(size), offset, buf.index);
    sqe->rw_flags = effectiveRwFlags;
}

template<typename SubmitFn>
int BlockingReadLoop(Descriptor& desc, int rwFlags, bool killAware, SubmitFn&& submit)
{
    int effectiveFlags = FilterSupportedRwFlags(desc, rwFlags);
    for (;;)
    {
        Coordinator coord;
        Handle handle(Self(), desc, &coord);
        if (!submit(handle, effectiveFlags))
        {
            return -EAGAIN;
        }
        int const result = killAware ? handle.WaitKill() : handle.Wait();
        if (handle.TimedOut())
        {
            return -ETIMEDOUT;
        }
        if (ShouldRetryWithoutDontCache(desc, effectiveFlags, result) &&
            (!killAware || !Self()->IsKilled())) [[unlikely]]
        {
            effectiveFlags &= ~kRwfDontCache;
            continue;
        }
        return result;
    }
}

} // end anonymous namespace

bool Read(Handle& handle, void* buf, size_t size, uint64_t offset, int rwFlags)
{
    auto* sqe = detail::HandleExtension::GetSqe(handle);
    if (!sqe)
    {
        return false;
    }
    PrepReadSqe(sqe, detail::HandleExtension::Fd(handle), buf, size, offset,
                ResolveHandleRwFlags(handle, rwFlags));
    handle.Submit(sqe);
    return true;
}

bool Read(Handle& handle, void* buf, size_t size, uint64_t offset, int rwFlags,
          time::Interval timeout)
{
    auto* sqe = detail::HandleExtension::GetLinkedSqe(handle);
    if (!sqe)
    {
        return false;
    }
    PrepReadSqe(sqe, detail::HandleExtension::Fd(handle), buf, size, offset,
                ResolveHandleRwFlags(handle, rwFlags));
    handle.SubmitWithTimeout(sqe, timeout);
    return true;
}

int Read(Descriptor& desc, void* buf, size_t size, uint64_t offset, int rwFlags)
{
    return BlockingReadLoop(desc, rwFlags, false, [&](Handle& h, int flags) {
        return Read(h, buf, size, offset, flags);
    });
}

int Read(Descriptor& desc, void* buf, size_t size, uint64_t offset, int rwFlags,
         time::Interval timeout)
{
    return BlockingReadLoop(desc, rwFlags, false, [&](Handle& h, int flags) {
        return Read(h, buf, size, offset, flags, timeout);
    });
}

int ReadKill(Descriptor& desc, void* buf, size_t size, uint64_t offset, int rwFlags)
{
    return BlockingReadLoop(desc, rwFlags, true, [&](Handle& h, int flags) {
        return Read(h, buf, size, offset, flags);
    });
}

int ReadKill(Descriptor& desc, void* buf, size_t size, uint64_t offset, int rwFlags,
             time::Interval timeout)
{
    return BlockingReadLoop(desc, rwFlags, true, [&](Handle& h, int flags) {
        return Read(h, buf, size, offset, flags, timeout);
    });
}

bool Read(Handle& handle, FixedBuffer buf, size_t size, uint64_t offset, int rwFlags)
{
    auto* sqe = detail::HandleExtension::GetSqe(handle);
    if (!sqe)
    {
        return false;
    }
    PrepReadFixedSqe(sqe, detail::HandleExtension::Fd(handle), buf, size, offset,
                     ResolveHandleRwFlags(handle, rwFlags));
    handle.Submit(sqe);
    return true;
}

bool Read(Handle& handle, FixedBuffer buf, size_t size, uint64_t offset, int rwFlags,
          time::Interval timeout)
{
    auto* sqe = detail::HandleExtension::GetLinkedSqe(handle);
    if (!sqe)
    {
        return false;
    }
    PrepReadFixedSqe(sqe, detail::HandleExtension::Fd(handle), buf, size, offset,
                     ResolveHandleRwFlags(handle, rwFlags));
    handle.SubmitWithTimeout(sqe, timeout);
    return true;
}

int Read(Descriptor& desc, FixedBuffer buf, size_t size, uint64_t offset, int rwFlags)
{
    return BlockingReadLoop(desc, rwFlags, false, [&](Handle& h, int flags) {
        return Read(h, buf, size, offset, flags);
    });
}

int Read(Descriptor& desc, FixedBuffer buf, size_t size, uint64_t offset, int rwFlags,
         time::Interval timeout)
{
    return BlockingReadLoop(desc, rwFlags, false, [&](Handle& h, int flags) {
        return Read(h, buf, size, offset, flags, timeout);
    });
}

int ReadKill(Descriptor& desc, FixedBuffer buf, size_t size, uint64_t offset, int rwFlags)
{
    return BlockingReadLoop(desc, rwFlags, true, [&](Handle& h, int flags) {
        return Read(h, buf, size, offset, flags);
    });
}

int ReadKill(Descriptor& desc, FixedBuffer buf, size_t size, uint64_t offset, int rwFlags,
             time::Interval timeout)
{
    return BlockingReadLoop(desc, rwFlags, true, [&](Handle& h, int flags) {
        return Read(h, buf, size, offset, flags, timeout);
    });
}

} // end namespace io
} // end namespace coop
