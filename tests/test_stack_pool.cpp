#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <vector>

#include <gtest/gtest.h>

#include "coop/context.h"
#include "coop/cooperator.h"
#include "coop/detail/asan_fiber.h"
#include "coop/stack_pool.h"
#include "test_helpers.h"

TEST(StackPoolArenaTest, HugepageSlabResidencyAnd2MiBAlignment)
{
    coop::StackPool pool({.guardPages = false, .useHugepageSlabs = true});

    constexpr size_t kSlabSizes[] = {4096, 8192, 16384, 32768, 65536, 131072, 262144};
    for (size_t size : kSlabSizes)
    {
        SCOPED_TRACE(size);
        EXPECT_FALSE(pool.UsesGuardPages(size));

        void* ptr = pool.Allocate(size);
        ASSERT_NE(ptr, nullptr);
        EXPECT_EQ(reinterpret_cast<uintptr_t>(ptr) % alignof(coop::Context), 0u);
        EXPECT_TRUE(pool.IsSlabBacked(ptr));

        void const* slabBase = pool.FindSlabBase(ptr);
        ASSERT_NE(slabBase, nullptr);
        EXPECT_EQ(reinterpret_cast<uintptr_t>(slabBase) % coop::StackPool::SLAB_SIZE, 0u);

        // Touch both ends of the usable segment to verify backing pages fault cleanly.
        //
        size_t const usable = sizeof(coop::Context) + size;
        std::memset(ptr, 0x5A, 256);
        std::memset(static_cast<uint8_t*>(ptr) + usable - 256, 0xA5, 256);

        pool.Free(ptr, size);
    }

    // Segments larger than 256 KiB bypass 2 MiB slab sub-allocation to avoid internal
    // fragmentation while still pooling in their per-bucket retention rings.
    //
    for (size_t largeSize : {size_t(524288), size_t(1048576)})
    {
        SCOPED_TRACE(largeSize);
        void* ptr = pool.Allocate(largeSize);
        ASSERT_NE(ptr, nullptr);
        EXPECT_EQ(reinterpret_cast<uintptr_t>(ptr) % alignof(coop::Context), 0u);
        EXPECT_FALSE(pool.IsSlabBacked(ptr));
        pool.Free(ptr, largeSize);

        void* reused = pool.Allocate(largeSize);
        EXPECT_EQ(reused, ptr);
        pool.Free(reused, largeSize);
    }

    EXPECT_GT(pool.GetStats().activeSlabs, 0u);
    pool.Drain();
    EXPECT_EQ(pool.GetStats().cached, 0u);
    EXPECT_EQ(pool.GetStats().activeSlabs, 0u);
    EXPECT_EQ(pool.GetStats().liveSlabSegments, 0u);
}

TEST(StackPoolArenaTest, MixedSmallSizesShareSingle2MiBHugepageSlab)
{
    coop::StackPool pool({.guardPages = false, .useHugepageSlabs = true});

    void* p4k  = pool.Allocate(4096);
    void* p16k = pool.Allocate(16384);
    void* p32k = pool.Allocate(32768);
    void* p64k = pool.Allocate(65536);

    ASSERT_NE(p4k, nullptr);
    ASSERT_NE(p16k, nullptr);
    ASSERT_NE(p32k, nullptr);
    ASSERT_NE(p64k, nullptr);

    void const* base = pool.FindSlabBase(p4k);
    ASSERT_NE(base, nullptr);
    EXPECT_EQ(pool.FindSlabBase(p16k), base);
    EXPECT_EQ(pool.FindSlabBase(p32k), base);
    EXPECT_EQ(pool.FindSlabBase(p64k), base);
    EXPECT_EQ(pool.GetStats().activeSlabs, 1u);
    EXPECT_EQ(pool.GetStats().liveSlabSegments, 4u);

    pool.Free(p64k, 65536);
    pool.Free(p32k, 32768);
    pool.Free(p16k, 16384);
    pool.Free(p4k, 4096);

    EXPECT_EQ(pool.GetStats().activeSlabs, 1u);
    pool.Drain();
    EXPECT_EQ(pool.GetStats().activeSlabs, 0u);
}

