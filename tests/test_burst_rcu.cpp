#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cfenv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <semaphore>
#include <type_traits>
#include <vector>

#include "coop/burst.h"
#include "coop/context.h"
#include "coop/cooperator.h"
#include "coop/coordinator.h"
#include "coop/io/handle.h"
#include "coop/io/timeout.h"
#include "coop/rcu.h"
#include "coop/self.h"
#include "coop/signal.h"
#include "coop/thread.h"
#include "coop/time/sleep.h"
#include "test_helpers.h"

namespace
{

// Compile-time invariants for BurstToken, NoYieldScope, and rcu::Guard.
//
static_assert(std::is_empty_v<coop::BurstToken>);
static_assert(std::is_trivially_copyable_v<coop::BurstToken>);
static_assert(!std::is_default_constructible_v<coop::BurstToken>);

#if !COOP_BURST_CHECKS_ACTIVE
static_assert(std::is_empty_v<coop::NoYieldScope>);
static_assert(sizeof(coop::NoYieldScope) == 1);
static_assert(std::is_empty_v<coop::rcu::Guard>);
static_assert(sizeof(coop::rcu::Guard) == 1);

struct ZeroOverheadBurstHolder
{
    uint64_t m_payload;
    [[no_unique_address]] coop::NoYieldScope m_burst;
};
static_assert(sizeof(ZeroOverheadBurstHolder) == sizeof(uint64_t));

struct ZeroOverheadRcuHolder
{
    uint64_t m_payload;
    [[no_unique_address]] coop::rcu::Guard m_rcu;
};
static_assert(sizeof(ZeroOverheadRcuHolder) == sizeof(uint64_t));
#endif

// Register-dense 16-lane state passed through COOP_PRESERVE_NONE step functions to exercise
// caller-saved GPR and FP register pressure across indirect calls.
//
struct PipelineAcc
{
    uint64_t v[16];
};

COOP_PRESERVE_NONE [[gnu::noinline]] uint64_t BurstStepMixA(
    coop::BurstToken tok,
    uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
    uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7) noexcept
{
    (void)tok;
    uint64_t const x = (a0 ^ (a4 << 7)) + (a1 ^ (a5 >> 3));
    uint64_t const y = (a2 + 0x9e3779b97f4a7c15ULL) ^ (a6 * 3ULL);
    uint64_t const z = (a3 ^ a7) * 0xbf58476d1ce4e5b9ULL;
    return x ^ y ^ z;
}

COOP_PRESERVE_NONE [[gnu::noinline]] uint64_t BurstStepMixB(
    coop::BurstToken tok,
    uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
    uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7) noexcept
{
    (void)tok;
    uint64_t const x = (a0 + a7) * 0x94d049bb133111ebULL;
    uint64_t const y = (a1 ^ (a2 << 11)) + (a3 ^ (a4 >> 5));
    uint64_t const z = (a5 + 0x517cc1b727220a95ULL) ^ a6;
    return (x >> 13) ^ y ^ z;
}

using BurstStepFn = decltype(&BurstStepMixA);

[[gnu::noinline]] float OpaqueFloat(float v) noexcept
{
    __asm__ __volatile__("" : "+X"(v));
    return v;
}

#if defined(__x86_64__)
__attribute__((noinline, target("avx512f")))
void DirtyHiZmmAndOpmaskHw() noexcept
{
    // Set all 512 bits of zmm16 and all 16 bits of k1 to 1 so hardware XINUSE bits 7 (Hi16_ZMM)
    // and 5 (Opmask) transition out of INIT state.
    //
    __asm__ __volatile__(
        "vpternlogd $0xff, %%zmm16, %%zmm16, %%zmm16\n\t"
        "kxnorw %%k1, %%k1, %%k1\n\t"
        :
        :
        : "zmm16", "k1");
}

__attribute__((noinline, target("amx-tile")))
void DirtyAmxTile0Hw(void const* buf64) noexcept
{
    long const stride = 64;
    __asm__ __volatile__(
        "tileloadd (%0, %1, 1), %%tmm0\n\t"
        :
        : "r"(buf64), "r"(stride)
        : "memory");
}
#endif

} // end anonymous namespace

// ---------------------------------------------------------------------------
// Part 1: NoYieldScope, BurstToken, COOP_PRESERVE_NONE, ColdSlowPath/ColdYield
// ---------------------------------------------------------------------------

TEST(BurstTest, NoYieldScopeNestingAndToken)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        auto* co = ctx->GetCooperator();
        EXPECT_EQ(co->NoYieldDepth(), 0u);

        {
            coop::NoYieldScope outer("outer_burst_site");
            coop::BurstToken tok = outer.Token();
#if COOP_BURST_CHECKS_ACTIVE
            EXPECT_TRUE(coop::InNoYieldScope());
            EXPECT_EQ(co->NoYieldDepth(), 1u);
            ASSERT_NE(co->NoYieldSite(), nullptr);
            EXPECT_STREQ(co->NoYieldSite(), "outer_burst_site");
#endif
            {
                coop::NoYieldScope inner("inner_burst_site");
#if COOP_BURST_CHECKS_ACTIVE
                EXPECT_EQ(co->NoYieldDepth(), 2u);
                EXPECT_STREQ(co->NoYieldSite(), "outer_burst_site");
#endif
                uint64_t r = BurstStepMixA(tok, 1, 2, 3, 4, 5, 6, 7, 8);
                EXPECT_NE(r, 0u);
            }
#if COOP_BURST_CHECKS_ACTIVE
            EXPECT_EQ(co->NoYieldDepth(), 1u);
            EXPECT_STREQ(co->NoYieldSite(), "outer_burst_site");
#endif
        }

        EXPECT_FALSE(coop::InNoYieldScope());
        EXPECT_EQ(co->NoYieldDepth(), 0u);
        EXPECT_EQ(co->NoYieldSite(), nullptr);
    });
}

