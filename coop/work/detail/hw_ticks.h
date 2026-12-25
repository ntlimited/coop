#pragma once

#include <chrono>
#include <cstdint>

#include "coop/time/interval.h"

namespace coop
{
namespace work
{
namespace detail
{

// Unserialized hardware timestamp counter for low-cost elapsed-time pacing in Grid::StealerLoop.
// Replaces per-Erg vDSO clock_gettime calls (~20ns) with a direct register read (~4ns) when
// bounding the 200us stealer fairness quantum.
//
inline uint64_t HwTicks() noexcept
{
#if defined(__x86_64__)
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return (static_cast<uint64_t>(hi) << 32) | lo;
#elif defined(__aarch64__)
    uint64_t val;
    __asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(val));
    return val;
#else
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
}

inline uint64_t CalibrateHwTickFreqHz() noexcept
{
#if defined(__aarch64__)
    // AArch64 exposes the exact architectural generic-timer frequency in cntfrq_el0.
    //
    uint64_t freq = 0;
    __asm__ __volatile__("mrs %0, cntfrq_el0" : "=r"(freq));
    if (freq != 0)
    {
        return freq;
    }
#elif !defined(__x86_64__)
    return 1'000'000'000ULL;
#endif

    // Measure invariant TSC rate directly against steady_clock across a 2ms window once per
    // process, avoiding hypervisor-masked or synthetic CPUID frequency leaves.
    //
    using Clock = std::chrono::steady_clock;
    const auto t0 = Clock::now();
    const uint64_t c0 = HwTicks();
    auto t1 = t0;
    do
    {
#if defined(__x86_64__)
        __asm__ __volatile__("pause");
#endif
        t1 = Clock::now();
    }
    while (t1 - t0 < std::chrono::milliseconds(2));

    const uint64_t c1 = HwTicks();
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
    if (ns <= 0 || c1 <= c0)
    {
        return 1'000'000'000ULL;
    }
    const unsigned __int128 hz =
        (static_cast<unsigned __int128>(c1 - c0) * 1'000'000'000ULL) /
        static_cast<unsigned __int128>(ns);
    return hz > 0 ? static_cast<uint64_t>(hz) : 1'000'000'000ULL;
}

inline uint64_t HwTickFreqHz() noexcept
{
    static const uint64_t s_freqHz = CalibrateHwTickFreqHz();
    return s_freqHz;
}

inline uint64_t HwTicksForInterval(time::Interval interval) noexcept
{
    const int64_t us = interval.count();
    if (us <= 0)
    {
        return 0;
    }
    const unsigned __int128 scaled =
        (static_cast<unsigned __int128>(static_cast<uint64_t>(us)) * HwTickFreqHz()) /
        1'000'000ULL;
    constexpr unsigned __int128 kMaxTicks = static_cast<unsigned __int128>(UINT64_MAX / 2);
    if (scaled >= kMaxTicks)
    {
        return static_cast<uint64_t>(kMaxTicks);
    }
    const uint64_t ticks = static_cast<uint64_t>(scaled);
    return ticks > 0 ? ticks : 1;
}

} // end namespace detail
} // end namespace work
} // end namespace coop
