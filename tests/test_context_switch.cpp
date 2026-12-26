#include <array>
#include <cstdint>
#include <cstdlib>
#include <memory>

#include <gtest/gtest.h>

#if defined(__x86_64__)
#include <immintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#endif

#include "coop/detail/asan_fiber.h"
#include "coop/detail/context_switch.h"
#include "coop/detail/stack_walk.h"

namespace
{

// Exercise the production switch cores (_coop_switch_context, _coop_switch_context_to_fast, and
// _coop_switch_context_fast) across all four save/restore mode combinations without constructing
// a scheduler or requiring io_uring.
//
struct BareContext
{
    static constexpr size_t kStackSize = 64 * 1024;
    std::unique_ptr<uint8_t[]> stack{new uint8_t[kStackSize]};
    void* sp = nullptr;
    void* nativeSp = nullptr;
    bool fastSaved = false;
    coop::detail::StackRegion nativeRegion;
#if COOP_HAVE_TSAN
    void* fiber = nullptr;
    void* nativeFiber = nullptr;
#endif
    void (*entry)(BareContext*) = nullptr;
    void* data = nullptr;
    bool completed = false;

    explicit BareContext(void (*fn)(BareContext*), void* arg) : entry(fn), data(arg)
    {
#if COOP_HAVE_ASAN
        nativeRegion = coop::detail::CurrentThreadStack();
#endif
#if COOP_HAVE_TSAN
        nativeFiber = coop::detail::TsanCurrentFiber();
        fiber = coop::detail::TsanCreateFiber();
#endif
        auto top = reinterpret_cast<uintptr_t>(stack.get() + kStackSize) & ~uintptr_t{15};
        sp = ContextInit(reinterpret_cast<void*>(top), reinterpret_cast<coop::Context*>(this));
    }

    ~BareContext()
    {
#if COOP_HAVE_TSAN
        coop::detail::TsanDestroyFiber(fiber);
#endif
    }

    coop::detail::StackBounds Bounds() const
    {
        auto const lo = reinterpret_cast<uintptr_t>(stack.get());
        return {lo, lo + kStackSize};
    }

    int Resume(int result)
    {
        void* targetSp = sp;
        bool const targetFast = fastSaved;
        fastSaved = false;
        COOP_ASAN_SWITCH_BEGIN((coop::detail::StackRegion{stack.get(), kStackSize}));
        COOP_TSAN_SWITCH(fiber);
        int value = ContextSwitchTo(&nativeSp, targetSp, result, targetFast);
        COOP_ASAN_SWITCH_END();
        return value;
    }

    int Yield(int result)
    {
        fastSaved = false;
        void* targetSp = nativeSp;
        COOP_ASAN_SWITCH_BEGIN(nativeRegion);
        COOP_TSAN_SWITCH(nativeFiber);
        int value = ContextSwitch(&sp, targetSp, result);
        COOP_ASAN_SWITCH_END();
        return value;
    }

    COOP_PRESERVE_NONE __attribute__((noinline)) int YieldFast(int result)
    {
        void* targetSp = nativeSp;
#if COOP_HAVE_PRESERVE_NONE
        fastSaved = true;
#else
        fastSaved = false;
#endif
        COOP_ASAN_SWITCH_BEGIN(nativeRegion);
        COOP_TSAN_SWITCH(nativeFiber);
        int value = ContextSwitchFast(&sp, targetSp, result, 0 /* targetFast */);
        COOP_ASAN_SWITCH_END();
        return value;
    }

    COOP_PRESERVE_NONE __attribute__((noinline)) int SwitchFastTo(BareContext& peer, int result)
    {
        peer.nativeSp = nativeSp;
        peer.nativeRegion = nativeRegion;
#if COOP_HAVE_TSAN
        peer.nativeFiber = nativeFiber;
#endif
        void* targetSp = peer.sp;
        int const targetFast = peer.fastSaved ? 1 : 0;
        peer.fastSaved = false;
#if COOP_HAVE_PRESERVE_NONE
        fastSaved = true;
#else
        fastSaved = false;
#endif
        COOP_ASAN_SWITCH_BEGIN((coop::detail::StackRegion{peer.stack.get(), kStackSize}));
        COOP_TSAN_SWITCH(peer.fiber);
        int value = ContextSwitchFast(&sp, targetSp, result, targetFast);
        COOP_ASAN_SWITCH_END();
        return value;
    }

