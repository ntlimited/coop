#pragma once

// Vectorized WebSocket 4-byte frame payload masking/unmasking and RFC 3629 UTF-8 validation.
//
// Client-to-server WebSocket frames arrive XOR-masked with a 32-bit key whose phase advances
// across arbitrarily fragmented receive chunks, and Close reasons (as well as UTF-8 text
// payloads) require strict RFC 3629 validation rejecting overlong encodings, UTF-16
// surrogates (U+D800..U+DFFF), code points above U+10FFFF, and truncated multi-byte tails.
//
// XorMask4 rotates the 4-byte mask once to match the incoming maskOffset phase, broadcasts it
// across 128-bit lanes (SSE2 on x86-64, NEON on AArch64), unrolls 64 bytes per iteration with
// unaligned loads/stores, and finishes 16B / 8B / 4B / scalar tails while returning the
// updated phase (maskOffset + len) & 3.
//
// IsValidUtf8 combines SWAR/SIMD pure-ASCII fast-skip (64 bytes per iteration) with the
// Keiser-Lemire 3-table nibble-shuffle SIMD UTF-8 automaton (_mm_shuffle_epi8 on SSSE3,
// vqtbl1q_u8 on AArch64 NEON), matching RFC 3629 acceptance bit-for-bit.
//

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#if defined(__SSSE3__)
#include <tmmintrin.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#elif defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
#define COOP_WS_SIMD_LITTLE_ENDIAN 1
#else
#define COOP_WS_SIMD_LITTLE_ENDIAN 0
#endif

namespace coop
{
namespace ws
{
namespace detail
{

// Apply RFC 6455 Section 5.3 4-byte XOR masking/unmasking in-place starting at maskOffset
// phase in [0, 3], returning the new phase (maskOffset + len) & 3. Makes zero alignment
// assumptions on data.
//
inline size_t XorMask4(void* data, size_t len, uint8_t const maskKey[4], size_t maskOffset)
{
    size_t const off = maskOffset & 3;
    if (len == 0)
    {
        return off;
    }

    auto* p = static_cast<uint8_t*>(data);

#if COOP_WS_SIMD_LITTLE_ENDIAN
    uint32_t rawMask = 0;
    std::memcpy(&rawMask, maskKey, 4);
    if (rawMask == 0) [[unlikely]]
    {
        return (off + len) & 3;
    }

    uint32_t const rotMask = std::rotr(rawMask, static_cast<int>(off * 8));
    size_t i = 0;

#if defined(__SSE2__)
    if (len >= 16)
    {
        __m128i const vmask = _mm_set1_epi32(static_cast<int>(rotMask));
        while (len - i >= 64)
        {
            __m128i v0 = _mm_loadu_si128(reinterpret_cast<__m128i const*>(p + i));
            __m128i v1 = _mm_loadu_si128(reinterpret_cast<__m128i const*>(p + i + 16));
            __m128i v2 = _mm_loadu_si128(reinterpret_cast<__m128i const*>(p + i + 32));
            __m128i v3 = _mm_loadu_si128(reinterpret_cast<__m128i const*>(p + i + 48));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(p + i),      _mm_xor_si128(v0, vmask));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(p + i + 16), _mm_xor_si128(v1, vmask));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(p + i + 32), _mm_xor_si128(v2, vmask));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(p + i + 48), _mm_xor_si128(v3, vmask));
            i += 64;
        }
        while (len - i >= 16)
        {
            __m128i v0 = _mm_loadu_si128(reinterpret_cast<__m128i const*>(p + i));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(p + i), _mm_xor_si128(v0, vmask));
            i += 16;
        }
    }