#ifndef NDEBUG
TEST(BurstDeathTest, YieldInsideNoYieldScopeAbortsWithSite)
{
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
    EXPECT_DEATH(
        test::RunInCooperator([](coop::Context*)
        {
            coop::NoYieldScope burst("forbidden_yield_burst_site");
            coop::Yield();
        }),
        "forbidden_yield_burst_site");
}

TEST(BurstDeathTest, BlockInsideNoYieldScopeAbortsWithSite)
{
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
    EXPECT_DEATH(
        test::RunInCooperator([](coop::Context* ctx)
        {
            coop::Coordinator held;
            held.TryAcquire(ctx);
            coop::NoYieldScope burst("forbidden_block_burst_site");
            held.Acquire(ctx);
        }),
        "forbidden_block_burst_site");
}

TEST(BurstDeathTest, WaitWithoutYieldInsideNoYieldScopeAbortsWithSite)
{
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
    EXPECT_DEATH(
        test::RunInCooperator([](coop::Context* ctx)
        {
            coop::Coordinator coord;
            coop::io::Handle handle(ctx, ctx->GetCooperator()->GetUring(), &coord);
            ASSERT_TRUE(coop::io::Timeout(handle, std::chrono::milliseconds(1)));
            coop::NoYieldScope burst("forbidden_wait_without_yield_site");
            (void)handle.WaitWithoutYield();
        }),
        "forbidden_wait_without_yield_site");
}

TEST(BurstTest, AdversarialOutermostExitTriggersCheckpoint)
{
    coop::CooperatorConfiguration cfg = coop::s_defaultCooperatorConfiguration;
    cfg.schedulingMode = coop::SchedulingMode::Seeded;
    cfg.yieldPolicy = coop::YieldPolicy::Adversarial;
    cfg.schedulingSeed = 0x123456789abcdef0ULL;

    coop::Cooperator co(cfg);
    coop::Thread thread(&co);

    co.SubmitSync([](coop::Context* ctx)
    {
        std::atomic<int> peerTurns{0};
        std::atomic<bool> done{false};

        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* peer)
        {
            while (!done.load(std::memory_order_relaxed))
            {
                peerTurns.fetch_add(1, std::memory_order_relaxed);
                peer->Yield(true);
            }
        }));

        int const beforeBurst = peerTurns.load(std::memory_order_relaxed);
        {
            coop::NoYieldScope outer("adversarial_outer");
            {
                coop::NoYieldScope inner("adversarial_inner");
                EXPECT_EQ(peerTurns.load(std::memory_order_relaxed), beforeBurst);
            }
            // Inner exit must NOT yield while outer is still active.
            //
            EXPECT_EQ(peerTurns.load(std::memory_order_relaxed), beforeBurst);
        }
        // Outermost exit in adversarial debug mode checkpoints to the runnable peer.
        //
        EXPECT_GT(peerTurns.load(std::memory_order_relaxed), beforeBurst);

        done.store(true, std::memory_order_relaxed);
        ctx->JoinChildren();
        ctx->GetCooperator()->Shutdown();
    });
}
#endif // !NDEBUG

TEST(BurstTest, PreserveNoneMultiStepPipelineWithLiveRegistersAndSwitches)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        std::atomic<bool> stopPeer{false};
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* peer)
        {
            uint64_t salt = 0xfeedfacecafebeefULL;
            while (!stopPeer.load(std::memory_order_relaxed))
            {
                {
                    coop::NoYieldScope scope("peer_burst");
                    auto tok = scope.Token();
                    salt = BurstStepMixB(
                        tok, salt, salt + 1, salt + 2, salt + 3,
                        salt + 4, salt + 5, salt + 6, salt + 7);
                }
                peer->Yield(true);
            }
            EXPECT_NE(salt, 0u);
        }));

        std::array<BurstStepFn, 2> const steps = {&BurstStepMixA, &BurstStepMixB};

        auto runPipeline = [&](bool withYields) -> uint64_t
        {
            // Keep 16 distinct 64-bit integer values and 4 double accumulators live across both
            // indirect preserve_none calls inside each burst and full context switches outside.
            //
            uint64_t r0  = 0x0102030405060708ULL;
            uint64_t r1  = 0x1112131415161718ULL;
            uint64_t r2  = 0x2122232425262728ULL;
            uint64_t r3  = 0x3132333435363738ULL;
            uint64_t r4  = 0x4142434445464748ULL;
            uint64_t r5  = 0x5152535455565758ULL;
            uint64_t r6  = 0x6162636465666768ULL;
            uint64_t r7  = 0x7172737475767778ULL;
            uint64_t r8  = 0x8182838485868788ULL;
            uint64_t r9  = 0x9192939495969798ULL;
            uint64_t r10 = 0xa1a2a3a4a5a6a7a8ULL;
            uint64_t r11 = 0xb1b2b3b4b5b6b7b8ULL;
            uint64_t r12 = 0xc1c2c3c4c5c6c7c8ULL;
            uint64_t r13 = 0xd1d2d3d4d5d6d7d8ULL;
            uint64_t r14 = 0xe1e2e3e4e5e6e7e8ULL;
            uint64_t r15 = 0xf1f2f3f4f5f6f7f8ULL;
            double f0 = 1.25;
            double f1 = 2.50;
            double f2 = 3.75;
            double f3 = 5.00;

            uint32_t coldHits = 0;

            for (int iter = 0; iter < 256; ++iter)
            {
                {
                    coop::NoYieldScope burst("pipeline_burst");
                    coop::BurstToken const tok = burst.Token();

                    BurstStepFn const fn0 = steps[static_cast<size_t>(iter & 1)];
                    BurstStepFn const fn1 = steps[static_cast<size_t>((iter + 1) & 1)];

                    uint64_t const lo = fn0(tok, r0, r1, r2, r3, r4, r5, r6, r7);
                    uint64_t const hi = fn1(tok, r8, r9, r10, r11, r12, r13, r14, r15);

                    r0  ^= lo;        r8  ^= hi;
                    r1  += r8;        r9  += r0;
                    r2  ^= (r9 >> 3); r10 ^= (r1 << 5);
                    r3  += r10;       r11 += r2;
                    r4  ^= r11;       r12 ^= r3;
                    r5  += r12;       r13 += r4;
                    r6  ^= r13;       r14 ^= r5;
                    r7  += r14;       r15 += r6 ^ lo ^ hi;

                    f0 = f0 * 1.0009765625 + 0.125;
                    f1 = f1 * 0.9990234375 + f0 * 0.0625;
                    f2 = f2 + f1 * 0.03125;
                    f3 = f3 * 0.99951171875 + f2 * 0.015625;

                    if ((iter & 63) == 63) [[unlikely]]
                    {
                        coop::ColdCall([&]() noexcept { ++coldHits; });
                    }
                }

                if (withYields && (iter & 7) == 7) [[unlikely]]
                {
                    coop::ColdSlowPath([&]
                    {
                        coop::ColdYield(true);
                    });
                }
            }

            EXPECT_EQ(coldHits, 4u);
            uint64_t const fpBits =
                std::bit_cast<uint64_t>(f0) ^
                std::bit_cast<uint64_t>(f1) ^
                std::bit_cast<uint64_t>(f2) ^
                std::bit_cast<uint64_t>(f3);
            return r0 ^ r1 ^ r2 ^ r3 ^ r4 ^ r5 ^ r6 ^ r7 ^
                   r8 ^ r9 ^ r10 ^ r11 ^ r12 ^ r13 ^ r14 ^ r15 ^ fpBits;
        };

        uint64_t const expected = runPipeline(false);
        uint64_t const actualWithSwitches = runPipeline(true);
        EXPECT_EQ(actualWithSwitches, expected);

        stopPeer.store(true, std::memory_order_relaxed);
        ctx->JoinChildren();
    });
}