    int SwitchFullTo(BareContext& peer, int result)
    {
        peer.nativeSp = nativeSp;
        peer.nativeRegion = nativeRegion;
#if COOP_HAVE_TSAN
        peer.nativeFiber = nativeFiber;
#endif
        void* targetSp = peer.sp;
        bool const targetFast = peer.fastSaved;
        peer.fastSaved = false;
        fastSaved = false;
        COOP_ASAN_SWITCH_BEGIN((coop::detail::StackRegion{peer.stack.get(), kStackSize}));
        COOP_TSAN_SWITCH(peer.fiber);
        int value = ContextSwitchTo(&sp, targetSp, result, targetFast);
        COOP_ASAN_SWITCH_END();
        return value;
    }
};

constexpr int kRounds = 32;

struct GprMatrixProbe
{
    BareContext* peer = nullptr;
    uint64_t seed = 0;
    bool mixFullAndFast = false;
    std::array<uint64_t, kRounds> checksums{};
    std::array<int, kRounds> received{};
};

__attribute__((noinline)) void ProbeGprTransitions(BareContext* self)
{
    auto& p = *static_cast<GprMatrixProbe*>(self->data);
    for (int i = 0; i < kRounds; ++i)
    {
        uint64_t r0 = p.seed ^ (0x1111111111111111ULL * (i + 1));
        uint64_t r1 = p.seed + (0x2222222222222222ULL * (i + 1));
        uint64_t r2 = p.seed ^ (0x3333333333333333ULL * (i + 1));
        uint64_t r3 = p.seed + (0x4444444444444444ULL * (i + 1));
        uint64_t r4 = p.seed ^ (0x5555555555555555ULL * (i + 1));
        uint64_t r5 = p.seed + (0x6666666666666666ULL * (i + 1));
        uint64_t const expected = r0 ^ (r1 << 1) ^ (r2 >> 1) ^ r3 ^ (r4 * 3) ^ r5;

        asm volatile("" : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3), "+r"(r4), "+r"(r5));
        int ret = 0;
        if (p.peer != nullptr)
        {
            bool const useFast = !p.mixFullAndFast || ((i & 1) == 0);
            ret = useFast ? self->SwitchFastTo(*p.peer, 100 + i)
                          : self->SwitchFullTo(*p.peer, 100 + i);
        }
        else
        {
            bool const useFast = !p.mixFullAndFast || ((i & 1) == 0);
            ret = useFast ? self->YieldFast(200 + i) : self->Yield(200 + i);
        }
        asm volatile("" : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3), "+r"(r4), "+r"(r5));

        p.checksums[i] = (r0 ^ (r1 << 1) ^ (r2 >> 1) ^ r3 ^ (r4 * 3) ^ r5) - expected;
        p.received[i] = ret;
    }
}

__attribute__((noinline)) void DeepFastYieldFrame(BareContext* self, int depth)
{
    if (depth > 0)
    {
        DeepFastYieldFrame(self, depth - 1);
        asm volatile("");
        return;
    }
    self->YieldFast(777);
}

void ProbeFastSavedStackWalk(BareContext* self)
{
    DeepFastYieldFrame(self, 3);
}

} // end anonymous namespace

// The assembly trampoline expects this symbol. This standalone executable supplies a minimal
// entry point instead of linking the runtime's Context lifecycle and its scheduler dependencies.
//
extern "C" void CoopContextEntry(coop::Context* opaque)
{
    COOP_ASAN_SWITCH_FIRST_ENTRY();
    auto* context = reinterpret_cast<BareContext*>(opaque);
    context->entry(context);
    context->completed = true;
    context->fastSaved = false;
    void* targetSp = context->nativeSp;
    COOP_ASAN_SWITCH_BEGIN_FINAL(context->nativeRegion);
#if COOP_HAVE_TSAN
    COOP_TSAN_SWITCH(context->nativeFiber);
#endif
    ContextSwitch(&context->sp, targetSp, -1);
    std::abort();
}