TEST(StackPoolArenaTest, BurstOverflowSpillsToHeapAndUnmapsDrainedSlabs)
{
    constexpr size_t kStackSize = 16384;
    constexpr size_t kBurstCount = 1000;

    // 1. LIFO burst exit: overflow heap allocations exit first, keeping the hot 2 MiB slab
    //    working set resident in a single arena while freeing all 936 overflow segments.
    //
    {
        coop::StackPool pool({.guardPages = false, .useHugepageSlabs = true});
        uint32_t const cap = pool.GetBucketCap(kStackSize);
        ASSERT_EQ(cap, 32u);

        std::vector<void*> burst(kBurstCount, nullptr);
        size_t slabBackedCount = 0;
        for (size_t i = 0; i < kBurstCount; i++)
        {
            burst[i] = pool.Allocate(kStackSize);
            ASSERT_NE(burst[i], nullptr);
            if (pool.IsSlabBacked(burst[i]))
            {
                slabBackedCount++;
            }
        }

        // At most 2 * cap (64) 16 KiB segments (~1.05 MiB) are carved from a single 2 MiB slab;
        // all remaining burst segments spill to heap storage.
        //
        EXPECT_EQ(slabBackedCount, static_cast<size_t>(cap * 2));
        EXPECT_EQ(pool.GetStats().activeSlabs, 1u);

        for (size_t i = kBurstCount; i-- > 0;)
        {
            pool.Free(burst[i], kStackSize);
        }

        auto stats = pool.GetStats();
        EXPECT_EQ(stats.cached, cap);
        EXPECT_EQ(stats.activeSlabs, 1u);
        EXPECT_EQ(stats.liveSlabSegments, cap);

        for (uint32_t i = 0; i < cap; i++)
        {
            void* hot = pool.Allocate(kStackSize);
            EXPECT_TRUE(pool.IsSlabBacked(hot));
            pool.Free(hot, kStackSize);
        }
    }

    // 2. FIFO burst exit: early slab segments are evicted in strict FIFO order; once all 64
    //    slab segments are evicted, the 2 MiB slab unmaps immediately even before Drain().
    //
    {
        coop::StackPool pool({.guardPages = false, .useHugepageSlabs = true});
        std::vector<void*> burst(kBurstCount, nullptr);
        for (size_t i = 0; i < kBurstCount; i++)
        {
            burst[i] = pool.Allocate(kStackSize);
            ASSERT_NE(burst[i], nullptr);
        }
        EXPECT_EQ(pool.GetStats().activeSlabs, 1u);

        for (size_t i = 0; i < kBurstCount; i++)
        {
            pool.Free(burst[i], kStackSize);
        }

        EXPECT_EQ(pool.GetStats().cached, 32u);
        EXPECT_EQ(pool.GetStats().activeSlabs, 0u);
        EXPECT_EQ(pool.GetStats().liveSlabSegments, 0u);

        pool.Drain();
        void* fresh = pool.Allocate(kStackSize);
        ASSERT_NE(fresh, nullptr);
        EXPECT_TRUE(pool.IsSlabBacked(fresh));
        EXPECT_EQ(pool.GetStats().activeSlabs, 1u);
        pool.Free(fresh, kStackSize);
    }

    // 3. Multi-slab 256 KiB burst: 80 concurrent 256 KiB stacks span 5 slabs (32 slab segments,
    //    7 per 2 MiB slab) plus 48 heap overflow segments; post-burst eviction drops active
    //    slabs back to <= 3 (the 16 retained segments).
    //
    {
        coop::StackPool pool({.guardPages = false, .useHugepageSlabs = true});
        constexpr size_t kLargeSlabSize = 262144;
        std::vector<void*> burst(80, nullptr);
        for (void*& p : burst)
        {
            p = pool.Allocate(kLargeSlabSize);
            ASSERT_NE(p, nullptr);
        }
        EXPECT_EQ(pool.GetStats().activeSlabs, 5u);
        EXPECT_EQ(pool.GetStats().liveSlabSegments, 32u);

        for (size_t i = burst.size(); i-- > 0;)
        {
            pool.Free(burst[i], kLargeSlabSize);
        }
        EXPECT_EQ(pool.GetStats().cached, 16u);
        EXPECT_LE(pool.GetStats().activeSlabs, 3u);
        EXPECT_EQ(pool.GetStats().liveSlabSegments, 16u);

        pool.Drain();
        EXPECT_EQ(pool.GetStats().activeSlabs, 0u);
        EXPECT_EQ(pool.GetStats().liveSlabSegments, 0u);
    }
}