// ---------------------------------------------------------------------------
// Exotic Register Leases: FpModeLease, Avx512BurstLease, AmxTileLease
// ---------------------------------------------------------------------------

TEST(BurstRegTest, FpModeLeaseFlushDenormalsAndSiblingIsolation)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        uint32_t const baselineCtrl =
            coop::reg::ReadFpControl() & coop::reg::kFpControlBitsMask;
        float const subnormal = OpaqueFloat(1e-40f);
        float const half = OpaqueFloat(0.5f);

        // Outside FpModeLease: IEEE-754 gradual underflow preserves non-zero subnormals.
        //
        EXPECT_GT(subnormal * half, 0.0f);

        std::atomic<bool> stopSibling{false};
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* sibling)
        {
            while (!stopSibling.load(std::memory_order_relaxed))
            {
                EXPECT_EQ(coop::reg::ReadFpControl() & coop::reg::kFpControlBitsMask,
                          baselineCtrl);
                float const s = OpaqueFloat(1e-40f) * OpaqueFloat(0.5f);
                EXPECT_GT(s, 0.0f);
                sibling->Yield(true);
            }
        }));

        for (int iter = 0; iter < 32; ++iter)
        {
            {
                coop::reg::FpModeLease outer(coop::reg::FpMode::FlushDenormals);
                EXPECT_TRUE(outer.Changed());
                EXPECT_EQ(OpaqueFloat(subnormal) * OpaqueFloat(half), 0.0f);

                {
                    // Nested identical mode skips redundant control-register writes.
                    //
                    coop::reg::FpModeLease inner(coop::reg::FpMode::FlushDenormals);
                    EXPECT_FALSE(inner.Changed());
                    EXPECT_EQ(OpaqueFloat(subnormal) * OpaqueFloat(half), 0.0f);
                }

                // Still inside outer lease: FTZ remains active.
                //
                EXPECT_EQ(OpaqueFloat(subnormal) * OpaqueFloat(half), 0.0f);
            }

            EXPECT_EQ(coop::reg::ReadFpControl() & coop::reg::kFpControlBitsMask, baselineCtrl);
            EXPECT_GT(OpaqueFloat(subnormal) * OpaqueFloat(half), 0.0f);
            ctx->Yield(true);
        }

        // Verify directional rounding modes on both x86_64 and aarch64. Refresh operands via
        // OpaqueFloat inside each scope so -O3 GVN/CSE cannot reuse the RoundUp sum in RoundDown.
        //
        {
            coop::reg::FpModeLease up(coop::reg::FpMode::RoundUp);
            EXPECT_GT(OpaqueFloat(1.0f) + OpaqueFloat(1e-20f), 1.0f);
            EXPECT_EQ(OpaqueFloat(-1.0f) - OpaqueFloat(1e-20f), -1.0f);
        }
        {
            coop::reg::FpModeLease down(coop::reg::FpMode::RoundDown);
            EXPECT_EQ(OpaqueFloat(1.0f) + OpaqueFloat(1e-20f), 1.0f);
            EXPECT_LT(OpaqueFloat(-1.0f) - OpaqueFloat(1e-20f), -1.0f);
        }
        EXPECT_EQ(coop::reg::ReadFpControl() & coop::reg::kFpControlBitsMask, baselineCtrl);

        stopSibling.store(true, std::memory_order_relaxed);
        ctx->JoinChildren();
    });
}

