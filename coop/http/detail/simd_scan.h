#pragma once

// Vectorized HTTP/1.x token, field-value, and request-target character scanners.
//
// HTTP parsing spends most of its userspace time classifying runs of header field names,
// header field values, and request-target bytes while searching for structural delimiters
// (':', '\r', ' ', '?'). Scanning and validating in a single 16-byte SIMD pass locates the
// delimiter and proves every preceding byte belongs to the required RFC 9110 / RFC 9112
// grammar class without a second validation pass or out-of-line libc memchr/strncasecmp call.
//
// Each scanner returns the offset in [0, len] of the first byte that does NOT belong to its
// character class, or len when the entire span is valid. Spans shorter than 16 bytes fall
// directly into the scalar tail with no vector setup overhead.
//

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__SSSE3__)
#include <tmmintrin.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#elif defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
#define COOP_HTTP_SIMD_LITTLE_ENDIAN 1
#else
#define COOP_HTTP_SIMD_LITTLE_ENDIAN 0
#endif

namespace coop
{
namespace http
{
namespace detail
{

// RFC 9110 section 5.6.2 token character (tchar):
//   "!" / "#" / "$" / "%" / "&" / "'" / "*" / "+" / "-" / "." /
//   "^" / "_" / "`" / "|" / "~" / DIGIT / ALPHA
//
inline constexpr std::array<bool, 256> kTokenTable = []
{
    std::array<bool, 256> tokens{};
    for (unsigned c = 'a'; c <= 'z'; ++c) tokens[c] = true;
    for (unsigned c = 'A'; c <= 'Z'; ++c) tokens[c] = true;
    for (unsigned c = '0'; c <= '9'; ++c) tokens[c] = true;
    for (unsigned char c : "!#$%&'*+-.^_`|~") if (c) tokens[c] = true;
    return tokens;
}();

// Nibble-decomposed tchar membership for 16-byte vector shuffle lookup (_mm_shuffle_epi8 /
// vqtbl1q_u8). Every tchar lies in high-nibble rows 0x2..0x7 (6 distinct non-empty rows), so
// one bit per active row fits in a single byte: kTokenHiNibbles[c >> 4] selects the row's
// bit and kTokenLoNibbles[c & 0x0f] lists which rows accept that low nibble.
//
inline constexpr std::array<uint8_t, 16> kTokenLoNibbles = {
    0x3a, // _0: '0' 'P' '`' 'p'
    0x3f, // _1: '!' '1' 'A' 'Q' 'a' 'q'
    0x3e, // _2: '2' 'B' 'R' 'b' 'r'
    0x3f, // _3: '#' '3' 'C' 'S' 'c' 's'
    0x3f, // _4: '$' '4' 'D' 'T' 'd' 't'
    0x3f, // _5: '%' '5' 'E' 'U' 'e' 'u'
    0x3f, // _6: '&' '6' 'F' 'V' 'f' 'v'
    0x3f, // _7: '\'' '7' 'G' 'W' 'g' 'w'
    0x3e, // _8: '8' 'H' 'X' 'h' 'x'
    0x3e, // _9: '9' 'I' 'Y' 'i' 'y'
    0x3d, // _a: '*' 'J' 'Z' 'j' 'z'   (':' = 0x3a excluded)
    0x15, // _b: '+' 'K' 'k'
    0x34, // _c: 'L' 'l' '|'
    0x15, // _d: '-' 'M' 'm'
    0x3d, // _e: '.' 'N' '^' 'n' '~'
    0x1c, // _f: 'O' '_' 'o'
};

inline constexpr std::array<uint8_t, 16> kTokenHiNibbles = {
    0x00, 0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x20,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static_assert([]
{
    for (unsigned c = 0; c < 256; ++c)
    {
        const bool simd = (kTokenLoNibbles[c & 0x0f] & kTokenHiNibbles[c >> 4]) != 0;
        if (simd != kTokenTable[c]) return false;
    }
    return true;
}(), "Nibble LUT classification must match kTokenTable across all 256 byte values");

constexpr bool IsTokenChar(uint8_t c)
{
    return kTokenTable[c];
}

constexpr bool IsOwsChar(uint8_t c)
{
    return c == ' ' || c == '\t';
}

// RFC 9110 section 5.5 field-content byte: HTAB, SP, VCHAR (0x21..0x7e), or obs-text
// (0x80..0xff). CR (0x0d), LF (0x0a), NUL, other CTLs, and DEL (0x7f) are excluded.
//
constexpr bool IsValueChar(uint8_t c)
{
    return c == '\t' || (c >= 0x20 && c != 0x7f);
}

// Request-target byte permitted by ParseRequestLine: visible ASCII and non-ASCII bytes
// strictly above SP (0x20), excluding DEL (0x7f).
//
constexpr bool IsTargetChar(uint8_t c)
{
    return c > 0x20 && c != 0x7f;
}

// Request-path byte prior to any query delimiter '?'.
//
constexpr bool IsPathChar(uint8_t c)
{
    return c > 0x20 && c != '?' && c != 0x7f;
}

constexpr uint8_t AsciiLower(uint8_t c)
{
    return (c >= 'A' && c <= 'Z') ? static_cast<uint8_t>(c + ('a' - 'A')) : c;
}

#if defined(__ARM_NEON) && COOP_HTTP_SIMD_LITTLE_ENDIAN
// Pack a 16-lane 0x00/0xff comparison mask into a 64-bit scalar with 4 bits per lane.
// On little-endian AArch64, narrowing each 16-bit pair right by 4 places lane i's 0xf
// nibble at bits [4*i, 4*i + 3], so ctzll(bits) >> 2 yields the first matching lane.
//
inline uint64_t NeonMaskBits(uint8x16_t mask)
{
    uint8x8_t narrowed = vshrn_n_u16(vreinterpretq_u16_u8(mask), 4);
    return vget_lane_u64(vreinterpret_u64_u8(narrowed), 0);
}
#endif

// Advance over valid RFC 9110 token characters (header/trailer field names and methods).
// For a valid header name, the returned offset points directly at ':'.
//
inline size_t ScanTokenChars(const char* data, size_t len)
{
    size_t i = 0;
#if defined(__SSSE3__)
    if (len >= 16)
    {
        const __m128i loLut = _mm_loadu_si128(
            reinterpret_cast<const __m128i*>(kTokenLoNibbles.data()));
        const __m128i hiLut = _mm_loadu_si128(
            reinterpret_cast<const __m128i*>(kTokenHiNibbles.data()));
        const __m128i lowMask = _mm_set1_epi8(0x0f);
        const __m128i zero = _mm_setzero_si128();
        do
        {
            __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
            __m128i hi = _mm_and_si128(_mm_srli_epi16(v, 4), lowMask);
            // Bytes >= 0x80 set bit 7, making _mm_shuffle_epi8 emit 0 in loMatch (and
            // hiLut[8..15] is 0), rejecting non-ASCII lanes without masking v & 0x0f.
            //
            __m128i loMatch = _mm_shuffle_epi8(loLut, v);
            __m128i hiMatch = _mm_shuffle_epi8(hiLut, hi);
            __m128i invalid = _mm_cmpeq_epi8(_mm_and_si128(loMatch, hiMatch), zero);
            int mask = _mm_movemask_epi8(invalid);
            if (mask != 0)
            {
                return i + static_cast<size_t>(__builtin_ctz(static_cast<unsigned>(mask)));
            }
            i += 16;
        } while (len - i >= 16);
    }
#elif defined(__ARM_NEON) && COOP_HTTP_SIMD_LITTLE_ENDIAN
    if (len >= 16)
    {
        const uint8x16_t loLut = vld1q_u8(kTokenLoNibbles.data());
        const uint8x16_t hiLut = vld1q_u8(kTokenHiNibbles.data());
        const uint8x16_t lowMask = vdupq_n_u8(0x0f);
        do
        {
            uint8x16_t v = vld1q_u8(reinterpret_cast<const uint8_t*>(data + i));
            uint8x16_t lo = vandq_u8(v, lowMask);
            uint8x16_t hi = vshrq_n_u8(v, 4);
            uint8x16_t match = vandq_u8(vqtbl1q_u8(loLut, lo), vqtbl1q_u8(hiLut, hi));
            uint64_t bits = NeonMaskBits(vceqzq_u8(match));
            if (bits != 0)
            {
                return i + static_cast<size_t>(__builtin_ctzll(bits) >> 2);
            }
            i += 16;
        } while (len - i >= 16);
    }
#endif
    while (i < len && IsTokenChar(static_cast<uint8_t>(data[i])))
    {
        ++i;
    }
    return i;
}

// Advance over valid header/trailer field-value characters (or reason-phrase characters).
// Stops at '\r' (end of line) as well as any illegal control or DEL byte.
//
inline size_t ScanValueChars(const char* data, size_t len)
{
    size_t i = 0;
#if defined(__SSE2__)
    if (len >= 16)
    {
        const __m128i maxCtrl = _mm_set1_epi8(0x1f);
        const __m128i tab = _mm_set1_epi8('\t');
        const __m128i del = _mm_set1_epi8(0x7f);
        do
        {
            __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
            // Unsigned comparison via _mm_min_epu8 preserves obs-text (0x80..0xff).
            //
            __m128i lt20 = _mm_cmpeq_epi8(_mm_min_epu8(v, maxCtrl), v);
            __m128i isTab = _mm_cmpeq_epi8(v, tab);
            __m128i isDel = _mm_cmpeq_epi8(v, del);
            __m128i invalid = _mm_or_si128(_mm_andnot_si128(isTab, lt20), isDel);
            int mask = _mm_movemask_epi8(invalid);
            if (mask != 0)
            {
                return i + static_cast<size_t>(__builtin_ctz(static_cast<unsigned>(mask)));
            }
            i += 16;
        } while (len - i >= 16);
    }
#elif defined(__ARM_NEON) && COOP_HTTP_SIMD_LITTLE_ENDIAN
    if (len >= 16)
    {
        const uint8x16_t sp = vdupq_n_u8(0x20);
        const uint8x16_t tab = vdupq_n_u8('\t');
        const uint8x16_t del = vdupq_n_u8(0x7f);
        do
        {
            uint8x16_t v = vld1q_u8(reinterpret_cast<const uint8_t*>(data + i));
            uint8x16_t lt20 = vcltq_u8(v, sp);
            uint8x16_t isTab = vceqq_u8(v, tab);
            uint8x16_t isDel = vceqq_u8(v, del);
            uint8x16_t invalid = vorrq_u8(vbicq_u8(lt20, isTab), isDel);
            uint64_t bits = NeonMaskBits(invalid);
            if (bits != 0)
            {
                return i + static_cast<size_t>(__builtin_ctzll(bits) >> 2);
            }
            i += 16;
        } while (len - i >= 16);
    }
#endif
    while (i < len && IsValueChar(static_cast<uint8_t>(data[i])))
    {
        ++i;
    }
    return i;
}

// Advance over valid request-target characters (c > 0x20 && c != 0x7f).
// Stops at ' ' (end of target), '\r', or any illegal control/DEL byte.
//
inline size_t ScanTargetChars(const char* data, size_t len)
{
    size_t i = 0;
#if defined(__SSE2__)
    if (len >= 16)
    {
        const __m128i sp = _mm_set1_epi8(0x20);
        const __m128i del = _mm_set1_epi8(0x7f);
        do
        {
            __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
            __m128i le20 = _mm_cmpeq_epi8(_mm_min_epu8(v, sp), v);
            __m128i isDel = _mm_cmpeq_epi8(v, del);
            int mask = _mm_movemask_epi8(_mm_or_si128(le20, isDel));
            if (mask != 0)
            {
                return i + static_cast<size_t>(__builtin_ctz(static_cast<unsigned>(mask)));
            }
            i += 16;
        } while (len - i >= 16);
    }
#elif defined(__ARM_NEON) && COOP_HTTP_SIMD_LITTLE_ENDIAN
    if (len >= 16)
    {
        const uint8x16_t sp = vdupq_n_u8(0x20);
        const uint8x16_t del = vdupq_n_u8(0x7f);
        do
        {
            uint8x16_t v = vld1q_u8(reinterpret_cast<const uint8_t*>(data + i));
            uint8x16_t le20 = vcleq_u8(v, sp);
            uint8x16_t isDel = vceqq_u8(v, del);
            uint64_t bits = NeonMaskBits(vorrq_u8(le20, isDel));
            if (bits != 0)
            {
                return i + static_cast<size_t>(__builtin_ctzll(bits) >> 2);
            }
            i += 16;
        } while (len - i >= 16);
    }
#endif
    while (i < len && IsTargetChar(static_cast<uint8_t>(data[i])))
    {
        ++i;
    }
    return i;
}

// Advance over valid request-path characters prior to '?' (c > 0x20 && c != '?' && c != 0x7f).
// Stops at ' ' (no-query target end), '?' (query start), '\r', or any illegal byte.
//
inline size_t ScanPathChars(const char* data, size_t len)
{
    size_t i = 0;
#if defined(__SSE2__)
    if (len >= 16)
    {
        const __m128i sp = _mm_set1_epi8(0x20);
        const __m128i qmark = _mm_set1_epi8('?');
        const __m128i del = _mm_set1_epi8(0x7f);
        do
        {
            __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
            __m128i le20 = _mm_cmpeq_epi8(_mm_min_epu8(v, sp), v);
            __m128i isQ = _mm_cmpeq_epi8(v, qmark);
            __m128i isDel = _mm_cmpeq_epi8(v, del);
            int mask = _mm_movemask_epi8(_mm_or_si128(_mm_or_si128(le20, isQ), isDel));
            if (mask != 0)
            {
                return i + static_cast<size_t>(__builtin_ctz(static_cast<unsigned>(mask)));
            }
            i += 16;
        } while (len - i >= 16);
    }
#elif defined(__ARM_NEON) && COOP_HTTP_SIMD_LITTLE_ENDIAN
    if (len >= 16)
    {
        const uint8x16_t sp = vdupq_n_u8(0x20);
        const uint8x16_t qmark = vdupq_n_u8('?');
        const uint8x16_t del = vdupq_n_u8(0x7f);
        do
        {
            uint8x16_t v = vld1q_u8(reinterpret_cast<const uint8_t*>(data + i));
            uint8x16_t le20 = vcleq_u8(v, sp);
            uint8x16_t isQ = vceqq_u8(v, qmark);
            uint8x16_t isDel = vceqq_u8(v, del);
            uint64_t bits = NeonMaskBits(vorrq_u8(vorrq_u8(le20, isQ), isDel));
            if (bits != 0)
            {
                return i + static_cast<size_t>(__builtin_ctzll(bits) >> 2);
            }
            i += 16;
        } while (len - i >= 16);
    }
#endif
    while (i < len && IsPathChar(static_cast<uint8_t>(data[i])))
    {
        ++i;
    }
    return i;
}

// Inline single-byte search avoiding external memchr call overhead on short HTTP lines.
//
inline const char* FindByte(const char* data, size_t len, char target)
{
    size_t i = 0;
#if defined(__SSE2__)
    if (len >= 16)
    {
        const __m128i needle = _mm_set1_epi8(target);
        do
        {
            __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
            int mask = _mm_movemask_epi8(_mm_cmpeq_epi8(v, needle));
            if (mask != 0)
            {
                return data + i + static_cast<size_t>(__builtin_ctz(static_cast<unsigned>(mask)));
            }
            i += 16;
        } while (len - i >= 16);
    }
#elif defined(__ARM_NEON) && COOP_HTTP_SIMD_LITTLE_ENDIAN
    if (len >= 16)
    {
        const uint8x16_t needle = vdupq_n_u8(static_cast<uint8_t>(target));
        do
        {
            uint8x16_t v = vld1q_u8(reinterpret_cast<const uint8_t*>(data + i));
            uint64_t bits = NeonMaskBits(vceqq_u8(v, needle));
            if (bits != 0)
            {
                return data + i + static_cast<size_t>(__builtin_ctzll(bits) >> 2);
            }
            i += 16;
        } while (len - i >= 16);
    }
#endif
    while (i < len)
    {
        if (data[i] == target) return data + i;
        ++i;
    }
    return nullptr;
}

inline char* FindByte(char* data, size_t len, char target)
{
    return const_cast<char*>(FindByte(static_cast<const char*>(data), len, target));
}

#if COOP_HTTP_SIMD_LITTLE_ENDIAN
template<typename UInt>
constexpr UInt PackLowerExpected(const char* lit)
{
    UInt out = 0;
    for (size_t i = 0; i < sizeof(UInt); ++i)
    {
        out |= static_cast<UInt>(static_cast<uint8_t>(lit[i])) << (i * 8);
    }
    return out;
}

template<typename UInt>
constexpr UInt PackLowerCaseMask(const char* lit)
{
    UInt out = 0;
    for (size_t i = 0; i < sizeof(UInt); ++i)
    {
        const uint8_t c = static_cast<uint8_t>(lit[i]);
        const uint8_t bit = (c >= 'a' && c <= 'z') ? 0x20 : 0x00;
        out |= static_cast<UInt>(bit) << (i * 8);
    }
    return out;
}

template<typename UInt>
inline UInt LoadUnaligned(const char* p)
{
    UInt v;
    memcpy(&v, p, sizeof(UInt));
    return v;
}
#endif

// Branchless ASCII case-insensitive comparison of `data[0..N-1)` against a lowercase literal
// (e.g. "content-length", "transfer-encoding", "connection", "host", "keep-alive", "chunked",
// "close"), avoiding out-of-line locale-Consulting strncasecmp calls on every header.
//
template<size_t N>
inline bool EqualsLowerLiteral(const char* data, const char (&lower)[N])
{
    static_assert(N > 1, "Literal must be non-empty");
    constexpr size_t kLen = N - 1;
#if COOP_HTTP_SIMD_LITTLE_ENDIAN
    if constexpr (kLen == 4)
    {
        uint32_t w = LoadUnaligned<uint32_t>(data);
        return (w | PackLowerCaseMask<uint32_t>(lower)) == PackLowerExpected<uint32_t>(lower);
    }
    else if constexpr (kLen == 5)
    {
        uint32_t w0 = LoadUnaligned<uint32_t>(data);
        uint8_t w1 = static_cast<uint8_t>(data[4]);
        uint32_t d0 = (w0 | PackLowerCaseMask<uint32_t>(lower)) ^
                      PackLowerExpected<uint32_t>(lower);
        uint32_t d1 = (w1 | PackLowerCaseMask<uint8_t>(lower + 4)) ^
                      PackLowerExpected<uint8_t>(lower + 4);
        return (d0 | d1) == 0;
    }
    else if constexpr (kLen == 7)
    {
        uint32_t w0 = LoadUnaligned<uint32_t>(data);
        uint32_t w1 = LoadUnaligned<uint32_t>(data + 3);
        uint32_t d0 = (w0 | PackLowerCaseMask<uint32_t>(lower)) ^
                      PackLowerExpected<uint32_t>(lower);
        uint32_t d1 = (w1 | PackLowerCaseMask<uint32_t>(lower + 3)) ^
                      PackLowerExpected<uint32_t>(lower + 3);
        return (d0 | d1) == 0;
    }
    else if constexpr (kLen == 10)
    {
        uint64_t w0 = LoadUnaligned<uint64_t>(data);
        uint16_t w1 = LoadUnaligned<uint16_t>(data + 8);
        uint64_t d0 = (w0 | PackLowerCaseMask<uint64_t>(lower)) ^
                      PackLowerExpected<uint64_t>(lower);
        uint64_t d1 = (w1 | PackLowerCaseMask<uint16_t>(lower + 8)) ^
                      PackLowerExpected<uint16_t>(lower + 8);
        return (d0 | d1) == 0;
    }
    else if constexpr (kLen == 14)
    {
        uint64_t w0 = LoadUnaligned<uint64_t>(data);
        uint64_t w1 = LoadUnaligned<uint64_t>(data + 6);
        uint64_t d0 = (w0 | PackLowerCaseMask<uint64_t>(lower)) ^
                      PackLowerExpected<uint64_t>(lower);
        uint64_t d1 = (w1 | PackLowerCaseMask<uint64_t>(lower + 6)) ^
                      PackLowerExpected<uint64_t>(lower + 6);
        return (d0 | d1) == 0;
    }
    else if constexpr (kLen == 17)
    {
        uint64_t w0 = LoadUnaligned<uint64_t>(data);
        uint64_t w1 = LoadUnaligned<uint64_t>(data + 8);
        uint8_t w2 = static_cast<uint8_t>(data[16]);
        uint64_t d0 = (w0 | PackLowerCaseMask<uint64_t>(lower)) ^
                      PackLowerExpected<uint64_t>(lower);
        uint64_t d1 = (w1 | PackLowerCaseMask<uint64_t>(lower + 8)) ^
                      PackLowerExpected<uint64_t>(lower + 8);
        uint64_t d2 = (w2 | PackLowerCaseMask<uint8_t>(lower + 16)) ^
                      PackLowerExpected<uint8_t>(lower + 16);
        return (d0 | d1 | d2) == 0;
    }
#endif
    for (size_t i = 0; i < kLen; ++i)
    {
        if (AsciiLower(static_cast<uint8_t>(data[i])) != static_cast<uint8_t>(lower[i]))
        {
            return false;
        }
    }
    return true;
}

} // namespace detail
} // namespace http
} // namespace coop

#undef COOP_HTTP_SIMD_LITTLE_ENDIAN