TEST(StackPoolArenaTest, MidFlightDrainPreservesCheckedOutSlabSegments)
{
    coop::StackPool pool({.guardPages = false, .useHugepageSlabs = true});

    void* checkedOut = pool.Allocate(16384);
    void* cached = pool.Allocate(16384);
    ASSERT_NE(checkedOut, nullptr);
    ASSERT_NE(cached, nullptr);
    ASSERT_EQ(pool.FindSlabBase(checkedOut), pool.FindSlabBase(cached));

    std::memset(checkedOut, 0x3C, sizeof(coop::Context) + 16384);

    pool.Free(cached, 16384);
    EXPECT_EQ(pool.GetStats().cached, 1u);
    EXPECT_EQ(pool.GetStats().liveSlabSegments, 2u);

    // Draining cached entries must keep the 2 MiB slab mapped while checkedOut is still live.
    //
    pool.Drain();
    EXPECT_EQ(pool.GetStats().cached, 0u);
    EXPECT_EQ(pool.GetStats().activeSlabs, 1u);
    EXPECT_EQ(pool.GetStats().liveSlabSegments, 1u);
    EXPECT_EQ(static_cast<uint8_t const*>(checkedOut)[0], 0x3Cu);
    EXPECT_EQ(static_cast<uint8_t const*>(checkedOut)[sizeof(coop::Context) + 16383], 0x3Cu);

    pool.Free(checkedOut, 16384);
    pool.Drain();
    EXPECT_EQ(pool.GetStats().activeSlabs, 0u);
    EXPECT_EQ(pool.GetStats().liveSlabSegments, 0u);
}

TEST(StackPoolArenaTest, ThresholdAndFullGuardPageConfiguration)
{
    // Threshold mode: small hot stacks stay on 2 MiB hugepage slabs while stacks >= 256 KiB
    // receive PROT_NONE guard pages (even with guardPages = false, matching release opt-in).
    //
    coop::StackPool thresholdPool({
        .guardPages = false,
        .guardPageMinStackSize = 262144,
        .useHugepageSlabs = true,
    });

    EXPECT_FALSE(thresholdPool.UsesGuardPages(16384));
    EXPECT_FALSE(thresholdPool.UsesGuardPages(131072));
    EXPECT_TRUE(thresholdPool.UsesGuardPages(262144));
    EXPECT_TRUE(thresholdPool.UsesGuardPages(524288));

    void* small = thresholdPool.Allocate(16384);
    void* large = thresholdPool.Allocate(262144);
    ASSERT_NE(small, nullptr);
    ASSERT_NE(large, nullptr);
    EXPECT_TRUE(thresholdPool.IsSlabBacked(small));
    EXPECT_FALSE(thresholdPool.IsSlabBacked(large));
    EXPECT_EQ(reinterpret_cast<uintptr_t>(large) % alignof(coop::Context), 0u);

    size_t const largeUsable = sizeof(coop::Context) + 262144;
    std::memset(large, 0x11, largeUsable);

    thresholdPool.Free(small, 16384);
    thresholdPool.Free(large, 262144);

    // Also verify guardPages = true + guardPageMinStackSize = 262144 behaves identically.
    //
    coop::StackPool explicitThresholdPool({
        .guardPages = true,
        .guardPageMinStackSize = 262144,
    });
    EXPECT_FALSE(explicitThresholdPool.UsesGuardPages(131072));
    EXPECT_TRUE(explicitThresholdPool.UsesGuardPages(262144));
}

