#pragma once

#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <type_traits>
#include <utility>

#include "coop/cooperator.h"
#include "coop/detail/asan_fiber.h"

// COOP_BURST_CHECKS_ACTIVE — 1 in debug builds or when COOP_ENABLE_BURST_CHECKS is explicitly
// requested; 0 in release builds so NoYieldScope compiles down to zero bytes and zero machine
// instructions.
//
#if !defined(NDEBUG) || defined(COOP_ENABLE_BURST_CHECKS)
#  define COOP_BURST_CHECKS_ACTIVE 1
#else
#  define COOP_BURST_CHECKS_ACTIVE 0
#endif

// COOP_PRESERVE_NONE — caller-saves-everything calling convention for non-yielding burst step
// kernels (supported by Clang 21+ on both x86_64 and aarch64). Expands to empty on GCC so CMake
// GCC builds remain source- and ABI-compatible within each translation unit.
//
// For function definitions, place at the start of the declaration:
//   COOP_PRESERVE_NONE uint64_t Step(coop::BurstToken, State* s, uint64_t acc);
// For function-pointer aliases, either derive from decltype(&Step) or place after the parameter
// clause:
//   using StepFn = uint64_t (*)(coop::BurstToken, State*, uint64_t) COOP_PRESERVE_NONE;
//
#if defined(__clang__) && (defined(__x86_64__) || defined(__aarch64__)) && \
    __has_cpp_attribute(clang::preserve_none)
#  define COOP_PRESERVE_NONE [[clang::preserve_none]]
#  define COOP_HAVE_PRESERVE_NONE 1
#else
#  define COOP_PRESERVE_NONE
#  define COOP_HAVE_PRESERVE_NONE 0
#endif

// COOP_PRESERVE_ALL — callee-saves-almost-everything calling convention for cold slow-path hooks
// invoked from register-dense vector or interpreter loops. Keeps spill/fill sequences inside the
// cold callee's prologue/epilogue rather than inflating the hot caller's loop body.
//
#if defined(__clang__) && (defined(__x86_64__) || defined(__aarch64__)) && \
    __has_cpp_attribute(clang::preserve_all)
#  define COOP_PRESERVE_ALL [[clang::preserve_all]]
#  define COOP_HAVE_PRESERVE_ALL 1
#else
#  define COOP_PRESERVE_ALL
#  define COOP_HAVE_PRESERVE_ALL 0
#endif

namespace coop
{

struct NoYieldScope;

// Zero-size compile-time capability token proving that the caller holds a live NoYieldScope (or
// a register/scratch/RCU lease that embeds one). Passing BurstToken by value to a non-yielding
// step function consumes zero registers under the x86-64 System V ABI and prevents accidental
// invocation from yielding code paths at compile time.
//
struct BurstToken
{
    constexpr BurstToken(BurstToken const&) noexcept = default;
    constexpr BurstToken& operator=(BurstToken const&) noexcept = default;
    ~BurstToken() noexcept = default;