TEST(BurstRegTest, FpModeLeasePreservesStickyExceptionFlagsWhileRestoringControlBits)
{
    test::RunInCooperator([](coop::Context*)
    {
        std::feclearexcept(FE_ALL_EXCEPT);
        uint32_t const baselineCtrl =
            coop::reg::ReadFpControl() & coop::reg::kFpControlBitsMask;

        {
            coop::reg::FpModeLease lease(
                coop::reg::FpMode::FlushDenormals | coop::reg::FpMode::RoundTowardZero);
            ASSERT_TRUE(lease.Changed());

            // Raise IEEE-754 FE_INVALID (0.0f / 0.0f -> NaN) inside the lease.
            //
            float const nanVal = OpaqueFloat(0.0f) / OpaqueFloat(0.0f);
            EXPECT_TRUE(std::isnan(nanVal));
            EXPECT_NE(std::fetestexcept(FE_INVALID), 0);
        }

        // Control bits (FTZ/DAZ/rounding) must be restored while FE_INVALID remains set.
        //
        EXPECT_EQ(coop::reg::ReadFpControl() & coop::reg::kFpControlBitsMask, baselineCtrl);
        EXPECT_NE(std::fetestexcept(FE_INVALID), 0);
#if defined(__x86_64__)
        EXPECT_NE(coop::reg::ReadFpControl() & 0x01u, 0u);
#endif
        std::feclearexcept(FE_ALL_EXCEPT);
    });
}

TEST(BurstRegTest, Avx512BurstLeaseAndPreParkXInUseScrub)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        auto* co = ctx->GetCooperator();
        (void)coop::reg::Avx512Supported();
        (void)coop::reg::XInUseMask();
        co->ScrubDirtyXState();
        EXPECT_EQ(co->DirtyXState(), 0u);

        uint64_t liveMaskDuringBurst = 0;
        {
            coop::reg::Avx512BurstLease lease("avx512_test_burst");
            EXPECT_NE(co->DirtyXState() & coop::reg::kDirtyHiZmm, 0u);

#if defined(__x86_64__)
            if (coop::reg::Avx512Supported())
            {
                DirtyHiZmmAndOpmaskHw();
                liveMaskDuringBurst = coop::reg::XInUseMask();
            }
#endif
        }

#if defined(__x86_64__)
        if (coop::reg::Avx512Supported() && liveMaskDuringBurst != 0)
        {
            EXPECT_NE(liveMaskDuringBurst & coop::reg::kXInUseHi16Zmm, 0u);
            EXPECT_NE(liveMaskDuringBurst & coop::reg::kXInUseOpmask, 0u);
        }
#endif

        // Sample XInUseMask() immediately after ScrubDirtyXState() before GTest EXPECT_EQ
        // constructs AssertionResult temporaries (whose ASan fake-stack memset uses glibc's
        // AVX-512 zmm16/k1 implementation on AVX-512 hosts).
        //
        co->ScrubDirtyXState();
        uint64_t const postScrubMask = coop::reg::XInUseMask();
        EXPECT_EQ(co->DirtyXState(), 0u);
#if defined(__x86_64__)
        if (coop::reg::Avx512Supported())
        {
            EXPECT_EQ(postScrubMask & coop::reg::kXInUseAvx512Mask, 0u);
        }
#endif

        // Exercise automatic pre-park scrubbing across a real io_uring sleep wait. Under ASan,
        // ~Sleeper() fake-stack poisoning after WaitAndPoll() wakes calls glibc AVX-512 memset in
        // userspace, so only non-ASan builds assert post-Sleep XInUseMask() == 0.
        //
        {
            coop::reg::Avx512BurstLease lease("avx512_pre_park_burst");
#if defined(__x86_64__)
            if (coop::reg::Avx512Supported())
            {
                DirtyHiZmmAndOpmaskHw();
            }
#endif
        }
        EXPECT_NE(co->DirtyXState() & coop::reg::kDirtyHiZmm, 0u);
        auto const sleepRes = coop::time::Sleep(ctx, std::chrono::microseconds(300));
        uint64_t const postSleepMask = coop::reg::XInUseMask();
        EXPECT_EQ(sleepRes, coop::time::SleepResult::Ok);
        EXPECT_EQ(co->DirtyXState(), 0u);
#if defined(__x86_64__) && !COOP_HAVE_ASAN
        if (coop::reg::Avx512Supported())
        {
            EXPECT_EQ(postSleepMask & coop::reg::kXInUseAvx512Mask, 0u);
        }
#else
        (void)postSleepMask;
#endif
    });
}