#if !COOP_HAVE_ASAN
TEST(StackPoolGuardDeathTest, ReleaseOptInGuardPagesTrapOutOfBoundsAccess)
{
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";

    // Lower guard page trap with full guardPages = true.
    //
    EXPECT_DEATH(
        {
            coop::StackPool pool({.guardPages = true});
            auto* ptr = static_cast<uint8_t*>(pool.Allocate(16384));
            if (!ptr) _exit(2);
            *reinterpret_cast<uint8_t volatile*>(ptr - 1) = 0xFF;
            _exit(0);
        },
        "");

    // Upper guard page trap with threshold guardPageMinStackSize = 262144 (guardPages = false).
    //
    EXPECT_DEATH(
        {
            size_t const pageSize = static_cast<size_t>(sysconf(_SC_PAGESIZE));
            coop::StackPool pool({.guardPages = false, .guardPageMinStackSize = 262144});
            auto* ptr = static_cast<uint8_t*>(pool.Allocate(262144));
            if (!ptr) _exit(2);
            size_t const usable = sizeof(coop::Context) + 262144;
            size_t const usableAligned = (usable + pageSize - 1) & ~(pageSize - 1);
            *reinterpret_cast<uint8_t volatile*>(ptr + usableAligned) = 0xFF;
            _exit(0);
        },
        "");
}
#endif

TEST(StackPoolArenaTest, CustomRetentionShiftAndByteBudgets)
{
    // 1. retentionShift = 2 quadruples caps (32 -> 128 for 16 KiB, 16 -> 64 for 256 KiB),
    //    exercising dynamic power-of-two ring allocation and wraparound.
    //
    {
        coop::StackPool pool({.guardPages = false, .retentionShift = 2});
        EXPECT_EQ(pool.GetBucketCap(16384), 128u);
        EXPECT_EQ(pool.GetBucketCap(262144), 64u);
        EXPECT_EQ(pool.GetBucketCap(1048576), 16u);

        std::vector<void*> blocks(140, nullptr);
        for (void*& p : blocks)
        {
            p = pool.Allocate(16384);
            ASSERT_NE(p, nullptr);
        }
        for (void* p : blocks)
        {
            pool.Free(p, 16384);
        }
        EXPECT_EQ(pool.GetStats().cached, 128u);

        // Pop all 128 survivors and verify strict LIFO order after 12 wraparound evictions.
        //
        std::vector<void*> survivors(128, nullptr);
        for (size_t i = 0; i < 128; i++)
        {
            survivors[i] = pool.Allocate(16384);
            EXPECT_EQ(survivors[i], blocks[139 - i]);
        }
        for (void* p : survivors)
        {
            pool.Free(p, 16384);
        }
    }

    // 2. Explicit maxRetainedBytesPerBucket = 16 MiB scales 256 KiB bucket cap to 64 without
    //    requiring retentionShift.
    //
    {
        coop::StackPool pool({
            .guardPages = false,
            .maxRetainedBytesPerBucket = 16 * 1024 * 1024,
        });
        EXPECT_EQ(pool.GetBucketCap(262144), 64u);
        EXPECT_EQ(pool.GetBucketCap(524288), 32u);
        EXPECT_EQ(pool.GetBucketCap(1048576), 16u);
    }

    // 3. Tight maxRetainedBytesPerBucket = 512 KiB disables idle retention for 1 MiB stacks
    //    (cap == 0) while keeping smaller buckets bounded to 512 KiB.
    //
    {
        coop::StackPool pool({
            .guardPages = false,
            .maxRetainedBytesPerBucket = 512 * 1024,
        });
        EXPECT_EQ(pool.GetBucketCap(16384), 32u);
        EXPECT_EQ(pool.GetBucketCap(65536), 8u);
        EXPECT_EQ(pool.GetBucketCap(262144), 2u);
        EXPECT_EQ(pool.GetBucketCap(524288), 1u);
        EXPECT_EQ(pool.GetBucketCap(1048576), 0u);

        void* oneMeg = pool.Allocate(1048576);
        ASSERT_NE(oneMeg, nullptr);
        pool.Free(oneMeg, 1048576);
        EXPECT_EQ(pool.GetStats().cached, 0u);
    }
}