  private:
    friend struct NoYieldScope;
    explicit constexpr BurstToken() noexcept = default;
};

static_assert(std::is_empty_v<BurstToken>);
static_assert(std::is_trivially_copyable_v<BurstToken>);

namespace detail
{

inline void AssertYieldAllowed(Cooperator const* co, char const* action) noexcept
{
#if COOP_BURST_CHECKS_ACTIVE
    if (co != nullptr && co->NoYieldDepth() != 0) [[unlikely]]
    {
        FailNoYieldViolation(co, action);
    }
#else
    (void)co;
    (void)action;
#endif
}

// Debug-only control for volatile vector register clobbering on outermost NoYieldScope exit.
// Enabled by default in debug builds to surface assembly or calling-convention bugs that assume
// caller-saved SIMD registers survive past a burst boundary.
//
void SetBurstVectorPoisoning(bool enabled) noexcept;
bool BurstVectorPoisoningEnabled() noexcept;

} // end namespace detail

// Lexical region during which the running context promises not to suspend (Yield, Block,
// CoordinateWith, blocking io::*, WaitWithoutYield, or context-switching Spawn/Launch).
//
// Under IKWIAD release builds (NDEBUG && !COOP_ENABLE_BURST_CHECKS), NoYieldScope occupies zero
// bytes when embedded with [[no_unique_address]] and emits zero machine instructions. When burst
// checks are active, construction increments Cooperator::m_noYieldDepth and records the outermost
// site string; any attempt to suspend aborts after printing that site. In debug builds, exiting
// the outermost scope poisons caller-saved vector registers (xmm0-xmm15 on x86-64; v0-v7 and
// v16-v31 on aarch64, preserving callee-saved d8-d15) and offers an adversarial scheduling
// checkpoint when safe.
//
struct [[maybe_unused]] NoYieldScope
{
#if COOP_BURST_CHECKS_ACTIVE
    explicit NoYieldScope(char const* site = __builtin_FUNCTION()) noexcept
    {
        detail::EnterNoYield(site);
    }

    ~NoYieldScope() noexcept
    {
        detail::ExitNoYield();
    }
#else
    constexpr explicit NoYieldScope(char const* /*site*/ = nullptr) noexcept {}
    ~NoYieldScope() noexcept = default;
#endif

    NoYieldScope(NoYieldScope const&) = delete;
    NoYieldScope& operator=(NoYieldScope const&) = delete;
    NoYieldScope(NoYieldScope&&) = delete;
    NoYieldScope& operator=(NoYieldScope&&) = delete;

    constexpr BurstToken Token() const noexcept { return BurstToken{}; }
};

#if !COOP_BURST_CHECKS_ACTIVE
static_assert(std::is_empty_v<NoYieldScope>);
static_assert(sizeof(NoYieldScope) == 1);
static_assert(std::is_trivially_destructible_v<NoYieldScope>);
#endif

// True when burst checks are active and the current cooperator thread is inside a NoYieldScope.
// Always returns false when burst checks are compiled out.
//
inline bool InNoYieldScope() noexcept
{
#if COOP_BURST_CHECKS_ACTIVE
    Cooperator const* co = Cooperator::thread_cooperator;
    return co != nullptr && co->NoYieldDepth() != 0;
#else
    return false;
#endif
}

// Execute a rare slow-path lambda out of line in a cold frame so stack spills, frame setup, and
// any dynamic stack realignment required by the slow path do not pollute the caller's hot loop.
//
template<typename Fn>
[[gnu::noinline, gnu::cold]] decltype(auto) ColdSlowPath(Fn&& fn)
{
    return std::forward<Fn>(fn)();
}

// Execute a noexcept void slow-path hook behind a preserve_all cold call boundary so the callee,
// rather than the hot caller loop, shoulders register preservation around the rare branch.
//
template<typename Fn>
COOP_PRESERVE_ALL [[gnu::noinline, gnu::cold]] void ColdCall(Fn&& fn) noexcept
{
    static_assert(noexcept(std::forward<Fn>(fn)()),
                  "ColdCall requires a noexcept callable");
    std::forward<Fn>(fn)();
}

// Cooperative yield isolated behind a preserve_all cold boundary for hot compute loops that
// periodically check a yield budget between non-yielding bursts. Must not be called inside an
// active NoYieldScope.
//
COOP_PRESERVE_ALL [[gnu::noinline, gnu::cold]] bool ColdYield(bool force = false) noexcept;

namespace reg
{

// Cooperator::m_dirtyXState bitmask flags tracking exotic vector/matrix register state dirtied
// since the last kernel park. ScrubDirtyXState() zeroes these state components right before
// io_uring WaitAndPoll() so the OS kernel skips saving/restoring 2.5 KiB+ of dead XSTATE.
//
inline constexpr uint8_t kDirtyHiZmm    = 1u << 0;
inline constexpr uint8_t kDirtyAmxTiles = 1u << 1;

// Architectural x86-64 XFEATURE bitmasks returned by XGETBV(1) (XINUSE) and XGETBV(0) (XCR0).
//
inline constexpr uint64_t kXInUseSse        = 1ULL << 1;
inline constexpr uint64_t kXInUseYmmHi128   = 1ULL << 2;
inline constexpr uint64_t kXInUseOpmask     = 1ULL << 5;
inline constexpr uint64_t kXInUseZmmHi256   = 1ULL << 6;
inline constexpr uint64_t kXInUseHi16Zmm    = 1ULL << 7;
inline constexpr uint64_t kXInUseAvx512Mask =
    kXInUseYmmHi128 | kXInUseOpmask | kXInUseZmmHi256 | kXInUseHi16Zmm; // 0xe4
inline constexpr uint64_t kXInUseXTileCfg   = 1ULL << 17;
inline constexpr uint64_t kXInUseXTileData  = 1ULL << 18;

// Runtime ISA and OS XSTATE capability queries. Cached after first call; return false / 0 on
// non-x86_64 targets or when either hardware CPUID or OS XCR0 / arch_prctl permission is absent.
//
bool Avx512Supported() noexcept;
bool AmxSupported() noexcept;

// Live hardware XINUSE bitmap via XGETBV(ECX=1) when supported by the CPU; 0 otherwise.
//
uint64_t XInUseMask() noexcept;

// Non-yielding AVX-512 burst lease. Marks kDirtyHiZmm on the owning cooperator (a single byte
// store in release builds) so ScrubDirtyXState() clears zmm16..zmm31, k0..k7, and upper YMM/ZMM
// state before the cooperator thread parks in the kernel.
//
struct [[maybe_unused]] Avx512BurstLease
{
    explicit Avx512BurstLease(char const* site = __builtin_FUNCTION()) noexcept
    : m_noYield(site)
    {
        Cooperator* co = Cooperator::thread_cooperator;
        assert(co != nullptr && "Avx512BurstLease requires an active Cooperator thread");
        co->MarkDirtyXState(kDirtyHiZmm);
    }