#elif defined(__ARM_NEON)
    if (len >= 16)
    {
        uint8x16_t const vmask = vreinterpretq_u8_u32(vdupq_n_u32(rotMask));
        while (len - i >= 64)
        {
            uint8x16_t v0 = vld1q_u8(p + i);
            uint8x16_t v1 = vld1q_u8(p + i + 16);
            uint8x16_t v2 = vld1q_u8(p + i + 32);
            uint8x16_t v3 = vld1q_u8(p + i + 48);
            vst1q_u8(p + i,      veorq_u8(v0, vmask));
            vst1q_u8(p + i + 16, veorq_u8(v1, vmask));
            vst1q_u8(p + i + 32, veorq_u8(v2, vmask));
            vst1q_u8(p + i + 48, veorq_u8(v3, vmask));
            i += 64;
        }
        while (len - i >= 16)
        {
            uint8x16_t v0 = vld1q_u8(p + i);
            vst1q_u8(p + i, veorq_u8(v0, vmask));
            i += 16;
        }
    }
#endif

    if (len - i >= 8)
    {
        uint64_t const mask64 = (static_cast<uint64_t>(rotMask) << 32) | rotMask;
        uint64_t w = 0;
        std::memcpy(&w, p + i, 8);
        w ^= mask64;
        std::memcpy(p + i, &w, 8);
        i += 8;
    }
    if (len - i >= 4)
    {
        uint32_t w = 0;
        std::memcpy(&w, p + i, 4);
        w ^= rotMask;
        std::memcpy(p + i, &w, 4);
        i += 4;
    }
    while (i < len)
    {
        p[i] ^= maskKey[(off + i) & 3];
        ++i;
    }
    return (off + len) & 3;
#else
    for (size_t i = 0; i < len; ++i)
    {
        p[i] ^= maskKey[(off + i) & 3];
    }
    return (off + len) & 3;
#endif
}

// Reference constexpr RFC 3629 UTF-8 validator. Rejects overlong encodings, UTF-16 surrogates
// (U+D800..U+DFFF), code points > U+10FFFF, stray continuations, and truncated sequences.
//
constexpr bool IsValidUtf8Scalar(char const* data, size_t len)
{
    size_t pos = 0;
    while (pos < len)
    {
        uint8_t const first = static_cast<uint8_t>(data[pos++]);
        if (first < 0x80)
        {
            continue;
        }

        uint32_t value = 0;
        uint32_t minimum = 0;
        size_t continuation = 0;

        if (first >= 0xc2 && first <= 0xdf)
        {
            value = first & 0x1fu;
            minimum = 0x80u;
            continuation = 1;
        }
        else if (first >= 0xe0 && first <= 0xef)
        {
            value = first & 0x0fu;
            minimum = 0x800u;
            continuation = 2;
        }
        else if (first >= 0xf0 && first <= 0xf4)
        {
            value = first & 0x07u;
            minimum = 0x10000u;
            continuation = 3;
        }
        else
        {
            return false;
        }

        if (continuation > len - pos)
        {
            return false;
        }

        while (continuation-- > 0)
        {
            uint8_t const next = static_cast<uint8_t>(data[pos++]);
            if ((next & 0xc0u) != 0x80u)
            {
                return false;
            }
            value = (value << 6) | (next & 0x3fu);
        }

        if (value < minimum || value > 0x10ffffu || (value >= 0xd800u && value <= 0xdfffu))
        {
            return false;
        }
    }
    return true;
}

// Keiser-Lemire 3-table nibble-classified UTF-8 error masks for 16-byte shuffle lookup.
//
inline constexpr uint8_t kUtf8TooShort  = 1u << 0; // lead followed by non-continuation
inline constexpr uint8_t kUtf8TooLong   = 1u << 1; // ASCII followed by continuation
inline constexpr uint8_t kUtf8Overlong3 = 1u << 2; // 0xE0 followed by 0x80..0x9F
inline constexpr uint8_t kUtf8TooLarge  = 1u << 3; // 0xF4 + 0x90..0xBF, or 0xF5..0xFF + 0x90..0xBF
inline constexpr uint8_t kUtf8Surrogate = 1u << 4; // 0xED followed by 0xA0..0xBF
inline constexpr uint8_t kUtf8Overlong2 = 1u << 5; // 0xC0..0xC1 followed by continuation
inline constexpr uint8_t kUtf8Overlong4 = 1u << 6; // 0xF0 + 0x80..0x8F, or 0xF5..0xFF + 0x80..0x8F
inline constexpr uint8_t kUtf8TwoConts  = 1u << 7; // continuation followed by continuation
inline constexpr uint8_t kUtf8Carry     = kUtf8TooShort | kUtf8TooLong | kUtf8TwoConts;