TEST(StackPoolArenaTest, FailNextAllocationForTestingInjectsSingleFailure)
{
    coop::StackPool pool({.guardPages = false, .useHugepageSlabs = true});
    pool.FailNextAllocationForTesting();

    errno = 0;
    EXPECT_EQ(pool.Allocate(16384), nullptr);
    EXPECT_EQ(errno, ENOMEM);

    void* next = pool.Allocate(16384);
    ASSERT_NE(next, nullptr);
    EXPECT_TRUE(pool.IsSlabBacked(next));
    pool.Free(next, 16384);
}

TEST(StackPoolArenaTest, CooperatorConfigurationPlumbsStackPoolSettings)
{
    coop::CooperatorConfiguration cfg = coop::s_defaultCooperatorConfiguration;
    cfg.stackPool.guardPages = false;
    cfg.stackPool.guardPageMinStackSize = 262144;
    cfg.stackPool.retentionShift = 1;

    coop::Cooperator cooperator(cfg);
    coop::Thread thread(&cooperator);

    bool ok = cooperator.SubmitSync([](coop::Context* ctx)
    {
        auto* co = ctx->GetCooperator();
        coop::Context* smallFirst = nullptr;
        coop::Context* smallSecond = nullptr;
        ASSERT_TRUE(co->Spawn({.priority = 0, .stackSize = 16384},
                              [&](coop::Context* child) { smallFirst = child; }));
        ASSERT_TRUE(co->Spawn({.priority = 0, .stackSize = 16384},
                              [&](coop::Context* child) { smallSecond = child; }));
        EXPECT_NE(smallFirst, nullptr);
        EXPECT_EQ(smallFirst, smallSecond);

        coop::Context* guardedFirst = nullptr;
        coop::Context* guardedSecond = nullptr;
        ASSERT_TRUE(co->Spawn({.priority = 0, .stackSize = 262144},
                              [&](coop::Context* child) { guardedFirst = child; }));
        ASSERT_TRUE(co->Spawn({.priority = 0, .stackSize = 262144},
                              [&](coop::Context* child) { guardedSecond = child; }));
        EXPECT_NE(guardedFirst, nullptr);
        EXPECT_EQ(guardedFirst, guardedSecond);
    });
    EXPECT_TRUE(ok);
    cooperator.Shutdown();
}

TEST(StackPoolArenaTest, HugepageSlabsAreOptInByDefaultAndViaCooperatorConfig)
{
    EXPECT_FALSE(coop::s_defaultCooperatorConfiguration.useHugepageSlabs);
    EXPECT_FALSE(coop::s_defaultCooperatorConfiguration.stackPool.useHugepageSlabs);

    // Default unguarded StackPool allocates heap segments without mapping 2 MiB hugepage slabs.
    //
    {
        coop::StackPool defaultPool({.guardPages = false});
        void* seg = defaultPool.Allocate(16384);
        ASSERT_NE(seg, nullptr);
        EXPECT_FALSE(defaultPool.IsSlabBacked(seg));
        EXPECT_EQ(defaultPool.GetStats().activeSlabs, 0u);
        defaultPool.Free(seg, 16384);
    }

    // Top-level CooperatorConfiguration::useHugepageSlabs forwards into EffectiveStackPoolConfig.
    //
    coop::CooperatorConfiguration cfg = coop::s_defaultCooperatorConfiguration;
    cfg.stackPool.guardPages = false;
    cfg.useHugepageSlabs = true;
    EXPECT_TRUE(coop::detail::EffectiveStackPoolConfig(cfg).useHugepageSlabs);
}