TEST(BurstRegTest, AmxTileConfigAndTileLeaseHygiene)
{
    constexpr auto cfgA = coop::reg::TileConfig::MakePalette1({{16, 64}, {16, 64}, {16, 64}});
    constexpr auto cfgB = coop::reg::TileConfig::MakePalette1({{8, 32}});
    static_assert(cfgA.paletteId == 1);
    static_assert(cfgA.rows[0] == 16 && cfgA.colsb[0] == 64);
    static_assert(cfgA.rows[3] == 0 && cfgA.colsb[3] == 0);
    static_assert(cfgA.Hash() != 0);
    static_assert(cfgB.Hash() != 0);
    static_assert(cfgA.Hash() != cfgB.Hash());

    test::RunInCooperator([&](coop::Context* ctx)
    {
        auto* co = ctx->GetCooperator();
        co->ScrubDirtyXState();

        if (!coop::reg::AmxSupported())
        {
            EXPECT_EQ(co->ActiveTileCfgHash(), 0u);
            return;
        }

#if defined(__x86_64__)
        alignas(64) uint8_t nonZeroTile[1024];
        std::memset(nonZeroTile, 0x5a, sizeof(nonZeroTile));

        {
            coop::reg::AmxTileLease lease1(cfgA);
            EXPECT_TRUE(lease1.LoadedConfig());
            EXPECT_EQ(co->ActiveTileCfgHash(), cfgA.Hash());
            EXPECT_NE(co->DirtyXState() & coop::reg::kDirtyAmxTiles, 0u);

            DirtyAmxTile0Hw(nonZeroTile);
            uint64_t const inUse = coop::reg::XInUseMask();
            if (inUse != 0)
            {
                EXPECT_NE(inUse & coop::reg::kXInUseXTileData, 0u);
            }
        }

        // Consecutive burst with identical shape hits the cooperator's cached tile config hash.
        //
        {
            coop::reg::AmxTileLease lease2(cfgA);
            EXPECT_FALSE(lease2.LoadedConfig());
        }

        // Changing tile geometry reloads ldtilecfg and updates the cached hash.
        //
        {
            coop::reg::AmxTileLease lease3(cfgB);
            EXPECT_TRUE(lease3.LoadedConfig());
            EXPECT_EQ(co->ActiveTileCfgHash(), cfgB.Hash());
        }

        co->ScrubDirtyXState();
        EXPECT_EQ(co->DirtyXState(), 0u);
        EXPECT_EQ(co->ActiveTileCfgHash(), 0u);
        EXPECT_EQ(coop::reg::XInUseMask() &
                      (coop::reg::kXInUseXTileCfg | coop::reg::kXInUseXTileData),
                  0u);

        // Next burst after tilerelease reloads ldtilecfg cleanly.
        //
        {
            coop::reg::AmxTileLease lease4(cfgA);
            EXPECT_TRUE(lease4.LoadedConfig());
        }
        co->ScrubDirtyXState();
        EXPECT_EQ(coop::reg::XInUseMask() & coop::reg::kXInUseXTileData, 0u);
#endif
    });
}

// ---------------------------------------------------------------------------
// BurstScratch & BurstScratchLease
// ---------------------------------------------------------------------------

TEST(BurstScratchTest, LazyAllocationNestedAlignmentAndRewind)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        auto* co = ctx->GetCooperator();

        // Unused scratchpad allocates zero bytes on Cooperator construction.
        //
        EXPECT_FALSE(coop::BurstScratch::IsAllocated(co));
        EXPECT_EQ(coop::BurstScratch::Capacity(co), 0u);
        EXPECT_EQ(coop::BurstScratch::Used(co), 0u);

        uint8_t* firstAddr = nullptr;
        {
            coop::BurstScratchLease outer(co, "outer_scratch");
            EXPECT_TRUE(coop::BurstScratch::IsAllocated(co));
            EXPECT_EQ(outer.Capacity(), 65536u);

            auto* a = outer.Alloc<uint64_t>(5, 64);
            ASSERT_NE(a, nullptr);
            EXPECT_EQ(reinterpret_cast<uintptr_t>(a) % 64u, 0u);
            firstAddr = reinterpret_cast<uint8_t*>(a);
            for (size_t i = 0; i < 5; ++i)
            {
                a[i] = 0x1000ULL + i;
            }
            EXPECT_EQ(outer.Used(), 40u);

            size_t const outerWatermark = outer.Used();
            {
                coop::BurstScratchLease inner(co, "inner_scratch");
                EXPECT_EQ(inner.SavedWatermark(), outerWatermark);

                auto* b = inner.Alloc<uint32_t>(16, 256);
                ASSERT_NE(b, nullptr);
                EXPECT_EQ(reinterpret_cast<uintptr_t>(b) % 256u, 0u);
                std::memset(b, 0x7f, 16 * sizeof(uint32_t));

                auto* pageAligned = inner.Alloc<uint8_t>(128, 4096);
                ASSERT_NE(pageAligned, nullptr);
                EXPECT_EQ(reinterpret_cast<uintptr_t>(pageAligned) % 4096u, 0u);
                std::memset(pageAligned, 0x33, 128);

                // Exhaustion returns nullptr without disturbing the active watermark.
                //
                size_t const beforeFail = inner.Used();
                EXPECT_EQ(inner.Alloc<uint8_t>(inner.Capacity() + 1, 64), nullptr);
                EXPECT_EQ(inner.Used(), beforeFail);
            }

            // Inner scope rewound cleanly; outer data remains intact.
            //
            EXPECT_EQ(outer.Used(), outerWatermark);
            for (size_t i = 0; i < 5; ++i)
            {
                EXPECT_EQ(a[i], 0x1000ULL + i);
            }
        }

        EXPECT_EQ(coop::BurstScratch::Used(co), 0u);

        // Next burst reuses the exact hot L1 base address after context switch.
        //
        ctx->Yield(true);
        {
            coop::BurstScratchLease reuse("reuse_scratch");
            auto* again = reuse.Alloc<uint8_t>(64, 64);
            ASSERT_NE(again, nullptr);
            EXPECT_EQ(again, firstAddr);
        }
        EXPECT_EQ(coop::BurstScratch::Used(co), 0u);
    });
}

#if COOP_HAVE_ASAN
TEST(BurstScratchDeathTest, AsanCatchesUseAfterLeaseRewind)
{
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
    EXPECT_DEATH(
        test::RunInCooperator([](coop::Context*)
        {
            uint64_t volatile* dangling = nullptr;
            {
                coop::BurstScratchLease lease("asan_scratch");
                auto* buf = lease.Alloc<uint64_t>(8, 64);
                ASSERT_NE(buf, nullptr);
                buf[0] = 42;
                dangling = buf;
            }
            uint64_t sink = dangling[0];
            (void)sink;
        }),
        "use-after-poison");
}
#endif

// ---------------------------------------------------------------------------
// Part 2: coop::rcu — Zero-Instruction Read-Side RCU / Userspace QSBR
// ---------------------------------------------------------------------------