    ~Avx512BurstLease() noexcept = default;

    Avx512BurstLease(Avx512BurstLease const&) = delete;
    Avx512BurstLease& operator=(Avx512BurstLease const&) = delete;
    Avx512BurstLease(Avx512BurstLease&&) = delete;
    Avx512BurstLease& operator=(Avx512BurstLease&&) = delete;

    constexpr BurstToken Token() const noexcept { return m_noYield.Token(); }

  private:
    [[no_unique_address]] NoYieldScope m_noYield;
};

// Geometry of one Intel AMX tile register (rows in [1..16], colsb bytes-per-row in [1..64]).
//
struct TileShape
{
    uint8_t  rows{0};
    uint16_t colsb{0};
};

// Architectural 64-byte Intel AMX TILECFG memory layout (SDM Vol. 1 Table 18-1). Reserved fields
// must remain zero or ldtilecfg faults with #GP(0).
//
struct alignas(64) TileConfig
{
    uint8_t  paletteId{0};
    uint8_t  startRow{0};
    uint8_t  reserved0[14]{};
    uint16_t colsb[16]{};
    uint8_t  rows[16]{};

    static constexpr TileConfig MakePalette1(std::initializer_list<TileShape> tiles) noexcept
    {
        TileConfig cfg{};
        cfg.paletteId = 1;
        cfg.startRow = 0;
        size_t idx = 0;
        for (TileShape const& t : tiles)
        {
            if (idx >= 8)
            {
                break;
            }
            cfg.rows[idx] = t.rows;
            cfg.colsb[idx] = t.colsb;
            ++idx;
        }
        return cfg;
    }