TEST(ContextSwitchTest, PreserveNoneFastAndMixedTransitionsPreserveLiveGprs)
{
    // 1. fast -> full (fiber YieldFast -> native) and full -> fast (native Resume -> fiber),
    //    alternating with full -> full across rounds.
    //
    {
        GprMatrixProbe a{nullptr, 0xa5a5f00d12345678ULL, true};
        GprMatrixProbe b{nullptr, 0x5a5acafe87654321ULL, false};
        BareContext first(ProbeGprTransitions, &a);
        BareContext second(ProbeGprTransitions, &b);

        for (int i = 0; i <= kRounds; ++i)
        {
            EXPECT_EQ(first.Resume(300 + i), i < kRounds ? (200 + i) : -1);
            EXPECT_EQ(second.Resume(400 + i), i < kRounds ? (200 + i) : -1);
        }
        EXPECT_TRUE(first.completed);
        EXPECT_TRUE(second.completed);
        for (int i = 0; i < kRounds; ++i)
        {
            EXPECT_EQ(a.checksums[i], 0u) << "round " << i;
            EXPECT_EQ(b.checksums[i], 0u) << "round " << i;
            EXPECT_EQ(a.received[i], 301 + i);
            EXPECT_EQ(b.received[i], 401 + i);
        }
    }

    // 2. Direct peer-to-peer fast -> fast, fast -> full, and full -> fast transitions.
    //
    {
        GprMatrixProbe a{nullptr, 0xdeadbeefcafebabeULL, true};
        GprMatrixProbe b{nullptr, 0x0123456789abcdefULL, false};
        BareContext first(ProbeGprTransitions, &a);
        BareContext second(ProbeGprTransitions, &b);
        a.peer = &second;
        b.peer = &first;

        // First switches directly to second (which starts on ContextInit's full frame: fast -> full),
        // then second and first ping-pong across fast -> fast, full -> fast, and fast -> full until
        // first finishes and exits back to native, followed by resuming second's final exit.
        //
        EXPECT_EQ(first.Resume(900), -1);
        EXPECT_TRUE(first.completed);
        EXPECT_FALSE(second.completed);
        EXPECT_EQ(second.Resume(999), -1);
        EXPECT_TRUE(second.completed);

        for (int i = 0; i < kRounds; ++i)
        {
            EXPECT_EQ(a.checksums[i], 0u) << "first peer round " << i;
            EXPECT_EQ(b.checksums[i], 0u) << "second peer round " << i;
            EXPECT_EQ(a.received[i], 100 + i);
            EXPECT_EQ(b.received[i], i + 1 < kRounds ? (100 + i + 1) : 999);
        }
    }
}

TEST(ContextSwitchTest, FastSavedFrameMaintainsStackWalkLayout)
{
    BareContext fiber(ProbeFastSavedStackWalk, nullptr);
    ASSERT_EQ(fiber.Resume(0), 777);
#if COOP_HAVE_PRESERVE_NONE
    EXPECT_TRUE(fiber.fastSaved);
#endif

    uintptr_t pc = 0;
    uintptr_t fp = 0;
    ASSERT_TRUE(coop::detail::ReadSavedStack(
        reinterpret_cast<uintptr_t>(fiber.sp), fiber.Bounds(), pc, fp));
    EXPECT_NE(pc, 0u);
    EXPECT_NE(fp, 0u);

    uintptr_t frames[16]{};
    int const depth = coop::detail::WalkFrameChain(fp, fiber.Bounds(), frames, 16);
    EXPECT_GE(depth, 4);

    EXPECT_EQ(fiber.Resume(0), -1);
    EXPECT_TRUE(fiber.completed);
}