inline constexpr std::array<uint8_t, 16> kUtf8Byte1High = {
    kUtf8TooLong,                                       // 0x0_
    kUtf8TooLong,                                       // 0x1_
    kUtf8TooLong,                                       // 0x2_
    kUtf8TooLong,                                       // 0x3_
    kUtf8TooLong,                                       // 0x4_
    kUtf8TooLong,                                       // 0x5_
    kUtf8TooLong,                                       // 0x6_
    kUtf8TooLong,                                       // 0x7_
    kUtf8TwoConts,                                      // 0x8_
    kUtf8TwoConts,                                      // 0x9_
    kUtf8TwoConts,                                      // 0xA_
    kUtf8TwoConts,                                      // 0xB_
    kUtf8TooShort | kUtf8Overlong2,                     // 0xC_
    kUtf8TooShort,                                      // 0xD_
    kUtf8TooShort | kUtf8Overlong3 | kUtf8Surrogate,    // 0xE_
    kUtf8TooShort | kUtf8Overlong4 | kUtf8TooLarge,     // 0xF_
};

inline constexpr std::array<uint8_t, 16> kUtf8Byte1Low = {
    kUtf8Carry | kUtf8Overlong2 | kUtf8Overlong3 | kUtf8Overlong4, // 0x_0
    kUtf8Carry | kUtf8Overlong2,                                   // 0x_1
    kUtf8Carry,                                                    // 0x_2
    kUtf8Carry,                                                    // 0x_3
    kUtf8Carry | kUtf8TooLarge,                                    // 0x_4
    kUtf8Carry | kUtf8TooLarge | kUtf8Overlong4,                   // 0x_5
    kUtf8Carry | kUtf8TooLarge | kUtf8Overlong4,                   // 0x_6
    kUtf8Carry | kUtf8TooLarge | kUtf8Overlong4,                   // 0x_7
    kUtf8Carry | kUtf8TooLarge | kUtf8Overlong4,                   // 0x_8
    kUtf8Carry | kUtf8TooLarge | kUtf8Overlong4,                   // 0x_9
    kUtf8Carry | kUtf8TooLarge | kUtf8Overlong4,                   // 0x_A
    kUtf8Carry | kUtf8TooLarge | kUtf8Overlong4,                   // 0x_B
    kUtf8Carry | kUtf8TooLarge | kUtf8Overlong4,                   // 0x_C
    kUtf8Carry | kUtf8TooLarge | kUtf8Overlong4 | kUtf8Surrogate,  // 0x_D
    kUtf8Carry | kUtf8TooLarge | kUtf8Overlong4,                   // 0x_E
    kUtf8Carry | kUtf8TooLarge | kUtf8Overlong4,                   // 0x_F
};

