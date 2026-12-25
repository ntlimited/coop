#include "rw_flags.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/statfs.h>
#include <sys/uio.h>
#include <unistd.h>

#include "descriptor.h"

#include "coop/detail/memory_order.h"

namespace coop
{

namespace io
{

namespace
{

// Linux superblock magic constants for memory, virtual, and network/FUSE filesystems that lack
// FOP_DONTCACHE even on kernels >= 6.14 because they have no local block store supporting
// IOCB_DONTCACHE page eviction.
//
constexpr uint64_t kTmpfsMagic     = 0x01021994ULL;
constexpr uint64_t kRamfsMagic     = 0x858458f6ULL;
constexpr uint64_t kOverlayfsMagic = 0x794c7630ULL;
constexpr uint64_t kPipefsMagic    = 0x50495045ULL;
constexpr uint64_t kSockfsMagic    = 0x534f434bULL;
constexpr uint64_t kNfsMagic       = 0x00006969ULL;
constexpr uint64_t kFuseMagic      = 0x65735546ULL;
constexpr uint64_t kFuseCtlMagic   = 0x65735543ULL;
constexpr uint64_t kCifsMagic      = 0xff534d42ULL;
constexpr uint64_t kSmb2Magic      = 0xfe534d42ULL;
constexpr uint64_t k9pMagic        = 0x01021997ULL;

bool IsNonCachingCapableFsType(uint64_t fsType) noexcept
{
    // Compare low 32 bits as unsigned to handle signed 32-bit __fsword_t sign-extension on
    // architectures or libcs where f_type is signed long.
    //
    uint32_t const magic = static_cast<uint32_t>(fsType);
    return magic != static_cast<uint32_t>(kTmpfsMagic) &&
           magic != static_cast<uint32_t>(kRamfsMagic) &&
           magic != static_cast<uint32_t>(kOverlayfsMagic) &&
           magic != static_cast<uint32_t>(kPipefsMagic) &&
           magic != static_cast<uint32_t>(kSockfsMagic) &&
           magic != static_cast<uint32_t>(kNfsMagic) &&
           magic != static_cast<uint32_t>(kFuseMagic) &&
           magic != static_cast<uint32_t>(kFuseCtlMagic) &&
           magic != static_cast<uint32_t>(kCifsMagic) &&
           magic != static_cast<uint32_t>(kSmb2Magic) &&
           magic != static_cast<uint32_t>(k9pMagic);
}

int OpenProbeTempFile(char const* dir, char const* mkstempPrefix) noexcept
{
#ifdef O_TMPFILE
    int fd = ::open(dir, O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
    if (fd >= 0)
    {
        return fd;
    }
#endif

    char tmpl[64];
    size_t const len = std::strlen(mkstempPrefix);
    if (len + 7 > sizeof(tmpl))
    {
        return -1;
    }
    std::memcpy(tmpl, mkstempPrefix, len);
    std::memcpy(tmpl + len, "XXXXXX", 7);

    int fallbackFd = ::mkostemp(tmpl, O_CLOEXEC);
    if (fallbackFd >= 0)
    {
        ::unlink(tmpl);
    }
    return fallbackFd;
}

bool ProbeDontCacheKernel() noexcept
{
    struct Candidate
    {
        char const* dir;
        char const* prefix;
    };

    // Probe disk-backed directories ahead of /tmp because /tmp is commonly tmpfs on 6.14+
    // hosts while /var/tmp and the working directory sit on ext4/XFS.
    //
    static constexpr Candidate kCandidates[] = {
        { "/var/tmp", "/var/tmp/.coop_rwf_" },
        { ".",        "./.coop_rwf_" },
        { "/tmp",     "/tmp/.coop_rwf_" },
    };

    for (auto const& c : kCandidates)
    {
        int const fd = OpenProbeTempFile(c.dir, c.prefix);
        if (fd < 0)
        {
            continue;
        }

        // A 1-byte preadv2 on an empty file (at EOF) forces the VFS into do_iter_readv_writev
        // and kiocb_set_rw_flags — a 0-byte iovec short-circuits before flag validation! On
        // kernels supporting RWF_DONTCACHE and a filesystem with FOP_DONTCACHE, this returns 0
        // (EOF) without touching storage.
        //
        char dummy = 0;
        struct iovec iov{ &dummy, 1 };
        ssize_t const ret = ::preadv2(fd, &iov, 1, 0, kRwfDontCache);
        ::close(fd);

        if (ret >= 0)
        {
            return true;
        }

        // Continue probing remaining candidates when a particular mount rejects RWF_DONTCACHE
        // (for example NFS, FUSE, exfat, or tmpfs on /var/tmp while `.` sits on ext4/XFS).
        //
    }

    return false;
}

// -1 = unprobed, 0 = unsupported, 1 = supported.
//
std::atomic<int8_t> s_dontCacheState{-1};

} // end anonymous namespace

bool DontCacheSupported() noexcept
{
    int8_t state = s_dontCacheState.load(coop::detail::kLoadFlag);
    if (state >= 0) [[likely]]
    {
        return state != 0;
    }

    bool const supported = ProbeDontCacheKernel();
    s_dontCacheState.store(supported ? int8_t{1} : int8_t{0}, coop::detail::kStoreFlag);
    return supported;
}

namespace detail
{

int FilterDescriptorRwFlags(Descriptor& desc, int rwFlags) noexcept
{
    if (!DontCacheSupported())
    {
        return rwFlags & ~kRwfDontCache;
    }

    uint8_t state = desc.m_dontCacheState;
    if (state == 0)
    {
        struct statfs sfs{};
        if (desc.m_fd >= 0 &&
            ::fstatfs(desc.m_fd, &sfs) == 0 &&
            IsNonCachingCapableFsType(static_cast<uint64_t>(sfs.f_type)))
        {
            state = 1;
        }
        else
        {
            state = 2;
        }
        desc.m_dontCacheState = state;
    }

    return (state == 1) ? rwFlags : (rwFlags & ~kRwfDontCache);
}

} // end namespace detail

bool ShouldRetryWithoutDontCache(
    Descriptor& desc, int effectiveRwFlags, int cqeResult) noexcept
{
    if ((effectiveRwFlags & kRwfDontCache) != 0 &&
        (cqeResult == -EOPNOTSUPP || cqeResult == -EINVAL)) [[unlikely]]
    {
        desc.m_dontCacheState = 2;
        return true;
    }
    return false;
}

} // end namespace io
} // end namespace coop
