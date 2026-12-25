#pragma once

#include "coop/cooperative_destructor.h"
#include "coop/detail/embedded_list.h"

namespace coop
{

namespace io { struct Uring; }
inline io::Uring* GetUring();

namespace io
{

struct Handle;

// Tag type for opting a descriptor into io_uring fd registration
//
struct Registered {};
inline constexpr Registered registered;

// Tag type for wrapping a descriptor without taking ownership. The fd will not be closed on
// destruction. Use when the fd lifetime is managed elsewhere (e.g. by the containing object).
//
struct Borrowed {};
inline constexpr Borrowed borrowed;

// A Descriptor (as in "file descriptor") is our wrapper for file/socket operations. We mirror its
// usage with being a largely passive set of state that is passed into methods which actually do the
// work (see operations.h)
//
struct Descriptor : EmbeddedListHookups<Descriptor>, CooperativeDestructor
{
    Descriptor(int fd, Uring* ring = GetUring());
    Descriptor(Registered, int fd, Uring* ring = GetUring());
    Descriptor(Borrowed, int fd, Uring* ring = GetUring());

    ~Descriptor();

    int Close();

    // Release ownership of the fd without closing it. Returns the fd value. After this call the
    // descriptor is empty (m_fd == -1) and the destructor will not close.
    //
    int Release();

    // TODO lock down the guts
    //
    Uring* m_ring;

    int32_t         m_fd;

    // Index into the uring's registered fd table, or -1 if not registered
    //
    friend struct Uring;
    int             m_registeredIndex;

    int             m_result;
    bool            m_owned;

    // Cached per-descriptor support for RWF_DONTCACHE on kernels that understand the flag
    // (0 = unprobed, 1 = supported, 2 = unsupported by the backing filesystem such as tmpfs).
    // Lives in tail padding after m_owned so Descriptor size is unchanged.
    //
    uint8_t         m_dontCacheState{0};

    friend struct Handle;
    EmbeddedList<Handle> m_handles;
};

} // end namespace coop::io
} // end namespace coop

#include "coop/self.h"
