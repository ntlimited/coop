#include "patch.h"

#if COOP_PERF_MODE == 2

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <sys/mman.h>
#include <unistd.h>
#include <spdlog/spdlog.h>

#include "coop/cooperator.h"

namespace coop
{
namespace perf
{

namespace
{

// Layout of each entry in the coop_perf_sites ELF section, emitted by COOP_PERF_INC.
//
struct SectionEntry
{
    uint64_t addr;          // address of the JMP/NOP instruction
    uint32_t counterId;     // Counter enum value
    uint32_t pad;
};

// Saved state per probe site for enable/disable toggling.
//
struct ProbeSite
{
    uint8_t* addr;
    uint8_t  origBytes[5];  // enough for both JEB (2 bytes) and JMP (5 bytes)
    uint8_t  origLen;       // instruction length (2, 4, or 5)
    uint32_t counterId;
};

#if defined(__x86_64__)
// Canonical NOP encodings for x86-64.
//
static const uint8_t s_nop2[] = {0x66, 0x90};                          // xchg ax,ax
static const uint8_t s_nop5[] = {0x0f, 0x1f, 0x44, 0x00, 0x00};       // nopl 0(%rax,%rax,1)
#elif defined(__aarch64__)
// AArch64 NOP encoding — all instructions are 4 bytes.
//
static const uint8_t s_nop4[] = {0x1f, 0x20, 0x03, 0xd5};             // nop (0xD503201F LE)
#endif

// Linker-generated symbols bounding the coop_perf_sites section. Weak so that binaries
// with no probe sites (mode 0/1 builds) still link cleanly.
//
extern "C"
{
    extern char __start_coop_perf_sites[] __attribute__((weak));
    extern char __stop_coop_perf_sites[] __attribute__((weak));
}

static std::mutex s_patchMutex;
static ProbeSite* s_sites = nullptr;
static size_t     s_siteCount = 0;
static bool       s_initialized = false;
static Family     s_enabledFamilies{};

static uintptr_t PageMask() noexcept
{
    static const uintptr_t s_mask = []() noexcept -> uintptr_t
    {
        const long ps = sysconf(_SC_PAGESIZE);
        if (ps > 0 && (static_cast<uintptr_t>(ps) & (static_cast<uintptr_t>(ps) - 1)) == 0)
        {
            return static_cast<uintptr_t>(ps) - 1;
        }
        return 4096UL - 1;
    }();
    return s_mask;
}

// Verify no sibling thread is concurrently executing cooperator text pages. Unaligned multi-byte
// x86-64 JMP<->NOP rewrites are unsafe as cross-modifying code (Intel SDM 9.1.3) without a
// stop-the-world / INT3+IPI protocol, so live patching is permitted only pre-launch / post-join
// (0 active cooperators) or synchronously from the sole active cooperator thread itself.
//
static bool CanPatchTextSafely()
{
    size_t activeCount = 0;
    bool callerIsSoleActive = false;
    Cooperator* self = Cooperator::thread_cooperator;

    Cooperator::VisitRegistry([&](Cooperator* co) -> bool
    {
        ++activeCount;
        if (activeCount == 1 && self != nullptr && co == self)
        {
            callerIsSoleActive = true;
        }
        else
        {
            callerIsSoleActive = false;
        }
        return activeCount <= 1;
    });

    if (activeCount == 0 || (activeCount == 1 && callerIsSoleActive))
    {
        return true;
    }

    SPDLOG_WARN("perf: refusing live text patching while {} cooperator(s) active "
                "(caller_on_cooperator={})",
                activeCount, self != nullptr);
    return false;
}

// Patch `len` bytes at `addr`. Queries the kernel's actual page size (supporting 4K, 16K, and 64K
// pages), checks mprotect return status so W^X policies fail closed rather than faulting in memcpy,
// and flushes icache on AArch64.
//
static bool PatchBytes(uint8_t* addr, const uint8_t* bytes, size_t len) noexcept
{
    const uintptr_t mask      = PageMask();
    const uintptr_t pageStart = reinterpret_cast<uintptr_t>(addr) & ~mask;
    const uintptr_t pageEnd   = (reinterpret_cast<uintptr_t>(addr) + len + mask) & ~mask;
    const size_t    pageLen   = pageEnd - pageStart;

    if (mprotect(reinterpret_cast<void*>(pageStart), pageLen,
                 PROT_READ | PROT_WRITE | PROT_EXEC) != 0)
    {
        SPDLOG_WARN("perf: mprotect(RWX) failed at {:p} (len={}, errno={}), aborting patch",
                    static_cast<void*>(addr), pageLen, errno);
        return false;
    }

    memcpy(addr, bytes, len);

    if (mprotect(reinterpret_cast<void*>(pageStart), pageLen, PROT_READ | PROT_EXEC) != 0)
    {
        SPDLOG_WARN("perf: mprotect(RX) restore failed at {:p} (len={}, errno={})",
                    static_cast<void*>(addr), pageLen, errno);
    }

#if defined(__aarch64__)
    // AArch64 has non-coherent icache — must explicitly flush after code patching.
    //
    __builtin___clear_cache(reinterpret_cast<char*>(addr),
                            reinterpret_cast<char*>(addr + len));
#endif
    return true;
}

static void InitSitesLocked()
{
    if (s_initialized) return;
    s_initialized = true;

    if (!__start_coop_perf_sites || !__stop_coop_perf_sites)
    {
        SPDLOG_WARN("perf: no probe sites found (section missing)");
        return;
    }

    auto* begin = reinterpret_cast<SectionEntry*>(__start_coop_perf_sites);
    auto* end   = reinterpret_cast<SectionEntry*>(__stop_coop_perf_sites);
    size_t count = end - begin;

    if (count == 0) return;

    // Allocate the site table (one-time, never freed).
    //
    s_sites = new ProbeSite[count];
    s_siteCount = 0;

    for (size_t i = 0; i < count; i++)
    {
        auto* entry = &begin[i];
        auto* addr = reinterpret_cast<uint8_t*>(entry->addr);

        ProbeSite site;
        site.addr = addr;
        site.counterId = entry->counterId;

#if defined(__x86_64__)
        // Detect JMP instruction encoding.
        //
        if (addr[0] == 0xEB)
        {
            // JEB rel8 — 2-byte short jump
            //
            site.origLen = 2;
        }
        else if (addr[0] == 0xE9)
        {
            // JMP rel32 — 5-byte near jump
            //
            site.origLen = 5;
        }
        else
        {
            // Unexpected instruction at probe site — skip.
            //
            SPDLOG_WARN("perf: unexpected opcode 0x{:02x} at probe site {:p}, skipping",
                        addr[0], static_cast<void*>(addr));
            continue;
        }
#elif defined(__aarch64__)
        // AArch64: all instructions are 4 bytes. Detect unconditional branch (B).
        // B encoding: 0x14000000 | imm26 — top 6 bits are 000101.
        //
        {
            uint32_t insn;
            memcpy(&insn, addr, 4);
            if ((insn >> 26) == 0x05)
            {
                site.origLen = 4;
            }
            else
            {
                SPDLOG_WARN("perf: unexpected insn 0x{:08x} at probe site {:p}, skipping",
                            insn, static_cast<void*>(addr));
                continue;
            }
        }
#endif

        memcpy(site.origBytes, addr, site.origLen);
        s_sites[s_siteCount++] = site;
    }

    SPDLOG_INFO("perf: initialized {} probe sites", s_siteCount);
}

static bool ApplyFamiliesLocked(Family target)
{
    InitSitesLocked();
    if (target == s_enabledFamilies)
    {
        return true;
    }
    if (!CanPatchTextSafely())
    {
        return false;
    }

    size_t patchedUntil = 0;
    bool ok = true;
    for (size_t i = 0; i < s_siteCount; i++)
    {
        auto& site = s_sites[i];
        Counter c = static_cast<Counter>(site.counterId);
        Family f = CounterFamily(c);
        bool wasEnabled = HasFamily(s_enabledFamilies, f);
        bool wantEnabled = HasFamily(target, f);

        if (!wasEnabled && wantEnabled)
        {
#if defined(__x86_64__)
            const uint8_t* nop = (site.origLen == 2) ? s_nop2 : s_nop5;
#elif defined(__aarch64__)
            const uint8_t* nop = s_nop4;
#endif
            if (!PatchBytes(site.addr, nop, site.origLen))
            {
                ok = false;
                patchedUntil = i;
                break;
            }
        }
        else if (wasEnabled && !wantEnabled)
        {
            if (!PatchBytes(site.addr, site.origBytes, site.origLen))
            {
                ok = false;
                patchedUntil = i;
                break;
            }
        }
    }

    if (!ok)
    {
        // Best-effort rollback of sites mutated before the failing mprotect so enabled state
        // stays consistent.
        //
        for (size_t i = 0; i < patchedUntil; i++)
        {
            auto& site = s_sites[i];
            Counter c = static_cast<Counter>(site.counterId);
            Family f = CounterFamily(c);
            bool wasEnabled = HasFamily(s_enabledFamilies, f);
            bool wantEnabled = HasFamily(target, f);
            if (!wasEnabled && wantEnabled)
            {
                (void)PatchBytes(site.addr, site.origBytes, site.origLen);
            }
            else if (wasEnabled && !wantEnabled)
            {
#if defined(__x86_64__)
                const uint8_t* nop = (site.origLen == 2) ? s_nop2 : s_nop5;
#elif defined(__aarch64__)
                const uint8_t* nop = s_nop4;
#endif
                (void)PatchBytes(site.addr, nop, site.origLen);
            }
        }
        return false;
    }

    s_enabledFamilies = target;
    return true;
}

} // end anonymous namespace

void Enable(Family families)
{
    std::lock_guard<std::mutex> lock(s_patchMutex);
    Family target = s_enabledFamilies | families;
    if (ApplyFamiliesLocked(target))
    {
        SPDLOG_INFO("perf: enabled families 0x{:x} (now 0x{:x})",
                    static_cast<uint64_t>(families), static_cast<uint64_t>(s_enabledFamilies));
    }
}

void Disable(Family families)
{
    std::lock_guard<std::mutex> lock(s_patchMutex);
    Family target = s_enabledFamilies & ~families;
    if (ApplyFamiliesLocked(target))
    {
        SPDLOG_INFO("perf: disabled families 0x{:x} (now 0x{:x})",
                    static_cast<uint64_t>(families), static_cast<uint64_t>(s_enabledFamilies));
    }
}

void SetFamilies(Family families)
{
    std::lock_guard<std::mutex> lock(s_patchMutex);
    if (ApplyFamiliesLocked(families))
    {
        SPDLOG_INFO("perf: set families to 0x{:x}", static_cast<uint64_t>(s_enabledFamilies));
    }
}

void Toggle()
{
    std::lock_guard<std::mutex> lock(s_patchMutex);
    Family target = (s_enabledFamilies != Family{}) ? Family{} : Family::All;
    (void)ApplyFamiliesLocked(target);
}

Family EnabledFamilies()
{
    std::lock_guard<std::mutex> lock(s_patchMutex);
    return s_enabledFamilies;
}

bool IsEnabled()
{
    std::lock_guard<std::mutex> lock(s_patchMutex);
    return s_enabledFamilies != Family{};
}

size_t ProbeCount()
{
    std::lock_guard<std::mutex> lock(s_patchMutex);
    InitSitesLocked();
    return s_siteCount;
}

} // end namespace coop::perf
} // end namespace coop

#endif // COOP_PERF_MODE == 2