TEST(StackPoolArenaTest, MicroConfigurationSpawnsAndPools4KiBMicrostacks)
{
    EXPECT_EQ(coop::s_microConfiguration.stackSize, static_cast<size_t>(COOP_MICRO_STACK_SIZE));
    size_t const expectedSegmentSize =
        coop::StackPool::RoundUpStackSize(coop::s_microConfiguration.stackSize);
    EXPECT_EQ(coop::StackPool::RoundUpStackSize(0), 4096u);
    EXPECT_EQ(coop::StackPool::RoundUpStackSize(1), 4096u);
    EXPECT_EQ(coop::StackPool::RoundUpStackSize(4096), 4096u);
    EXPECT_EQ(coop::StackPool::RoundUpStackSize(4097), 8192u);
    EXPECT_EQ(coop::StackPool::RoundUpStackSize(16384), 16384u);
    EXPECT_EQ(coop::StackPool::RoundUpStackSize(1048576), 1048576u);
    EXPECT_EQ(coop::StackPool::RoundUpStackSize(1048577), 1048704u);

    // Defensive normalization on raw pool calls (0, non-power-of-two, and unaligned oversize).
    //
    {
        coop::StackPool pool({.guardPages = false});
        void* pZero = pool.Allocate(0);
        ASSERT_NE(pZero, nullptr);
        pool.Free(pZero, 0);
        EXPECT_EQ(pool.Allocate(4096), pZero);
        pool.Free(pZero, 4096);

        void* pOdd = pool.Allocate(8193);
        ASSERT_NE(pOdd, nullptr);
        pool.Free(pOdd, 8193);
        EXPECT_EQ(pool.Allocate(16384), pOdd);
        pool.Free(pOdd, 16384);

        void* pOver = pool.Allocate(1048577);
        ASSERT_NE(pOver, nullptr);
        pool.Free(pOver, 1048577);
    }

    coop::Cooperator cooperator;
    coop::Thread thread(&cooperator);

    bool ok = cooperator.SubmitSync([expectedSegmentSize](coop::Context* ctx)
    {
        auto* co = ctx->GetCooperator();
        coop::Context* first = nullptr;
        coop::Context* second = nullptr;
        uint64_t sum = 0;

        // Oversized capture that would encroach on ContextInit's top-of-segment bootstrap area
        // must be cleanly refused before construction.
        //
        struct TooLargeFor4KiB
        {
            uint8_t payload[4000]{};
            void operator()(coop::Context*) const {}
        };
        EXPECT_FALSE(co->Spawn({.priority = 0, .stackSize = 4096}, TooLargeFor4KiB{}));

        ASSERT_TRUE(co->Spawn(coop::s_microConfiguration, [&](coop::Context* child)
        {
            first = child;
            EXPECT_EQ(child->m_segment.Size(), expectedSegmentSize);
            child->Yield(true);
            sum += 17;
        }));
        ctx->JoinChildren();

        ASSERT_TRUE(co->Spawn(coop::s_microConfiguration, [&](coop::Context* child)
        {
            second = child;
            EXPECT_EQ(child->m_segment.Size(), expectedSegmentSize);
            child->Yield(true);
            sum += 25;
        }));
        ctx->JoinChildren();

        EXPECT_NE(first, nullptr);
        EXPECT_EQ(first, second);
        EXPECT_EQ(sum, 42u);
    });
    EXPECT_TRUE(ok);
    cooperator.Shutdown();
}

namespace
{
// Record every outstanding block so growth, eviction and destruction must agree
// on the owner, byte count and alignment. Only one thread accesses this at a time.
//
struct StackStorage
{
    struct Block
    {
        void* ptr;
        size_t size;
        size_t alignment;
    };
    Block blocks[64]{};
    unsigned live = 0;
    unsigned refusals = 0;
    bool refuse = false;

    coop::StorageAllocator allocator{
        this,
        [](void* state, size_t size, size_t alignment) noexcept -> void*
        {
            auto& owner = *static_cast<StackStorage*>(state);
            if (owner.refuse)
            {
                ++owner.refusals;
                return nullptr;
            }
            void* ptr = nullptr;
            if (owner.live == 64 || posix_memalign(&ptr, alignment, size))
                return nullptr;
            owner.blocks[owner.live++] = {ptr, size, alignment};
            return ptr;
        },
        [](void* state, void* ptr, size_t size, size_t alignment) noexcept
        {
            auto& owner = *static_cast<StackStorage*>(state);
            for (unsigned i = 0; i < owner.live; ++i)
            {
                if (owner.blocks[i].ptr != ptr) continue;
                EXPECT_EQ(size, owner.blocks[i].size);
                EXPECT_EQ(alignment, owner.blocks[i].alignment);
                // Guarded allocations must be writable again at both ends.
                static_cast<volatile char*>(ptr)[0] = 0;
                static_cast<volatile char*>(ptr)[size - 1] = 0;
                owner.blocks[i] = owner.blocks[--owner.live];
                std::free(ptr);
                return;
            }
            ADD_FAILURE() << "unowned stack pool block";
        }};
};
} // namespace

