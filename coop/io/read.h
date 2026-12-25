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

#define READ_ARGS(F) F(void*, buf, ) F(size_t, size, ) F(uint64_t, offset, = 0) F(int, rwFlags, = 0)
COOP_IO_DECLARATIONS(Read, READ_ARGS)

// Fixed-buffer overloads (READ_FIXED): same names, selected by the buffer type.
//
#define READ_FIXED_ARGS(F) \
    F(FixedBuffer, buf, ) F(size_t, size, ) F(uint64_t, offset, = 0) F(int, rwFlags, = 0)
COOP_IO_DECLARATIONS(Read, READ_FIXED_ARGS)

// Preserve 4-arg + timeout call signature for FixedBuffer callers omitting rwFlags.
//
inline bool Read(Handle& handle, FixedBuffer buf, size_t size, uint64_t offset,
                 time::Interval timeout)
{
    return Read(handle, buf, size, offset, 0, timeout);
}

inline int Read(Descriptor& desc, FixedBuffer buf, size_t size, uint64_t offset,
                time::Interval timeout)
{
    return Read(desc, buf, size, offset, 0, timeout);
}

inline int ReadKill(Descriptor& desc, FixedBuffer buf, size_t size, uint64_t offset,
                    time::Interval timeout)
{
    return ReadKill(desc, buf, size, offset, 0, timeout);
}

// Explicit positional-read and rwFlags convenience wrappers. All forward through io::Read
// and automatically filter unsupported flags such as kRwfDontCache on pre-6.14 kernels or
// memory-backed filesystems.
//
inline int Pread(Descriptor& desc, void* buf, size_t size, uint64_t offset, int rwFlags = 0)
{
    return Read(desc, buf, size, offset, rwFlags);
}

inline int PreadKill(Descriptor& desc, void* buf, size_t size, uint64_t offset, int rwFlags = 0)
{
    return ReadKill(desc, buf, size, offset, rwFlags);
}

inline int ReadFlags(Descriptor& desc, void* buf, size_t size, uint64_t offset, int rwFlags)
{
    return Read(desc, buf, size, offset, rwFlags);
}

inline int ReadFlagsKill(Descriptor& desc, void* buf, size_t size, uint64_t offset, int rwFlags)
{
    return ReadKill(desc, buf, size, offset, rwFlags);
}

} // end namespace io
} // end namespace coop

#ifndef COOP_IO_KEEP_ARGS
#undef READ_ARGS
#undef READ_FIXED_ARGS
#endif