    static constexpr TileConfig MakePalette1(TileShape const* tiles, size_t count) noexcept
    {
        TileConfig cfg{};
        cfg.paletteId = 1;
        cfg.startRow = 0;
        size_t const limit = count < 8 ? count : 8;
        for (size_t i = 0; i < limit; ++i)
        {
            cfg.rows[i] = tiles[i].rows;
            cfg.colsb[i] = tiles[i].colsb;
        }
        return cfg;
    }

    // Non-zero 64-bit fingerprint over all 64 bytes of the configuration block. Zero is reserved
    // on Cooperator::m_activeTileCfgHash to represent the unconfigured / post-tilerelease state.
    //
    constexpr uint64_t Hash() const noexcept
    {
        auto const words = std::bit_cast<std::array<uint64_t, 8>>(*this);
        uint64_t h = 0x9e3779b97f4a7c15ULL;
        for (uint64_t w : words)
        {
            uint64_t z = w + 0x9e3779b97f4a7c15ULL;
            z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
            z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
            h ^= z ^ (z >> 31);
            h = (h << 27) | (h >> 37);
            h *= 0x9e3779b97f4a7c15ULL;
        }
        return h != 0 ? h : 1ULL;
    }
};

static_assert(sizeof(TileConfig) == 64);
static_assert(alignof(TileConfig) == 64);

namespace detail
{
    void LoadAmxTileConfig(TileConfig const* cfg) noexcept;
} // end namespace detail

// Non-yielding Intel AMX tile lease. Skips the ~45-cycle ldtilecfg serialization cost when the
// cooperator already holds an identical TileConfig hash from an earlier burst, and marks
// kDirtyAmxTiles so ScrubDirtyXState() issues tilerelease before kernel parking.
//
struct [[maybe_unused]] AmxTileLease
{
    explicit AmxTileLease(TileConfig const& cfg,
                          char const* site = __builtin_FUNCTION()) noexcept
    : AmxTileLease(cfg, cfg.Hash(), site)
    {
    }

    AmxTileLease(TileConfig const& cfg,
                 uint64_t cfgHash,
                 char const* site = __builtin_FUNCTION()) noexcept
    : m_noYield(site)
    {
        Cooperator* co = Cooperator::thread_cooperator;
        assert(co != nullptr && "AmxTileLease requires an active Cooperator thread");
        assert(cfgHash != 0 && "AmxTileLease cfgHash must be non-zero");
        co->MarkDirtyXState(kDirtyAmxTiles);
        if (co->ActiveTileCfgHash() != cfgHash)
        {
            detail::LoadAmxTileConfig(&cfg);
            co->SetActiveTileCfgHash(cfgHash);
            m_loadedConfig = true;
        }
    }

    ~AmxTileLease() noexcept = default;

    AmxTileLease(AmxTileLease const&) = delete;
    AmxTileLease& operator=(AmxTileLease const&) = delete;
    AmxTileLease(AmxTileLease&&) = delete;
    AmxTileLease& operator=(AmxTileLease&&) = delete;

    bool LoadedConfig() const noexcept { return m_loadedConfig; }
    constexpr BurstToken Token() const noexcept { return m_noYield.Token(); }