#if defined(__x86_64__)

namespace
{

struct VectorProbe
{
    std::array<uint64_t, 8> wanted;
    std::array<std::array<uint64_t, 8>, kRounds> observed{};
    bool fastYield = false;
};

// Opaque register operands keep the vector genuinely live across both ordinary and preserve_none
// switch calls. The compiler must spill/reload it at the visible call boundary.
//
__attribute__((target("avx"))) void ProbeAvx(BareContext* context)
{
    auto& probe = *static_cast<VectorProbe*>(context->data);
    for (int i = 0; i < kRounds; i++)
    {
        __m256i value = _mm256_loadu_si256(reinterpret_cast<__m256i const*>(probe.wanted.data()));
        asm volatile("" : "+x"(value));
        if (probe.fastYield)
        {
            context->YieldFast(42);
        }
        else
        {
            context->Yield(42);
        }
        asm volatile("" : "+x"(value));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(probe.observed[i].data()), value);
    }
}

__attribute__((target("avx512f"))) void ProbeAvx512(BareContext* context)
{
    auto& probe = *static_cast<VectorProbe*>(context->data);
    for (int i = 0; i < kRounds; i++)
    {
        __m512i value = _mm512_loadu_si512(probe.wanted.data());
        asm volatile("" : "+v"(value));
        if (probe.fastYield)
        {
            context->YieldFast(42);
        }
        else
        {
            context->Yield(42);
        }
        asm volatile("" : "+v"(value));
        _mm512_storeu_si512(probe.observed[i].data(), value);
    }
}

void CheckLiveVectors(void (*entry)(BareContext*), size_t lanes, bool fastYield)
{
    VectorProbe a{{11, 22, 33, 44, 55, 66, 77, 88}, {}, fastYield};
    VectorProbe b{{99, 111, 222, 333, 444, 555, 666, 777}, {}, fastYield};
    BareContext first(entry, &a), second(entry, &b);
    for (int i = 0; i <= kRounds; i++)
    {
        EXPECT_EQ(first.Resume(0), i < kRounds ? 42 : -1);
        EXPECT_EQ(second.Resume(0), i < kRounds ? 42 : -1);
    }
    EXPECT_TRUE(first.completed);
    EXPECT_TRUE(second.completed);
    for (int i = 0; i < kRounds; i++)
    {
        for (size_t lane = 0; lane < lanes; lane++)
        {
            EXPECT_EQ(a.observed[i][lane], a.wanted[lane]);
            EXPECT_EQ(b.observed[i][lane], b.wanted[lane]);
        }
    }
}

} // end anonymous namespace

TEST(ContextSwitchTest, CompilerPreservesLiveAvxValues)
{
    if (!__builtin_cpu_supports("avx"))
    {
        GTEST_SKIP() << "AVX is unavailable";
    }
    CheckLiveVectors(ProbeAvx, 4, false);
    CheckLiveVectors(ProbeAvx, 4, true);
}

TEST(ContextSwitchTest, CompilerPreservesLiveAvx512Values)
{
    if (!__builtin_cpu_supports("avx512f"))
    {
        GTEST_SKIP() << "AVX-512 is unavailable";
    }
    CheckLiveVectors(ProbeAvx512, 8, false);
    CheckLiveVectors(ProbeAvx512, 8, true);
}

#endif

#if defined(__aarch64__)

extern "C" int CoopTestWithDRegisters(
    uint64_t const* expected, uint64_t* observed, int (*callback)(void*), void* arg);

