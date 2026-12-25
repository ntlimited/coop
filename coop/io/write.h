#pragma once

#include <cstddef>
#include <cstdint>

#include "coop/io/detail/op_macros.h"
#include "coop/io/fixed_buffer.h"
#include "coop/io/rw_flags.h"

namespace coop
{

namespace io
{

struct Descriptor;
struct Handle;

#define WRITE_ARGS(F) \
    F(const void*, buf, ) F(size_t, size, ) F(uint64_t, offset, = 0) F(int, rwFlags, = 0)
COOP_IO_DECLARATIONS(Write, WRITE_ARGS)

// Fixed-buffer overloads (WRITE_FIXED): same names, selected by the buffer type.
//
#define WRITE_FIXED_ARGS(F) \
    F(FixedBuffer, buf, ) F(size_t, size, ) F(uint64_t, offset, = 0) F(int, rwFlags, = 0)
COOP_IO_DECLARATIONS(Write, WRITE_FIXED_ARGS)

// Preserve 4-arg + timeout call signature for FixedBuffer callers omitting rwFlags.
//
inline bool Write(Handle& handle, FixedBuffer buf, size_t size, uint64_t offset,
                  time::Interval timeout)
{
    return Write(handle, buf, size, offset, 0, timeout);
}

inline int Write(Descriptor& desc, FixedBuffer buf, size_t size, uint64_t offset,
                 time::Interval timeout)
{
    return Write(desc, buf, size, offset, 0, timeout);
}

inline int WriteKill(Descriptor& desc, FixedBuffer buf, size_t size, uint64_t offset,
                     time::Interval timeout)
{
    return WriteKill(desc, buf, size, offset, 0, timeout);
}

// Explicit positional-write and rwFlags convenience wrappers. All forward through io::Write
// and automatically filter unsupported flags such as kRwfDontCache on pre-6.14 kernels or
// memory-backed filesystems.
//
inline int Pwrite(Descriptor& desc, void const* buf, size_t size, uint64_t offset, int rwFlags = 0)
{
    return Write(desc, buf, size, offset, rwFlags);
}

inline int PwriteKill(Descriptor& desc, void const* buf, size_t size, uint64_t offset,
                      int rwFlags = 0)
{
    return WriteKill(desc, buf, size, offset, rwFlags);
}

inline int WriteFlags(Descriptor& desc, void const* buf, size_t size, uint64_t offset, int rwFlags)
{
    return Write(desc, buf, size, offset, rwFlags);
}

inline int WriteFlagsKill(Descriptor& desc, void const* buf, size_t size, uint64_t offset,
                          int rwFlags)
{
    return WriteKill(desc, buf, size, offset, rwFlags);
}

} // end namespace io
} // end namespace coop

#ifndef COOP_IO_KEEP_ARGS
#undef WRITE_ARGS
#undef WRITE_FIXED_ARGS
#endif