  private:
    [[no_unique_address]] NoYieldScope m_noYield;
    bool m_loadedConfig{false};
};

// Thread floating-point control modes scoped to a non-yielding burst. Context switches in coop
// intentionally omit MXCSR / FPCR saves so ordinary switches stay lightweight; FpModeLease pairs
// temporary denormal or rounding overrides with NoYieldScope and restores the exact prior hardware
// control word before ~NoYieldScope() exits.
//
enum class FpMode : uint32_t
{
    Default         = 0,
    FlushDenormals  = 1u << 0,
    KeepDenormals   = 1u << 1,
    RoundNearest    = 1u << 2,
    RoundDown       = 2u << 2,
    RoundUp         = 3u << 2,
    RoundTowardZero = 4u << 2,
};

constexpr FpMode operator|(FpMode a, FpMode b) noexcept
{
    return static_cast<FpMode>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}

namespace detail
{

inline uint32_t ReadFpControl() noexcept
{
#if defined(__x86_64__)
    uint32_t mxcsr = 0;
    __asm__ __volatile__("stmxcsr %0" : "=m"(mxcsr) : : "memory");
    return mxcsr;
#elif defined(__aarch64__)
    uint64_t fpcr = 0;
    __asm__ __volatile__("mrs %0, fpcr" : "=r"(fpcr) : : "memory");
    return static_cast<uint32_t>(fpcr);
#else
    return 0;
#endif
}

inline void WriteFpControl(uint32_t ctrl) noexcept
{
#if defined(__x86_64__)
    __asm__ __volatile__("ldmxcsr %0" : : "m"(ctrl) : "memory");
#elif defined(__aarch64__)
    uint64_t val = ctrl;
    __asm__ __volatile__("msr fpcr, %0" : : "r"(val) : "memory");
#else
    (void)ctrl;
#endif
}

constexpr uint32_t ComputeFpControl(uint32_t current, FpMode mode) noexcept
{
    uint32_t const bits = static_cast<uint32_t>(mode);
    uint32_t target = current;

#if defined(__x86_64__)
    // MXCSR: DAZ = bit 6 (0x0040), FTZ = bit 15 (0x8000), RC = bits 14:13 (0x6000).
    //
    constexpr uint32_t kFtzDazMask = 0x8040u;
    constexpr uint32_t kRcMask     = 0x6000u;

    if (bits & static_cast<uint32_t>(FpMode::FlushDenormals))
    {
        target |= kFtzDazMask;
    }
    else if (bits & static_cast<uint32_t>(FpMode::KeepDenormals))
    {
        target &= ~kFtzDazMask;
    }

    switch ((bits >> 2) & 0x7u)
    {
        case 1: target = (target & ~kRcMask) | 0x0000u; break; // RoundNearest
        case 2: target = (target & ~kRcMask) | 0x2000u; break; // RoundDown (-inf)
        case 3: target = (target & ~kRcMask) | 0x4000u; break; // RoundUp (+inf)
        case 4: target = (target & ~kRcMask) | 0x6000u; break; // RoundTowardZero
        default: break;
    }
#elif defined(__aarch64__)
    // FPCR: FZ = bit 24 (0x01000000), RMode = bits 23:22 (00=RN, 01=RP/+inf, 10=RM/-inf, 11=RZ).
    //
    constexpr uint32_t kFzMask    = 1u << 24;
    constexpr uint32_t kRModeMask = 3u << 22;

    if (bits & static_cast<uint32_t>(FpMode::FlushDenormals))
    {
        target |= kFzMask;
    }
    else if (bits & static_cast<uint32_t>(FpMode::KeepDenormals))
    {
        target &= ~kFzMask;
    }

    switch ((bits >> 2) & 0x7u)
    {
        case 1: target = (target & ~kRModeMask) | (0u << 22); break; // RoundNearest
        case 2: target = (target & ~kRModeMask) | (2u << 22); break; // RoundDown (-inf, RM)
        case 3: target = (target & ~kRModeMask) | (1u << 22); break; // RoundUp (+inf, RP)
        case 4: target = (target & ~kRModeMask) | (3u << 22); break; // RoundTowardZero (RZ)
        default: break;
    }
#else
    (void)bits;
#endif

    return target;
}

} // end namespace detail

inline uint32_t ReadFpControl() noexcept
{
    return detail::ReadFpControl();
}

// Mask isolating floating-point control bits from sticky exception status flags (on x86-64 MXCSR,
// bits 5:0 are sticky status flags IE..PE; on aarch64 FPCR holds only control bits while FPSR is
// separate).
//
#if defined(__x86_64__)
inline constexpr uint32_t kFpControlBitsMask = ~uint32_t(0x3fu);
#else
inline constexpr uint32_t kFpControlBitsMask = ~uint32_t(0u);
#endif

struct [[maybe_unused]] FpModeLease
{
    explicit FpModeLease(FpMode mode = FpMode::FlushDenormals,
                         char const* site = __builtin_FUNCTION()) noexcept
    : m_noYield(site)
    , m_saved(detail::ReadFpControl())
    {
        uint32_t const target = detail::ComputeFpControl(m_saved, mode);
        if (target != m_saved)
        {
            m_changed = true;
            detail::WriteFpControl(target);
        }
    }