namespace
{

struct RcuSnapshot : coop::rcu::RetireEntry
{
    static constexpr uint64_t kLiveMagic = 0x5243555f4c495645ULL; // "RCU_LIVE"
    static constexpr uint64_t kDeadMagic = 0x444541445f524355ULL; // "DEAD_RCU"

    uint64_t magic{kLiveMagic};
    uint64_t a{0};
    uint64_t b{0};
    uint64_t sum{0};
    std::atomic<size_t>* reclaimedCounter{nullptr};

    RcuSnapshot(uint64_t valA, uint64_t valB, std::atomic<size_t>* counter) noexcept
    : a(valA)
    , b(valB)
    , sum(valA + valB)
    , reclaimedCounter(counter)
    {
        m_reclaim = [](coop::rcu::RetireEntry* base) noexcept
        {
            auto* self = static_cast<RcuSnapshot*>(base);
            assert(self->magic == kLiveMagic);
            self->magic = kDeadMagic;
            self->sum = ~self->sum;
            if (self->reclaimedCounter != nullptr)
            {
                self->reclaimedCounter->fetch_add(1, std::memory_order_relaxed);
            }
            delete self;
        };
    }
};

struct PlainNonIntrusiveConfig
{
    int version;
    std::atomic<int>* destroyedCount;

    ~PlainNonIntrusiveConfig()
    {
        if (destroyedCount != nullptr)
        {
            destroyedCount->fetch_add(1, std::memory_order_relaxed);
        }
    }
};

} // end anonymous namespace

TEST(RcuTest, SingleCooperatorReadSwapAndBatchReclaim)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        std::atomic<size_t> reclaimed{0};
        std::atomic<RcuSnapshot*> root{new RcuSnapshot(10, 32, &reclaimed)};

        {
            coop::rcu::Guard guard;
            RcuSnapshot* snap = coop::rcu::Load(root, guard);
            ASSERT_NE(snap, nullptr);
            EXPECT_EQ(snap->magic, RcuSnapshot::kLiveMagic);
            EXPECT_EQ(snap->a + snap->b, snap->sum);
            EXPECT_EQ(snap->sum, 42u);
        }

        auto* old = coop::rcu::Exchange(root, new RcuSnapshot(100, 200, &reclaimed));
        coop::rcu::Retire(old);
        EXPECT_EQ(coop::rcu::PendingCount(), 1u);
        EXPECT_EQ(coop::rcu::PollReclaim(), 1u);
        EXPECT_EQ(coop::rcu::PendingCount(), 0u);
        EXPECT_EQ(reclaimed.load(std::memory_order_relaxed), 1u);

        // Non-intrusive typed Retire<T>(T*) overload.
        //
        std::atomic<int> plainDestroyed{0};
        std::atomic<PlainNonIntrusiveConfig*> plainRoot{
            new PlainNonIntrusiveConfig{1, &plainDestroyed}};
        auto* oldPlain = coop::rcu::Exchange(
            plainRoot, new PlainNonIntrusiveConfig{2, &plainDestroyed});
        coop::rcu::Retire(oldPlain);
        EXPECT_EQ(coop::rcu::PollReclaim(), 1u);
        EXPECT_EQ(plainDestroyed.load(std::memory_order_relaxed), 1);

        // RetireBatch over an unlinked chain under a single global epoch bump.
        //
        auto* b1 = new RcuSnapshot(1, 2, &reclaimed);
        auto* b2 = new RcuSnapshot(3, 4, &reclaimed);
        auto* b3 = new RcuSnapshot(5, 6, &reclaimed);
        b1->m_next = b2;
        b2->m_next = b3;
        b3->m_next = nullptr;
        uint64_t const beforeBatch = coop::rcu::CurrentEpoch();
        coop::rcu::RetireBatch(b1, b3, 3);
        EXPECT_EQ(coop::rcu::CurrentEpoch(), beforeBatch + 2);
        EXPECT_EQ(coop::rcu::PollReclaim(), 3u);
        EXPECT_EQ(reclaimed.load(std::memory_order_relaxed), 4u);

        coop::rcu::Synchronize(ctx);
        delete plainRoot.load(std::memory_order_relaxed);
        delete root.load(std::memory_order_relaxed);
    });
}

TEST(RcuTest, ParkedIdleCooperatorDoesNotBlockReclamationOrSynchronize)
{
    std::binary_semaphore idleReady{0};
    std::atomic<size_t> reclaimed{0};
    std::atomic<RcuSnapshot*> sharedRoot{new RcuSnapshot(7, 9, &reclaimed)};
    coop::Signal* idleWakeSignal = nullptr;

    {
        coop::Cooperator idleCoop;
        coop::Cooperator activeCoop;
        coop::Thread idleThread(&idleCoop);
        coop::Thread activeThread(&activeCoop);

        // Park idleCoop inside io_uring WaitAndPoll() waiting on a cooperative signal.
        //
        idleCoop.Submit([&](coop::Context* ctx)
        {
            {
                coop::rcu::Guard g;
                auto* s = coop::rcu::Load(sharedRoot, g);
                EXPECT_EQ(s->sum, 16u);
            }

            coop::Signal wake(ctx);
            idleWakeSignal = &wake;
            idleReady.release();
            wake.Wait(ctx);

            // Upon waking, RcuOnline() restores participation and sees the latest snapshot.
            //
            {
                coop::rcu::Guard g;
                auto* s = coop::rcu::Load(sharedRoot, g);
                ASSERT_NE(s, nullptr);
                EXPECT_EQ(s->magic, RcuSnapshot::kLiveMagic);
                EXPECT_EQ(s->a + s->b, s->sum);
                EXPECT_GE(s->a, 128u);
            }
            ctx->GetCooperator()->Shutdown();
        });

        idleReady.acquire();
        // Give idleCoop a brief moment to enter WaitAndPoll() and publish RcuOffline() (slot == 0).
        //
        std::this_thread::sleep_for(std::chrono::milliseconds(5));

        activeCoop.SubmitSync([&](coop::Context* ctx)
        {
            for (uint64_t i = 1; i <= 128; ++i)
            {
                auto* displaced = coop::rcu::Exchange(
                    sharedRoot, new RcuSnapshot(i, i * 3, &reclaimed));
                coop::rcu::Retire(displaced);
                EXPECT_EQ(coop::rcu::PollReclaim(), 1u);
            }

            // Synchronize must return promptly while idleCoop remains parked offline in WaitAndPoll.
            //
            coop::rcu::Synchronize(ctx);
            EXPECT_EQ(reclaimed.load(std::memory_order_relaxed), 128u);
        });

        idleCoop.Submit([&](coop::Context* ctx)
        {
            idleWakeSignal->Notify(ctx, false);
        });
        activeCoop.Shutdown();
    }

    delete sharedRoot.load(std::memory_order_relaxed);
}