inline constexpr std::array<uint8_t, 16> kUtf8Byte2High = {
    kUtf8TooShort,                                                                 // 0x0_
    kUtf8TooShort,                                                                 // 0x1_
    kUtf8TooShort,                                                                 // 0x2_
    kUtf8TooShort,                                                                 // 0x3_
    kUtf8TooShort,                                                                 // 0x4_
    kUtf8TooShort,                                                                 // 0x5_
    kUtf8TooShort,                                                                 // 0x6_
    kUtf8TooShort,                                                                 // 0x7_
    kUtf8TooLong | kUtf8Overlong2 | kUtf8TwoConts | kUtf8Overlong3 | kUtf8Overlong4, // 0x8_
    kUtf8TooLong | kUtf8Overlong2 | kUtf8TwoConts | kUtf8Overlong3 | kUtf8TooLarge,  // 0x9_
    kUtf8TooLong | kUtf8Overlong2 | kUtf8TwoConts | kUtf8Surrogate | kUtf8TooLarge,  // 0xA_
    kUtf8TooLong | kUtf8Overlong2 | kUtf8TwoConts | kUtf8Surrogate | kUtf8TooLarge,  // 0xB_
    kUtf8TooShort,                                                                 // 0xC_
    kUtf8TooShort,                                                                 // 0xD_
    kUtf8TooShort,                                                                 // 0xE_
    kUtf8TooShort,                                                                 // 0xF_
};

// Saturating-subtraction thresholds that detect an incomplete multi-byte sequence dangling at
// the end of a 16-byte vector: lane 13 >= 0xF0, lane 14 >= 0xE0, or lane 15 >= 0xC0.
//
inline constexpr std::array<uint8_t, 16> kUtf8IncompleteMax = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xef, 0xdf, 0xbf,
};

// Compile-time proof that the 3 nibble tables classify every (lead, second-byte high nibble)
// combination in [0..255] x [0..15] identically to RFC 3629 lead+second-byte rules.
//
static_assert([]
{
    for (unsigned b1 = 0; b1 < 256; ++b1)
    {
        for (unsigned b2Hi = 0; b2Hi < 16; ++b2Hi)
        {
            unsigned const b2 = b2Hi << 4;
            uint8_t const lut = kUtf8Byte1High[b1 >> 4] &
                                kUtf8Byte1Low[b1 & 0x0f] &
                                kUtf8Byte2High[b2Hi];
            bool const isCont2 = (b2 >= 0x80 && b2 <= 0xbf);
            bool expectedPairError = false;
            if (b1 < 0x80)
            {
                expectedPairError = isCont2;
            }
            else if (b1 <= 0xbf)
            {
                // Continuation -> continuation sets ONLY kUtf8TwoConts (0x80).
                if ((lut & 0x7fu) != 0) return false;
                if (((lut & 0x80u) != 0) != isCont2) return false;
                continue;
            }
            else if (b1 <= 0xc1 || b1 >= 0xf5)
            {
                expectedPairError = true;
            }
            else if (b1 <= 0xdf)
            {
                expectedPairError = !isCont2;
            }
            else if (b1 == 0xe0)
            {
                expectedPairError = !(b2 >= 0xa0 && b2 <= 0xbf);
            }
            else if (b1 == 0xed)
            {
                expectedPairError = !(b2 >= 0x80 && b2 <= 0x9f);
            }
            else if (b1 <= 0xef)
            {
                expectedPairError = !isCont2;
            }
            else if (b1 == 0xf0)
            {
                expectedPairError = !(b2 >= 0x90 && b2 <= 0xbf);
            }
            else if (b1 <= 0xf3)
            {
                expectedPairError = !isCont2;
            }
            else // b1 == 0xf4
            {
                expectedPairError = !(b2 >= 0x80 && b2 <= 0x8f);
            }

            if ((lut != 0) != expectedPairError)
            {
                return false;
            }
        }
    }
    return true;
}(), "Keiser-Lemire UTF-8 nibble LUTs must match RFC 3629 pair rules across all 65536 pairs");

inline bool HasNonAsciiShort(uint8_t const* p, size_t len)
{
    if (len >= 8)
    {
        uint64_t w0 = 0;
        uint64_t w1 = 0;
        std::memcpy(&w0, p, 8);
        std::memcpy(&w1, p + len - 8, 8);
        return ((w0 | w1) & 0x8080808080808080ULL) != 0;
    }
    if (len >= 4)
    {
        uint32_t w0 = 0;
        uint32_t w1 = 0;
        std::memcpy(&w0, p, 4);
        std::memcpy(&w1, p + len - 4, 4);
        return ((w0 | w1) & 0x80808080U) != 0;
    }
    uint8_t acc = 0;
    for (size_t i = 0; i < len; ++i)
    {
        acc |= p[i];
    }
    return (acc & 0x80U) != 0;
}