TEST(StackPoolArenaTest, StorageOwnerCoversSlabGrowthRingsAndSpill)
{
    StackStorage owner;
    {
        coop::StackPool pool({.guardPages = false, .retentionShift = 2,
                              .useHugepageSlabs = true, .storage = &owner.allocator});
        unsigned const rings = owner.live;
        ASSERT_GT(rings, 0u);
        constexpr size_t size = coop::StackPool::MAX_SLAB_STACK_SIZE;
        constexpr size_t perSlab = coop::StackPool::SLAB_SIZE / (size + sizeof(coop::Context));
        void* stacks[129];
        ASSERT_EQ(pool.GetBucketCap(size), 64u);
        for (size_t i = 0; i < 129; ++i)
        {
            if (i == 8 * perSlab || i == 16 * perSlab)
            {
                // Refuse descriptor growth. No spill, no loss of the prior table.
                owner.refuse = true;
                unsigned allocations;
                void* ptr;
                {
                    test::ScopedAllocationProbe probe(0);
                    ptr = pool.Allocate(size);
                    allocations = probe.Count();
                }
                EXPECT_EQ(ptr, nullptr);
                EXPECT_EQ(allocations, 0u);
                EXPECT_EQ(pool.GetStats().liveSlabSegments, i);
                owner.refuse = false;
            }
            stacks[i] = pool.Allocate(size);
            ASSERT_NE(stacks[i], nullptr);
            EXPECT_EQ(pool.IsSlabBacked(stacks[i]), i < 128);
        }
        EXPECT_EQ(owner.refusals, 2u);
        EXPECT_EQ(owner.live, rings + pool.GetStats().activeSlabs + 2); // table and spill
        for (auto* ptr : stacks)
            pool.Free(ptr, size);
        pool.Drain();
        EXPECT_EQ(owner.live, rings + 1); // retained table
    }
    EXPECT_EQ(owner.live, 0u);
}

TEST(StackPoolArenaTest, StorageOwnerCoversGuardedAndUnpooledBlocks)
{
    StackStorage owner;
    coop::StackPool pool({.guardPages = false, .guardPageMinStackSize = 65536,
                          .storage = &owner.allocator});
    for (size_t size : {16384u, 65536u, 2097152u})
    {
        auto* ptr = pool.Allocate(size);
        ASSERT_NE(ptr, nullptr);
        EXPECT_EQ(owner.live, 1u);
        pool.Free(ptr, size);
        pool.Drain();
        EXPECT_EQ(owner.live, 0u);
    }
}

TEST(StackPoolArenaTest, StorageRefusalReachesSynchronousCaller)
{
    StackStorage owner;
    {
        auto config = coop::s_defaultCooperatorConfiguration;
        config.stackPool.guardPages = false;
        config.stackPool.storage = &owner.allocator;
        coop::Cooperator target(config);
        coop::Thread thread(&target);
        EXPECT_TRUE(target.SubmitSync([&](coop::Context*) { owner.refuse = true; }));
        auto large = coop::s_defaultConfiguration;
        large.stackSize = 2 * coop::StackPool::MAX_POOLED_STACK;
        EXPECT_FALSE(target.SubmitSync([](coop::Context*) { FAIL(); }, large));
        EXPECT_TRUE(target.SubmitSync([](coop::Context*) {})); // cached stack
        target.Shutdown();
    }
    EXPECT_EQ(owner.refusals, 1u);
    EXPECT_EQ(owner.live, 0u);
}