TEST(RcuTest, MultiCooperatorFourThreadsStressSwapPollAndSynchronize)
{
    constexpr int kNumCoops = 4;
    constexpr int kReadersPerCoop = 3;
    constexpr int kUpdatesPerWriter = 400;

    std::atomic<size_t> retiredTotal{0};
    std::atomic<size_t> reclaimedTotal{0};
    std::atomic<RcuSnapshot*> sharedRoot{new RcuSnapshot(1, 2, &reclaimedTotal)};
    std::atomic<int> writersFinished{0};
    std::atomic<bool> stopReaders{false};
    std::atomic<size_t> totalReads{0};

    {
        std::array<coop::Cooperator, kNumCoops> coops;
        std::vector<std::unique_ptr<coop::Thread>> threads;
        threads.reserve(kNumCoops);
        for (int i = 0; i < kNumCoops; ++i)
        {
            threads.push_back(std::make_unique<coop::Thread>(&coops[static_cast<size_t>(i)]));
        }

        for (int c = 0; c < kNumCoops; ++c)
        {
            coops[static_cast<size_t>(c)].Submit([&, c](coop::Context* rootCtx)
            {
                // Spawn concurrent reader fibers on every cooperator.
                //
                for (int r = 0; r < kReadersPerCoop; ++r)
                {
                    ASSERT_TRUE(rootCtx->GetCooperator()->Spawn([&](coop::Context* reader)
                    {
                        size_t localReads = 0;
                        while (!stopReaders.load(std::memory_order_relaxed))
                        {
                            for (int burst = 0; burst < 16; ++burst)
                            {
                                coop::rcu::Guard guard;
                                RcuSnapshot const* snap = coop::rcu::Load(sharedRoot, guard);
                                ASSERT_NE(snap, nullptr);
                                EXPECT_EQ(snap->magic, RcuSnapshot::kLiveMagic);
                                EXPECT_EQ(snap->a + snap->b, snap->sum);
                                ++localReads;
                            }
                            reader->Yield(true);
                        }
                        totalReads.fetch_add(localReads, std::memory_order_relaxed);
                    }));
                }

                // Cooperator root context acts as a concurrent writer + reclaimer.
                //
                for (int u = 0; u < kUpdatesPerWriter; ++u)
                {
                    uint64_t const a = (static_cast<uint64_t>(c) << 32) | static_cast<uint64_t>(u);
                    uint64_t const b = a ^ 0x55aa55aa55aa55aaULL;
                    auto* next = new RcuSnapshot(a, b, &reclaimedTotal);
                    auto* old = coop::rcu::Exchange(sharedRoot, next);

                    if ((u & 31) == 31)
                    {
                        // Exercise direct Synchronize() deletion alongside asynchronous Retire().
                        //
                        coop::rcu::Synchronize(rootCtx);
                        old->m_reclaim(old);
                        retiredTotal.fetch_add(1, std::memory_order_relaxed);
                    }
                    else
                    {
                        coop::rcu::Retire(old);
                        retiredTotal.fetch_add(1, std::memory_order_relaxed);
                        (void)coop::rcu::PollReclaim();
                    }

                    if ((u & 7) == 0)
                    {
                        rootCtx->Yield(true);
                    }
                }

                if (writersFinished.fetch_add(1, std::memory_order_acq_rel) + 1 == kNumCoops)
                {
                    stopReaders.store(true, std::memory_order_release);
                }

                while (!stopReaders.load(std::memory_order_acquire))
                {
                    (void)coop::rcu::PollReclaim();
                    rootCtx->Yield(true);
                }

                rootCtx->JoinChildren();
                coop::rcu::Synchronize(rootCtx);
                (void)coop::rcu::PollReclaim();
                rootCtx->GetCooperator()->Shutdown();
            });
        }
    }

    EXPECT_GT(totalReads.load(std::memory_order_relaxed), 0u);
    EXPECT_EQ(retiredTotal.load(std::memory_order_relaxed),
              static_cast<size_t>(kNumCoops * kUpdatesPerWriter));
    EXPECT_EQ(reclaimedTotal.load(std::memory_order_relaxed),
              retiredTotal.load(std::memory_order_relaxed));

    delete sharedRoot.load(std::memory_order_relaxed);
}