#if defined(__SSSE3__)
inline void CheckUtf8ChunkSse(__m128i curr, __m128i prev, __m128i& error,
                              __m128i b1HiLut, __m128i b1LoLut, __m128i b2HiLut)
{
    __m128i const lowMask = _mm_set1_epi8(0x0f);
    __m128i const zero = _mm_setzero_si128();

    __m128i const prev1 = _mm_alignr_epi8(curr, prev, 15);
    __m128i const prev2 = _mm_alignr_epi8(curr, prev, 14);
    __m128i const prev3 = _mm_alignr_epi8(curr, prev, 13);

    __m128i const prev1Lo = _mm_and_si128(prev1, lowMask);
    __m128i const prev1Hi = _mm_and_si128(_mm_srli_epi16(prev1, 4), lowMask);
    __m128i const currHi  = _mm_and_si128(_mm_srli_epi16(curr, 4), lowMask);

    __m128i const specials = _mm_and_si128(
        _mm_and_si128(_mm_shuffle_epi8(b1HiLut, prev1Hi),
                      _mm_shuffle_epi8(b1LoLut, prev1Lo)),
        _mm_shuffle_epi8(b2HiLut, currHi));

    __m128i const is3Byte = _mm_subs_epu8(prev2, _mm_set1_epi8(static_cast<char>(0xdf)));
    __m128i const is4Byte = _mm_subs_epu8(prev3, _mm_set1_epi8(static_cast<char>(0xef)));
    __m128i const must23  = _mm_or_si128(is3Byte, is4Byte);
    __m128i const must23Mask = _mm_andnot_si128(
        _mm_cmpeq_epi8(must23, zero), _mm_set1_epi8(static_cast<char>(0x80)));

    error = _mm_or_si128(error, _mm_xor_si128(specials, must23Mask));
}
#elif defined(__ARM_NEON) && COOP_WS_SIMD_LITTLE_ENDIAN
inline void CheckUtf8ChunkNeon(uint8x16_t curr, uint8x16_t prev, uint8x16_t& error,
                               uint8x16_t b1HiLut, uint8x16_t b1LoLut, uint8x16_t b2HiLut)
{
    uint8x16_t const lowMask = vdupq_n_u8(0x0f);

    uint8x16_t const prev1 = vextq_u8(prev, curr, 15);
    uint8x16_t const prev2 = vextq_u8(prev, curr, 14);
    uint8x16_t const prev3 = vextq_u8(prev, curr, 13);

    uint8x16_t const prev1Lo = vandq_u8(prev1, lowMask);
    uint8x16_t const prev1Hi = vshrq_n_u8(prev1, 4);
    uint8x16_t const currHi  = vshrq_n_u8(curr, 4);

    uint8x16_t const specials = vandq_u8(
        vandq_u8(vqtbl1q_u8(b1HiLut, prev1Hi),
                 vqtbl1q_u8(b1LoLut, prev1Lo)),
        vqtbl1q_u8(b2HiLut, currHi));

    uint8x16_t const is3Byte = vqsubq_u8(prev2, vdupq_n_u8(0xdf));
    uint8x16_t const is4Byte = vqsubq_u8(prev3, vdupq_n_u8(0xef));
    uint8x16_t const must23  = vorrq_u8(is3Byte, is4Byte);
    uint8x16_t const must23Mask = vbicq_u8(vdupq_n_u8(0x80), vceqzq_u8(must23));

    error = vorrq_u8(error, veorq_u8(specials, must23Mask));
}
#endif