    ~FpModeLease() noexcept
    {
        // Member destructors run after this body, so MXCSR / FPCR is restored before
        // ~NoYieldScope() can trigger a debug adversarial SchedulingCheckpoint(). On x86-64,
        // merge live sticky exception status flags (MXCSR bits 5:0) with the saved control/mask
        // bits so IEEE-754 exceptions raised during the lease survive scope exit.
        //
        if (m_changed)
        {
#if defined(__x86_64__)
            uint32_t const liveStatus = detail::ReadFpControl() & ~kFpControlBitsMask;
            detail::WriteFpControl((m_saved & kFpControlBitsMask) | liveStatus);
#else
            detail::WriteFpControl(m_saved);
#endif
        }
    }

    FpModeLease(FpModeLease const&) = delete;
    FpModeLease& operator=(FpModeLease const&) = delete;
    FpModeLease(FpModeLease&&) = delete;
    FpModeLease& operator=(FpModeLease&&) = delete;

    bool Changed() const noexcept { return m_changed; }
    uint32_t SavedControl() const noexcept { return m_saved; }
    constexpr BurstToken Token() const noexcept { return m_noYield.Token(); }

  private:
    [[no_unique_address]] NoYieldScope m_noYield;
    uint32_t m_saved{0};
    bool     m_changed{false};
};

} // end namespace reg

// Observability facade for the current cooperator's lazily-allocated L1 burst scratchpad.
// Cooperators that never construct a BurstScratchLease allocate zero scratch bytes.
//
struct BurstScratch
{
    static bool IsAllocated(Cooperator const* co = Cooperator::thread_cooperator) noexcept
    {
        return co != nullptr && co->BurstScratchBase() != nullptr;
    }

    static size_t Capacity(Cooperator const* co = Cooperator::thread_cooperator) noexcept
    {
        return co != nullptr ? co->BurstScratchCapacity() : 0;
    }

    static size_t Used(Cooperator const* co = Cooperator::thread_cooperator) noexcept
    {
        return co != nullptr ? co->BurstScratchOffset() : 0;
    }

    static size_t Remaining(Cooperator const* co = Cooperator::thread_cooperator) noexcept
    {
        if (co == nullptr || co->BurstScratchOffset() >= co->BurstScratchCapacity())
        {
            return 0;
        }
        return co->BurstScratchCapacity() - co->BurstScratchOffset();
    }
};

// RAII non-yielding bump arena over the owning cooperator's 4096B/64B-aligned L1 scratch slab.
// Avoids 64-byte stack frame alignment (DRAP prologue/epilogue tax) on micro-stacks while keeping
// hot SIMD working sets in core-local L1D cache across consecutive bursts and fibers.
//
// Leases nest strictly LIFO: ~BurstScratchLease() rewinds m_burstScratchOffset to the saved
// watermark (and re-poisons the released slice under AddressSanitizer) before ~NoYieldScope()
// runs. Context switches assert m_burstScratchOffset == 0 in debug builds.
//
struct [[maybe_unused]] BurstScratchLease
{
    static constexpr size_t kMaxAlignment = 4096;

    explicit BurstScratchLease(char const* site = __builtin_FUNCTION()) noexcept
    : BurstScratchLease(Cooperator::thread_cooperator, site)
    {
    }