TEST(RcuTest, SynchronizeWorksUnconditionallyOnKilledContext)
{
    std::atomic<size_t> reclaimed{0};
    std::atomic<RcuSnapshot*> shared{new RcuSnapshot(11, 22, &reclaimed)};
    std::binary_semaphore readerStarted{0};
    std::atomic<bool> stopReader{false};

    {
        coop::Cooperator writerCoop;
        coop::Cooperator readerCoop;
        coop::Thread writerThread(&writerCoop);
        coop::Thread readerThread(&readerCoop);

        readerCoop.Submit([&](coop::Context* ctx)
        {
            readerStarted.release();
            while (!stopReader.load(std::memory_order_relaxed))
            {
                {
                    coop::rcu::Guard g;
                    RcuSnapshot const* s = coop::rcu::Load(shared, g);
                    EXPECT_EQ(s->magic, RcuSnapshot::kLiveMagic);
                    EXPECT_EQ(s->a + s->b, s->sum);
                }
                (void)coop::time::Sleep(ctx, std::chrono::microseconds(200));
            }
            ctx->GetCooperator()->Shutdown();
        });

        readerStarted.acquire();

        writerCoop.SubmitSync([&](coop::Context* ctx)
        {
            // Simulate RAII teardown on an already-killed context: Synchronize must still wait out
            // the full grace period without short-circuiting on IsKilled().
            //
            ctx->KillSelf(coop::KillCause::Kill);
            ASSERT_TRUE(ctx->IsKilled());

            auto* old = coop::rcu::Exchange(shared, new RcuSnapshot(33, 44, &reclaimed));
            coop::rcu::Synchronize(ctx);
            old->m_reclaim(old);
            EXPECT_EQ(reclaimed.load(std::memory_order_relaxed), 1u);
        });

        stopReader.store(true, std::memory_order_release);
        writerCoop.Shutdown();
    }

    delete shared.load(std::memory_order_relaxed);
}

TEST(RcuTest, DestroyingCooperatorWithPendingRcuRetireFromAnotherLiveCooperatorDoesNotDeadlock)
{
    // Cooperator A retires an RCU snapshot shortly before exiting, and a context running on live
    // exiting, and a context running on live cooperator B joins A's OS thread and destroys A
    // before B has yielded since A's retirement. A's RcuTeardown() must cooperatively advance B
    // via Yield() rather than sleeping B's OS thread forever waiting for B's RCU slot.
    //
    std::atomic<size_t> reclaimed{0};
    std::atomic<RcuSnapshot*> shared{new RcuSnapshot(100, 200, &reclaimed)};

    coop::Cooperator coopB;
    coop::Thread threadB(&coopB);

    bool finished = coopB.SubmitSync([&](coop::Context* ctxB)
    {
        auto coopA = std::make_unique<coop::Cooperator>();
        auto threadA = std::make_unique<coop::Thread>(coopA.get());

        // Ensure B is RCU-online at the current epoch before A retires a newer epoch.
        //
        {
            coop::rcu::Guard g;
            auto const* s = coop::rcu::Load(shared, g);
            EXPECT_EQ(s->sum, 300u);
        }

        std::binary_semaphore aRetired{0};
        ASSERT_TRUE(coopA->Submit([&](coop::Context* ctxA)
        {
            auto* old = coop::rcu::Exchange(shared, new RcuSnapshot(300, 400, &reclaimed));
            coop::rcu::Retire(old);
            aRetired.release();
            ctxA->GetCooperator()->Shutdown();
        }));

        // Block without yielding on B until A has retired `old` and exited Launch(), leaving B's
        // RCU slot strictly older than `old->m_graceEpoch` when `coopA.reset()` runs RcuTeardown!
        //
        aRetired.acquire();
        threadA.reset();
        coopA.reset();

        EXPECT_EQ(reclaimed.load(std::memory_order_acquire), 1u);
        (void)ctxB;
    });

    EXPECT_TRUE(finished);
    coopB.Shutdown();
    delete shared.load(std::memory_order_relaxed);
}

TEST(BurstTest, CanYieldReflectsOffThreadContextBareStackThunkAndNoYieldScopes)
{
    // Off-cooperator plain thread: false.
    //
    EXPECT_FALSE(coop::CanYield());

    std::atomic<bool> bareStackCanYield{true};
    struct BareStackProbe : coop::SubmissionEntry
    {
        std::atomic<bool>* m_out;
        std::binary_semaphore* m_done;

        BareStackProbe(std::atomic<bool>* out, std::binary_semaphore* done) noexcept
        : m_out(out)
        , m_done(done)
        {
            m_inline = true;
            m_invoke = [](coop::SubmissionEntry* e, coop::Context* scheduled)
            {
                auto* self = static_cast<BareStackProbe*>(e);
                if (scheduled == nullptr)
                {
                    self->m_out->store(coop::CanYield(), std::memory_order_release);
                }
                else
                {
                    self->m_out->store(false, std::memory_order_release);
                }
                self->m_done->release();
            };
            m_destroy = [](coop::SubmissionEntry*) {};
        }
    };

    coop::Cooperator co;
    coop::Thread thread(&co);
    ASSERT_TRUE(co.SubmitSync([](coop::Context*) {}));

    std::binary_semaphore probeDone{0};
    BareStackProbe probe(&bareStackCanYield, &probeDone);
    ASSERT_TRUE(co.PostNotification(&probe));
    probeDone.acquire();
    EXPECT_FALSE(bareStackCanYield.load(std::memory_order_acquire));

    ASSERT_TRUE(co.SubmitSync([](coop::Context*)
    {
        EXPECT_TRUE(coop::CanYield());

        {
            coop::detail::ThunkScope thunk;
            EXPECT_FALSE(coop::CanYield());
        }
        EXPECT_TRUE(coop::CanYield());

#if COOP_BURST_CHECKS_ACTIVE
        {
            coop::NoYieldScope burst("can_yield_test");
            EXPECT_FALSE(coop::CanYield());
        }
        {
            coop::rcu::Guard guard("can_yield_rcu_test");
            EXPECT_FALSE(coop::CanYield());
        }
        EXPECT_TRUE(coop::CanYield());
#endif
    }));

    co.Shutdown();
}
