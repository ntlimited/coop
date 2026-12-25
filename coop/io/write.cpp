#define COOP_IO_KEEP_ARGS
#include "write.h"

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

void PrepWriteSqe(struct io_uring_sqe* sqe, int fd, void const* buf, size_t size,
                  uint64_t offset, int effectiveRwFlags) noexcept
{
    io_uring_prep_write(sqe, fd, buf, static_cast<unsigned>(size), offset);
    sqe->rw_flags = effectiveRwFlags;
}

void PrepWriteFixedSqe(struct io_uring_sqe* sqe, int fd, FixedBuffer buf,
                       size_t size, uint64_t offset, int effectiveRwFlags) noexcept
{
    io_uring_prep_write_fixed(sqe, fd, buf.data, static_cast<unsigned>(size), offset, buf.index);
    sqe->rw_flags = effectiveRwFlags;
}

template<typename SubmitFn>
int BlockingWriteLoop(Descriptor& desc, int rwFlags, bool killAware, SubmitFn&& submit)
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

bool Write(Handle& handle, void const* buf, size_t size, uint64_t offset, int rwFlags)
{
    auto* sqe = detail::HandleExtension::GetSqe(handle);
    if (!sqe)
    {
        return false;
    }
    PrepWriteSqe(sqe, detail::HandleExtension::Fd(handle), buf, size, offset,
                 ResolveHandleRwFlags(handle, rwFlags));
    handle.Submit(sqe);
    return true;
}

bool Write(Handle& handle, void const* buf, size_t size, uint64_t offset, int rwFlags,
           time::Interval timeout)
{
    auto* sqe = detail::HandleExtension::GetLinkedSqe(handle);
    if (!sqe)
    {
        return false;
    }
    PrepWriteSqe(sqe, detail::HandleExtension::Fd(handle), buf, size, offset,
                 ResolveHandleRwFlags(handle, rwFlags));
    handle.SubmitWithTimeout(sqe, timeout);
    return true;
}

int Write(Descriptor& desc, void const* buf, size_t size, uint64_t offset, int rwFlags)
{
    return BlockingWriteLoop(desc, rwFlags, false, [&](Handle& h, int flags) {
        return Write(h, buf, size, offset, flags);
    });
}

int Write(Descriptor& desc, void const* buf, size_t size, uint64_t offset, int rwFlags,
          time::Interval timeout)
{
    return BlockingWriteLoop(desc, rwFlags, false, [&](Handle& h, int flags) {
        return Write(h, buf, size, offset, flags, timeout);
    });
}

int WriteKill(Descriptor& desc, void const* buf, size_t size, uint64_t offset, int rwFlags)
{
    return BlockingWriteLoop(desc, rwFlags, true, [&](Handle& h, int flags) {
        return Write(h, buf, size, offset, flags);
    });
}

int WriteKill(Descriptor& desc, void const* buf, size_t size, uint64_t offset, int rwFlags,
              time::Interval timeout)
{
    return BlockingWriteLoop(desc, rwFlags, true, [&](Handle& h, int flags) {
        return Write(h, buf, size, offset, flags, timeout);
    });
}

bool Write(Handle& handle, FixedBuffer buf, size_t size, uint64_t offset, int rwFlags)
{
    auto* sqe = detail::HandleExtension::GetSqe(handle);
    if (!sqe)
    {
        return false;
    }
    PrepWriteFixedSqe(sqe, detail::HandleExtension::Fd(handle), buf, size, offset,
                      ResolveHandleRwFlags(handle, rwFlags));
    handle.Submit(sqe);
    return true;
}

bool Write(Handle& handle, FixedBuffer buf, size_t size, uint64_t offset, int rwFlags,
           time::Interval timeout)
{
    auto* sqe = detail::HandleExtension::GetLinkedSqe(handle);
    if (!sqe)
    {
        return false;
    }
    PrepWriteFixedSqe(sqe, detail::HandleExtension::Fd(handle), buf, size, offset,
                      ResolveHandleRwFlags(handle, rwFlags));
    handle.SubmitWithTimeout(sqe, timeout);
    return true;
}

int Write(Descriptor& desc, FixedBuffer buf, size_t size, uint64_t offset, int rwFlags)
{
    return BlockingWriteLoop(desc, rwFlags, false, [&](Handle& h, int flags) {
        return Write(h, buf, size, offset, flags);
    });
}

int Write(Descriptor& desc, FixedBuffer buf, size_t size, uint64_t offset, int rwFlags,
          time::Interval timeout)
{
    return BlockingWriteLoop(desc, rwFlags, false, [&](Handle& h, int flags) {
        return Write(h, buf, size, offset, flags, timeout);
    });
}

int WriteKill(Descriptor& desc, FixedBuffer buf, size_t size, uint64_t offset, int rwFlags)
{
    return BlockingWriteLoop(desc, rwFlags, true, [&](Handle& h, int flags) {
        return Write(h, buf, size, offset, flags);
    });
}

int WriteKill(Descriptor& desc, FixedBuffer buf, size_t size, uint64_t offset, int rwFlags,
              time::Interval timeout)
{
    return BlockingWriteLoop(desc, rwFlags, true, [&](Handle& h, int flags) {
        return Write(h, buf, size, offset, flags, timeout);
    });
}

} // end namespace io
} // end namespace coop