    explicit BurstScratchLease(NoYieldScope const&,
                               char const* site = __builtin_FUNCTION()) noexcept
    : BurstScratchLease(Cooperator::thread_cooperator, site)
    {
    }

    explicit BurstScratchLease(Cooperator* co,
                               char const* site = __builtin_FUNCTION()) noexcept
    : m_noYield(site)
    , m_co(co)
    , m_base(nullptr)
    , m_capacity(0)
    , m_savedOffset(0)
    {
        assert(m_co != nullptr && "BurstScratchLease requires an active Cooperator thread");
        assert(m_co == Cooperator::thread_cooperator &&
               "BurstScratchLease must be acquired on its owning Cooperator thread");
        m_base = m_co->EnsureBurstScratch();
        m_capacity = m_co->m_burstScratchCapacity;
        m_savedOffset = m_co->m_burstScratchOffset;
    }

    ~BurstScratchLease() noexcept
    {
        if (m_base != nullptr && m_co->m_burstScratchOffset > m_savedOffset)
        {
            COOP_ASAN_POISON(m_base + m_savedOffset,
                             m_co->m_burstScratchOffset - m_savedOffset);
        }
        m_co->m_burstScratchOffset = m_savedOffset;
    }

    BurstScratchLease(BurstScratchLease const&) = delete;
    BurstScratchLease& operator=(BurstScratchLease const&) = delete;
    BurstScratchLease(BurstScratchLease&&) = delete;
    BurstScratchLease& operator=(BurstScratchLease&&) = delete;

    // Bump-allocate an aligned array of count elements of trivially-destructible type T.
    // Because the slab base is 4096-byte aligned, any power-of-two alignment up to 4096 resolves
    // via two integer operations on the relative watermark offset. Returns nullptr on overflow or
    // capacity exhaustion.
    //
    template<typename T = std::byte>
    [[nodiscard]] T* Alloc(size_t count, size_t align = 64) noexcept
    {
        static_assert(std::is_trivially_destructible_v<T>,
                      "BurstScratchLease rewinds raw bytes without invoking destructors");
        if (align < alignof(T))
        {
            align = alignof(T);
        }
        if (count > (SIZE_MAX / sizeof(T))) [[unlikely]]
        {
            return nullptr;
        }
        return static_cast<T*>(AllocBytes(count * sizeof(T), align));
    }

    [[nodiscard]] void* AllocBytes(size_t bytes, size_t align = 64) noexcept
    {
        assert(align != 0 && (align & (align - 1)) == 0 && align <= kMaxAlignment &&
               "BurstScratchLease alignment must be a power of two <= 4096");
        if (m_base == nullptr) [[unlikely]]
        {
            return nullptr;
        }
        size_t const aligned = (m_co->m_burstScratchOffset + (align - 1)) & ~(align - 1);
        if (aligned > m_capacity || bytes > m_capacity - aligned) [[unlikely]]
        {
            return nullptr;
        }
        m_co->m_burstScratchOffset = aligned + bytes;
        uint8_t* const ptr = m_base + aligned;
        if (bytes > 0)
        {
            COOP_ASAN_UNPOISON(ptr, bytes);
        }
        return ptr;
    }

    size_t Capacity() const noexcept { return m_capacity; }
    size_t Used() const noexcept { return m_co->m_burstScratchOffset; }
    size_t SavedWatermark() const noexcept { return m_savedOffset; }
    size_t Remaining() const noexcept
    {
        return m_co->m_burstScratchOffset < m_capacity
            ? (m_capacity - m_co->m_burstScratchOffset)
            : 0;
    }
    constexpr BurstToken Token() const noexcept { return m_noYield.Token(); }

  private:
    [[no_unique_address]] NoYieldScope m_noYield;
    Cooperator* m_co;
    uint8_t*    m_base;
    size_t      m_capacity;
    size_t      m_savedOffset;
};

} // end namespace coop
