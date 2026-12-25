#pragma once

#include <cerrno>
#include <linux/fs.h>

namespace coop
{

namespace io
{

struct Descriptor;

// Per-operation page-cache eviction hint (Linux 6.14+).
//
// Bulk scans, point lookups outside the hot working set, and background flushes often want
// page-cache coherency without polluting resident pages. RWF_DONTCACHE instructs the kernel
// to drop clean pages instantiated by the read or write upon completion while leaving pages
// that were already resident untouched.
//
// Older kernels (pre-6.14) and memory-backed filesystems without FOP_DONTCACHE (tmpfs,
// ramfs, overlayfs) reject the flag with -EOPNOTSUPP or -EINVAL. The helpers below probe
// support lazily and strip the flag when unsupported so callers can pass kRwfDontCache
// unconditionally across mixed kernel and filesystem environments.
//
inline constexpr int kRwfDontCache = 0x80;

#ifdef RWF_DONTCACHE
static_assert(kRwfDontCache == RWF_DONTCACHE, "kRwfDontCache must match Linux RWF_DONTCACHE");
#endif

// Returns true when the running kernel supports RWF_DONTCACHE on disk-backed filesystems.
// Probed lazily once per process with zero heap allocation and cached in an atomic flag.
//
bool DontCacheSupported() noexcept;

namespace detail
{

int FilterDescriptorRwFlags(Descriptor& desc, int rwFlags) noexcept;

} // end namespace detail

// Strip kRwfDontCache when the running kernel does not support RWF_DONTCACHE. When
// kRwfDontCache is not set in rwFlags, returns immediately with a single bit test.
//
inline int FilterSupportedRwFlags(int rwFlags) noexcept
{
    if ((rwFlags & kRwfDontCache) == 0)
    {
        return rwFlags;
    }
    return DontCacheSupported() ? rwFlags : (rwFlags & ~kRwfDontCache);
}

// Strip kRwfDontCache when either the running kernel or this descriptor's backing filesystem
// does not support RWF_DONTCACHE. The per-descriptor filesystem check runs at most once per
// Descriptor lifetime when kRwfDontCache is actually requested on a 6.14+ kernel.
//
inline int FilterSupportedRwFlags(Descriptor& desc, int rwFlags) noexcept
{
    if ((rwFlags & kRwfDontCache) == 0)
    {
        return rwFlags;
    }
    return detail::FilterDescriptorRwFlags(desc, rwFlags);
}

// Record an unexpected -EOPNOTSUPP / -EINVAL rejection on a descriptor whose operation
// carried kRwfDontCache (for example, a FUSE or network filesystem without FOP_DONTCACHE on
// a 6.14+ kernel) so subsequent operations strip the flag upfront and blocking callers can
// transparently retry once without it.
//
bool ShouldRetryWithoutDontCache(
    Descriptor& desc, int effectiveRwFlags, int cqeResult) noexcept;

} // end namespace io
} // end namespace coop