// Validate that [data, data + len) is well-formed RFC 3629 UTF-8.
//
inline bool IsValidUtf8(char const* data, size_t len)
{
    auto const* p = reinterpret_cast<uint8_t const*>(data);
    if (len < 16)
    {
        if (!HasNonAsciiShort(p, len))
        {
            return true;
        }
        return IsValidUtf8Scalar(data, len);
    }

#if defined(__SSSE3__)
    __m128i const zero = _mm_setzero_si128();
    __m128i const b1HiLut = _mm_loadu_si128(
        reinterpret_cast<__m128i const*>(kUtf8Byte1High.data()));
    __m128i const b1LoLut = _mm_loadu_si128(
        reinterpret_cast<__m128i const*>(kUtf8Byte1Low.data()));
    __m128i const b2HiLut = _mm_loadu_si128(
        reinterpret_cast<__m128i const*>(kUtf8Byte2High.data()));
    __m128i const incompleteMax = _mm_loadu_si128(
        reinterpret_cast<__m128i const*>(kUtf8IncompleteMax.data()));

    __m128i prev = zero;
    __m128i prevIncomplete = zero;
    __m128i error = zero;

    size_t i = 0;
    while (len - i >= 64)
    {
        __m128i const v0 = _mm_loadu_si128(reinterpret_cast<__m128i const*>(p + i));
        __m128i const v1 = _mm_loadu_si128(reinterpret_cast<__m128i const*>(p + i + 16));
        __m128i const v2 = _mm_loadu_si128(reinterpret_cast<__m128i const*>(p + i + 32));
        __m128i const v3 = _mm_loadu_si128(reinterpret_cast<__m128i const*>(p + i + 48));
        __m128i const all = _mm_or_si128(_mm_or_si128(v0, v1), _mm_or_si128(v2, v3));
        if (_mm_movemask_epi8(all) == 0)
        {
            error = _mm_or_si128(error, prevIncomplete);
            prev = zero;
            prevIncomplete = zero;
            i += 64;
            continue;
        }
        break;
    }

    while (len - i >= 16)
    {
        __m128i const curr = _mm_loadu_si128(reinterpret_cast<__m128i const*>(p + i));
        if (_mm_movemask_epi8(curr) == 0)
        {
            error = _mm_or_si128(error, prevIncomplete);
            prev = zero;
            prevIncomplete = zero;
        }
        else
        {
            CheckUtf8ChunkSse(curr, prev, error, b1HiLut, b1LoLut, b2HiLut);
            prev = curr;
            prevIncomplete = _mm_subs_epu8(curr, incompleteMax);
        }
        i += 16;

        // Re-enter the 64-byte pure-ASCII fast lane whenever a burst of multi-byte characters
        // finishes and ordinary ASCII text resumes.
        //
        while (len - i >= 64)
        {
            __m128i const v0 = _mm_loadu_si128(reinterpret_cast<__m128i const*>(p + i));
            __m128i const v1 = _mm_loadu_si128(reinterpret_cast<__m128i const*>(p + i + 16));
            __m128i const v2 = _mm_loadu_si128(reinterpret_cast<__m128i const*>(p + i + 32));
            __m128i const v3 = _mm_loadu_si128(reinterpret_cast<__m128i const*>(p + i + 48));
            __m128i const all = _mm_or_si128(_mm_or_si128(v0, v1), _mm_or_si128(v2, v3));
            if (_mm_movemask_epi8(all) != 0)
            {
                break;
            }
            error = _mm_or_si128(error, prevIncomplete);
            prev = zero;
            prevIncomplete = zero;
            i += 64;
        }
    }

    size_t const rem = len - i;
    if (rem == 0)
    {
        error = _mm_or_si128(error, prevIncomplete);
    }
    else if (!HasNonAsciiShort(p + i, rem))
    {
        error = _mm_or_si128(error, prevIncomplete);
    }
    else
    {
        alignas(16) uint8_t tail[16]{};
        std::memcpy(tail, p + i, rem);
        __m128i const curr = _mm_load_si128(reinterpret_cast<__m128i const*>(tail));
        CheckUtf8ChunkSse(curr, prev, error, b1HiLut, b1LoLut, b2HiLut);
        error = _mm_or_si128(error, _mm_subs_epu8(curr, incompleteMax));
    }

    return _mm_movemask_epi8(_mm_cmpeq_epi8(error, zero)) == 0xffff;
#elif defined(__ARM_NEON) && COOP_WS_SIMD_LITTLE_ENDIAN
    uint8x16_t const zero = vdupq_n_u8(0);
    uint8x16_t const b1HiLut = vld1q_u8(kUtf8Byte1High.data());
    uint8x16_t const b1LoLut = vld1q_u8(kUtf8Byte1Low.data());
    uint8x16_t const b2HiLut = vld1q_u8(kUtf8Byte2High.data());
    uint8x16_t const incompleteMax = vld1q_u8(kUtf8IncompleteMax.data());

    uint8x16_t prev = zero;
    uint8x16_t prevIncomplete = zero;
    uint8x16_t error = zero;

    size_t i = 0;
    while (len - i >= 64)
    {
        uint8x16_t const v0 = vld1q_u8(p + i);
        uint8x16_t const v1 = vld1q_u8(p + i + 16);
        uint8x16_t const v2 = vld1q_u8(p + i + 32);
        uint8x16_t const v3 = vld1q_u8(p + i + 48);
        uint8x16_t const all = vorrq_u8(vorrq_u8(v0, v1), vorrq_u8(v2, v3));
        if (vmaxvq_u8(all) < 0x80)
        {
            error = vorrq_u8(error, prevIncomplete);
            prev = zero;
            prevIncomplete = zero;
            i += 64;
            continue;
        }
        break;
    }

    while (len - i >= 16)
    {
        uint8x16_t const curr = vld1q_u8(p + i);
        if (vmaxvq_u8(curr) < 0x80)
        {
            error = vorrq_u8(error, prevIncomplete);
            prev = zero;
            prevIncomplete = zero;
        }
        else
        {
            CheckUtf8ChunkNeon(curr, prev, error, b1HiLut, b1LoLut, b2HiLut);
            prev = curr;
            prevIncomplete = vqsubq_u8(curr, incompleteMax);
        }
        i += 16;

        while (len - i >= 64)
        {
            uint8x16_t const v0 = vld1q_u8(p + i);
            uint8x16_t const v1 = vld1q_u8(p + i + 16);
            uint8x16_t const v2 = vld1q_u8(p + i + 32);
            uint8x16_t const v3 = vld1q_u8(p + i + 48);
            uint8x16_t const all = vorrq_u8(vorrq_u8(v0, v1), vorrq_u8(v2, v3));
            if (vmaxvq_u8(all) >= 0x80)
            {
                break;
            }
            error = vorrq_u8(error, prevIncomplete);
            prev = zero;
            prevIncomplete = zero;
            i += 64;
        }
    }

    size_t const rem = len - i;
    if (rem == 0)
    {
        error = vorrq_u8(error, prevIncomplete);
    }
    else if (!HasNonAsciiShort(p + i, rem))
    {
        error = vorrq_u8(error, prevIncomplete);
    }
    else
    {
        alignas(16) uint8_t tail[16]{};
        std::memcpy(tail, p + i, rem);
        uint8x16_t const curr = vld1q_u8(tail);
        CheckUtf8ChunkNeon(curr, prev, error, b1HiLut, b1LoLut, b2HiLut);
        error = vorrq_u8(error, vqsubq_u8(curr, incompleteMax));
    }

    return vmaxvq_u8(error) == 0;
#else
    return IsValidUtf8Scalar(data, len);
#endif
}

inline bool IsValidUtf8(std::string_view sv)
{
    return IsValidUtf8(sv.data(), sv.size());
}

} // namespace detail
} // namespace ws
} // namespace coop

#undef COOP_WS_SIMD_LITTLE_ENDIAN
