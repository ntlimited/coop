#include "coop/burst.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "coop/debug_borrow.h"
#include "coop/thunk.h"

namespace coop
{

namespace
{

std::atomic<bool> s_poisonVolatileVectorsOnExit{true};

#ifndef NDEBUG
[[gnu::noinline]] void PoisonVolatileVectorRegisters() noexcept
{
    uint64_t const poison = 0x7ff8deaddeadbeefULL;
#if defined(__x86_64__)
    // Use legacy 128-bit SSE2 moves rather than VEX/EVEX encodings so poisoning volatile XMM
    // registers never sets YMM_Hi128, ZMM_Hi256, Hi16_ZMM, or Opmask bits in hardware XINUSE.
    //
    __asm__ __volatile__(
        "movq %0, %%xmm0\n\t"
        "pshufd $0x44, %%xmm0, %%xmm0\n\t"
        "movdqa %%xmm0, %%xmm1\n\t"
        "movdqa %%xmm0, %%xmm2\n\t"
        "movdqa %%xmm0, %%xmm3\n\t"
        "movdqa %%xmm0, %%xmm4\n\t"
        "movdqa %%xmm0, %%xmm5\n\t"
        "movdqa %%xmm0, %%xmm6\n\t"
        "movdqa %%xmm0, %%xmm7\n\t"
        "movdqa %%xmm0, %%xmm8\n\t"
        "movdqa %%xmm0, %%xmm9\n\t"
        "movdqa %%xmm0, %%xmm10\n\t"
        "movdqa %%xmm0, %%xmm11\n\t"
        "movdqa %%xmm0, %%xmm12\n\t"
        "movdqa %%xmm0, %%xmm13\n\t"
        "movdqa %%xmm0, %%xmm14\n\t"
        "movdqa %%xmm0, %%xmm15\n\t"
        :
        : "r"(poison)
        : "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
          "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
#elif defined(__aarch64__)
    // Poison volatile SIMD registers v0-v7 and v16-v31 while strictly preserving v8-v15, whose
    // low 64-bit halves (d8-d15) are callee-saved under AAPCS64.
    //
    __asm__ __volatile__(
        "dup v0.2d,  %0\n\t"
        "dup v1.2d,  %0\n\t"
        "dup v2.2d,  %0\n\t"
        "dup v3.2d,  %0\n\t"
        "dup v4.2d,  %0\n\t"
        "dup v5.2d,  %0\n\t"
        "dup v6.2d,  %0\n\t"
        "dup v7.2d,  %0\n\t"
        "dup v16.2d, %0\n\t"
        "dup v17.2d, %0\n\t"
        "dup v18.2d, %0\n\t"
        "dup v19.2d, %0\n\t"
        "dup v20.2d, %0\n\t"
        "dup v21.2d, %0\n\t"
        "dup v22.2d, %0\n\t"
        "dup v23.2d, %0\n\t"
        "dup v24.2d, %0\n\t"
        "dup v25.2d, %0\n\t"
        "dup v26.2d, %0\n\t"
        "dup v27.2d, %0\n\t"
        "dup v28.2d, %0\n\t"
        "dup v29.2d, %0\n\t"
        "dup v30.2d, %0\n\t"
        "dup v31.2d, %0\n\t"
        :
        : "r"(poison)
        : "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
          "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
          "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31");
#else
    (void)poison;
#endif
}
#endif // !NDEBUG

#if defined(__x86_64__)

inline void Cpuid(uint32_t leaf, uint32_t subleaf,
                  uint32_t& eax, uint32_t& ebx, uint32_t& ecx, uint32_t& edx) noexcept
{
    __asm__ __volatile__(
        "cpuid"
        : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
        : "a"(leaf), "c"(subleaf));
}

inline uint64_t XGetBv(uint32_t index) noexcept
{
    uint32_t eax = 0;
    uint32_t edx = 0;
    __asm__ __volatile__(
        "xgetbv"
        : "=a"(eax), "=d"(edx)
        : "c"(index));
    return (static_cast<uint64_t>(edx) << 32) | eax;
}

bool DetectOsXSave(uint32_t& maxLeafOut) noexcept
{
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    Cpuid(0, 0, eax, ebx, ecx, edx);
    maxLeafOut = eax;
    if (maxLeafOut < 1)
    {
        return false;
    }
    Cpuid(1, 0, eax, ebx, ecx, edx);
    // ECX bit 27: OSXSAVE (OS has enabled XSAVE/XRSTOR and XGETBV).
    //
    return (ecx & (1u << 27)) != 0;
}

bool DetectXGetBv1() noexcept
{
    uint32_t maxLeaf = 0;
    if (!DetectOsXSave(maxLeaf) || maxLeaf < 0xDu)
    {
        return false;
    }
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    Cpuid(0xDu, 1u, eax, ebx, ecx, edx);
    // Leaf 0xD subleaf 1 EAX bit 2: XGETBV with ECX=1 (XINUSE) supported.
    //
    return (eax & (1u << 2)) != 0;
}

bool DetectAvx512() noexcept
{
    uint32_t maxLeaf = 0;
    if (!DetectOsXSave(maxLeaf) || maxLeaf < 7u)
    {
        return false;
    }
    // OS must enable SSE (1), YMM (2), Opmask (5), ZMM_Hi256 (6), and Hi16_ZMM (7) = 0xe6.
    //
    uint64_t const xcr0 = XGetBv(0);
    if ((xcr0 & 0xe6ULL) != 0xe6ULL)
    {
        return false;
    }
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    Cpuid(7u, 0u, eax, ebx, ecx, edx);
    // Leaf 7 subleaf 0 EBX bit 16: AVX512F.
    //
    return (ebx & (1u << 16)) != 0;
}

bool DetectAmx() noexcept
{
    uint32_t maxLeaf = 0;
    if (!DetectOsXSave(maxLeaf) || maxLeaf < 7u)
    {
        return false;
    }
    // OS XCR0 must enable XTILECFG (bit 17) and XTILEDATA (bit 18).
    //
    constexpr uint64_t kAmxXcr0Mask = (1ULL << 17) | (1ULL << 18);
    if ((XGetBv(0) & kAmxXcr0Mask) != kAmxXcr0Mask)
    {
        return false;
    }
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    Cpuid(7u, 0u, eax, ebx, ecx, edx);
    // Leaf 7 subleaf 0 EDX bit 24: AMX-TILE.
    //
    if ((edx & (1u << 24)) == 0)
    {
        return false;
    }

    // Request Linux kernel dynamic XSTATE permission for XFEATURE_XTILEDATA (bit 18) across the
    // process thread group and confirm permission was granted.
    //
    constexpr unsigned long kArchGetXcompPerm  = 0x1022UL;
    constexpr unsigned long kArchReqXcompPerm  = 0x1023UL;
    constexpr unsigned long kXFeatureXTileData = 18UL;

    (void)syscall(SYS_arch_prctl, kArchReqXcompPerm, kXFeatureXTileData);
    uint64_t permitted = 0;
    if (syscall(SYS_arch_prctl, kArchGetXcompPerm, &permitted) != 0)
    {
        return false;
    }
    return (permitted & (1ULL << kXFeatureXTileData)) != 0;
}

// Return AVX-512 extended register state components to architectural XSAVE INIT state across both
// Intel Xeon and AMD Zen microarchitectures:
//   - On Intel Xeon, EVEX writes to zmm16..zmm31 and k* writes to k0..k7 (even zeroing idioms)
//     mark XINUSE bits 5 (Opmask) and 7 (Hi16_ZMM) modified, and vzeroupper only clears bits 2
//     (YMM_Hi128) and 6 (ZMM_Hi256).
//   - Standard-form XRSTOR with RFBM = 0xE4 (bits 2, 5, 6, 7) against a 64-byte-aligned XSAVE
//     header with XSTATE_BV == 0 and XCOMP_BV == 0 transitions all four components (1,856 B of
//     extended vector state) back to INIT (XINUSE == 0) in one instruction without touching x87
//     or XMM0..XMM15, preserving the thread's live MXCSR at offset 24 via stmxcsr.
//
__attribute__((noinline, no_sanitize("address"), target("xsave,avx512f")))
void ScrubAvx512State() noexcept
{
    // Standard-form XRSTOR with XSTATE_BV == 0 and XCOMP_BV == 0 in the 64-byte XSAVE header
    // (bytes 512..575) initializes every RFBM-selected component from hardware INIT state without
    // reading extended bytes >= 576, reading only MXCSR (bytes 24..27) and the XSAVE header.
    // Stack-allocate the 64-byte-aligned 576-byte frame so zero thread_local storage is used.
    //
    uint8_t raw[576 + 64]{};
    uintptr_t const p = (reinterpret_cast<uintptr_t>(raw) + 63u) & ~uintptr_t(63u);
    uint8_t* const area = reinterpret_cast<uint8_t*>(p);
    uint32_t const maskLo = 0xE4u;
    uint32_t const maskHi = 0u;
    __asm__ __volatile__(
        "stmxcsr 24(%0)\n\t"
        "xrstor (%0)\n\t"
        :
        : "r"(area), "a"(maskLo), "d"(maskHi)
        : "memory",
          "zmm16", "zmm17", "zmm18", "zmm19",
          "zmm20", "zmm21", "zmm22", "zmm23",
          "zmm24", "zmm25", "zmm26", "zmm27",
          "zmm28", "zmm29", "zmm30", "zmm31",
          "k0", "k1", "k2", "k3", "k4", "k5", "k6", "k7");
}

// Return Intel AMX XTILECFG (bit 17, 64 B) and XTILEDATA (bit 18, 8192 B) to XSAVE INIT state.
//
__attribute__((noinline, target("amx-tile")))
void ScrubAmxTiles() noexcept
{
    __asm__ __volatile__("tilerelease" : : : "memory");
}

__attribute__((noinline, target("amx-tile")))
void LoadAmxTileCfgHw(void const* cfg) noexcept
{
    __asm__ __volatile__("ldtilecfg (%0)" : : "r"(cfg) : "memory");
}

#endif // defined(__x86_64__)

} // end anonymous namespace

namespace detail
{

void SetBurstVectorPoisoning(bool enabled) noexcept
{
    s_poisonVolatileVectorsOnExit.store(enabled, std::memory_order_relaxed);
}

bool BurstVectorPoisoningEnabled() noexcept
{
    return s_poisonVolatileVectorsOnExit.load(std::memory_order_relaxed);
}

void EnterNoYield(char const* site) noexcept
{
    Cooperator* co = Cooperator::thread_cooperator;
    assert(co != nullptr && "NoYieldScope requires an active Cooperator thread");
    if (co->m_noYieldDepth++ == 0)
    {
        co->m_noYieldSite = site != nullptr ? site : "<unknown>";
    }
}

void ExitNoYield() noexcept
{
    Cooperator* co = Cooperator::thread_cooperator;
    assert(co != nullptr && co->m_noYieldDepth > 0 && "mismatched NoYieldScope exit");
    if (--co->m_noYieldDepth != 0)
    {
        return;
    }
    co->m_noYieldSite = nullptr;

#ifndef NDEBUG
    if (s_poisonVolatileVectorsOnExit.load(std::memory_order_relaxed))
    {
        PoisonVolatileVectorRegisters();
    }

    if (co->IsAdversarial() && !InThunk() && co->BurstScratchOffset() == 0)
    {
        Context* ctx = co->Scheduled();
        if (ctx != nullptr &&
            ctx->m_state == SchedulerState::RUNNING &&
            ctx->m_epochState.traversal.IsUnpinned() &&
            debug::GetBorrowState(ctx)->count == 0 &&
            std::uncaught_exceptions() == 0)
        {
            ctx->SchedulingCheckpoint();
        }
    }
#endif
}

[[noreturn, gnu::cold]] void FailNoYieldViolation(
    Cooperator const* co, char const* action) noexcept
{
    char const* const site = (co != nullptr && co->NoYieldSite() != nullptr)
        ? co->NoYieldSite()
        : "<unknown>";
    unsigned const depth = co != nullptr ? co->NoYieldDepth() : 0u;
    fprintf(stderr,
            "coop: illegal suspension (%s) inside NoYieldScope (depth=%u, outermost site=%s)\n",
            action != nullptr ? action : "suspend",
            depth,
            site);
    fflush(stderr);
    abort();
}

} // end namespace detail

COOP_PRESERVE_ALL [[gnu::noinline, gnu::cold]] bool ColdYield(bool force) noexcept
{
    Cooperator* co = Cooperator::thread_cooperator;
    detail::AssertYieldAllowed(co, "ColdYield");
    Context* ctx = co != nullptr ? co->Scheduled() : nullptr;
    assert(ctx != nullptr && "ColdYield requires a scheduled Context");
    return ctx->Yield(force);
}

namespace reg
{

bool Avx512Supported() noexcept
{
#if defined(__x86_64__)
    static bool const s_supported = DetectAvx512();
    return s_supported;
#else
    return false;
#endif
}

bool AmxSupported() noexcept
{
#if defined(__x86_64__)
    static bool const s_supported = DetectAmx();
    return s_supported;
#else
    return false;
#endif
}

uint64_t XInUseMask() noexcept
{
#if defined(__x86_64__)
    static bool const s_hasXGetBv1 = DetectXGetBv1();
    return s_hasXGetBv1 ? XGetBv(1) : 0ULL;
#else
    return 0ULL;
#endif
}

namespace detail
{

void LoadAmxTileConfig(TileConfig const* cfg) noexcept
{
    assert(cfg != nullptr);
    assert(AmxSupported() && "AmxTileLease used when AmxSupported() is false");
#if defined(__x86_64__)
    if (AmxSupported())
    {
        LoadAmxTileCfgHw(cfg);
    }
#else
    (void)cfg;
#endif
}

} // end namespace detail

} // end namespace reg

void Cooperator::ScrubDirtyXStateSlow() noexcept
{
    uint8_t const dirty = m_dirtyXState;
    m_dirtyXState = 0;

    if (dirty & reg::kDirtyAmxTiles)
    {
        m_activeTileCfgHash = 0;
#if defined(__x86_64__)
        if (reg::AmxSupported())
        {
            ScrubAmxTiles();
        }
#endif
    }

    if (dirty & reg::kDirtyHiZmm)
    {
#if defined(__x86_64__)
        if (reg::Avx512Supported())
        {
            ScrubAvx512State();
        }
#endif
    }
}

uint8_t* Cooperator::AllocateBurstScratchSlow() noexcept
{
    if (m_burstScratchBase != nullptr)
    {
        return m_burstScratchBase;
    }

    size_t const requested = m_config.burstScratchBytes;
    if (requested == 0)
    {
        return nullptr;
    }

    // Round capacity to a 64-byte multiple and align the base to 4096 bytes so both
    // MADV_HUGEPAGE and relative-offset alignments up to 4096 bytes hold unconditionally.
    //
    size_t const capacity = (requested + 63u) & ~size_t(63u);
    void* raw = nullptr;
    if (posix_memalign(&raw, BurstScratchLease::kMaxAlignment, capacity) != 0 || raw == nullptr)
    {
        return nullptr;
    }

#ifdef MADV_HUGEPAGE
    if (capacity >= 4096)
    {
        (void)madvise(raw, capacity, MADV_HUGEPAGE);
    }
#endif

    COOP_ASAN_POISON(raw, capacity);
    m_burstScratchBase = static_cast<uint8_t*>(raw);
    m_burstScratchCapacity = capacity;
    m_burstScratchOffset = 0;
    return m_burstScratchBase;
}

void Cooperator::FreeBurstScratch() noexcept
{
    if (m_burstScratchBase != nullptr)
    {
        assert(m_burstScratchOffset == 0 &&
               "Cooperator destroyed with active BurstScratchLease");
        COOP_ASAN_UNPOISON(m_burstScratchBase, m_burstScratchCapacity);
        free(m_burstScratchBase);
        m_burstScratchBase = nullptr;
        m_burstScratchCapacity = 0;
        m_burstScratchOffset = 0;
    }
}

} // end namespace coop