namespace
{

struct RegisterProbe
{
    std::array<uint64_t, 8> wanted;
    std::array<std::array<uint64_t, 8>, kRounds> observed{};
    std::array<int, kRounds> results{};
};

int YieldWithDRegisters(void* opaque)
{
    return static_cast<BareContext*>(opaque)->Yield(42);
}

void ProbeDRegisters(BareContext* context)
{
    auto& probe = *static_cast<RegisterProbe*>(context->data);
    for (int i = 0; i < kRounds; i++)
    {
        probe.results[i] = CoopTestWithDRegisters(
            probe.wanted.data(), probe.observed[i].data(), YieldWithDRegisters, context);
    }
}

void ProbeFastNeonRegisters(BareContext* context)
{
    auto& probe = *static_cast<RegisterProbe*>(context->data);
    for (int i = 0; i < kRounds; i++)
    {
        uint64x2_t v0 = vld1q_u64(&probe.wanted[0]);
        uint64x2_t v1 = vld1q_u64(&probe.wanted[2]);
        uint64x2_t v2 = vld1q_u64(&probe.wanted[4]);
        uint64x2_t v3 = vld1q_u64(&probe.wanted[6]);
        asm volatile("" : "+w"(v0), "+w"(v1), "+w"(v2), "+w"(v3));
        probe.results[i] = context->YieldFast(42);
        asm volatile("" : "+w"(v0), "+w"(v1), "+w"(v2), "+w"(v3));
        vst1q_u64(&probe.observed[i][0], v0);
        vst1q_u64(&probe.observed[i][2], v1);
        vst1q_u64(&probe.observed[i][4], v2);
        vst1q_u64(&probe.observed[i][6], v3);
    }
}

} // end anonymous namespace

TEST(ContextSwitchTest, PreservesAllArmCalleeSavedSimdRegisters)
{
    RegisterProbe a{{0x100000001, 0x200000002, 0x300000003, 0x400000004,
                     0x500000005, 0x600000006, 0x700000007, 0x800000008}};
    RegisterProbe b{{0xfedcba9876543210, 0xedcba98765432101, 0xdcba987654321012,
                     0xcba9876543210123, 0xba98765432101234, 0xa987654321012345,
                     0x9876543210123456, 0x8765432101234567}};
    BareContext first(ProbeDRegisters, &a), second(ProbeDRegisters, &b);
    for (int i = 0; i <= kRounds; i++)
    {
        EXPECT_EQ(first.Resume(71), i < kRounds ? 42 : -1);
        EXPECT_EQ(second.Resume(72), i < kRounds ? 42 : -1);
    }
    EXPECT_TRUE(first.completed);
    EXPECT_TRUE(second.completed);
    for (int i = 0; i < kRounds; i++)
    {
        EXPECT_EQ(a.observed[i], a.wanted) << "first context, round " << i;
        EXPECT_EQ(b.observed[i], b.wanted) << "second context, round " << i;
        EXPECT_EQ(a.results[i], 71);
        EXPECT_EQ(b.results[i], 72);
    }
}

TEST(ContextSwitchTest, CompilerPreservesArmNeonAcrossYieldFastAndMixedFullPeer)
{
    RegisterProbe fullPeer{{0x100000001, 0x200000002, 0x300000003, 0x400000004,
                            0x500000005, 0x600000006, 0x700000007, 0x800000008}};
    RegisterProbe fastPeer{{0xfedcba9876543210, 0xedcba98765432101, 0xdcba987654321012,
                            0xcba9876543210123, 0xba98765432101234, 0xa987654321012345,
                            0x9876543210123456, 0x8765432101234567}};
    BareContext first(ProbeDRegisters, &fullPeer), second(ProbeFastNeonRegisters, &fastPeer);
    for (int i = 0; i <= kRounds; i++)
    {
        EXPECT_EQ(first.Resume(81), i < kRounds ? 42 : -1);
        EXPECT_EQ(second.Resume(82), i < kRounds ? 42 : -1);
    }
    EXPECT_TRUE(first.completed);
    EXPECT_TRUE(second.completed);
    for (int i = 0; i < kRounds; i++)
    {
        EXPECT_EQ(fullPeer.observed[i], fullPeer.wanted) << "full context, round " << i;
        EXPECT_EQ(fastPeer.observed[i], fastPeer.wanted) << "fast context, round " << i;
        EXPECT_EQ(fullPeer.results[i], 81);
        EXPECT_EQ(fastPeer.results[i], 82);
    }
}

#endif
