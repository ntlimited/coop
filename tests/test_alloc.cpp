#include <cstring>
#include <vector>

#include <gtest/gtest.h>

#include "coop/alloc.h"
#include "coop/context.h"
#include "coop/cooperator.h"
#include "coop/self.h"
#include "coop/stack_pool.h"
#include "test_helpers.h"

namespace
{

// Simple type for testing construction/destruction.
//
struct Widget
{
    int value;
    bool* destroyed;

    Widget(int v, bool* d) : value(v), destroyed(d) {}
    ~Widget() { if (destroyed) *destroyed = true; }
};

// Interface + concrete pair for testing From<Concrete>().
//
struct IShape
{
    virtual ~IShape() = default;
    virtual int Area() = 0;
};

struct Rect : IShape
{
    int w, h;
    bool* destroyed;

    Rect(int w, int h, bool* d) : w(w), h(h), destroyed(d) {}
    ~Rect() override { if (destroyed) *destroyed = true; }
    int Area() override { return w * h; }
};

struct Circle : IShape
{
    int r;
    Circle(int r) : r(r) {}
    int Area() override { return r * r * 3; }
};

// Type with trailing flexible array pattern.
//
struct FlexBuf
{
    size_t len;
    char data[0];
};

} // end anon namespace

TEST(AllocTest, BasicConstruction)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        bool destroyed = false;
        {
            auto w = ctx->Allocate<Widget>(0, 42, &destroyed);
            EXPECT_EQ(w->value, 42);
            EXPECT_FALSE(destroyed);
        }
        EXPECT_TRUE(destroyed);
    });
}

TEST(AllocTest, TrailingBytes)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        auto fb = ctx->Allocate<FlexBuf>(128);
        fb->len = 128;
        memset(fb->data, 0xAB, 128);

        // Verify trailing bytes are accessible and distinct from the struct.
        //
        EXPECT_EQ(static_cast<unsigned char>(fb->data[0]), 0xAB);
        EXPECT_EQ(static_cast<unsigned char>(fb->data[127]), 0xAB);
    });
}

TEST(AllocTest, LIFOOrdering)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        bool d1 = false, d2 = false, d3 = false;
        {
            auto a = ctx->Allocate<Widget>(0, 1, &d1);
            {
                auto b = ctx->Allocate<Widget>(0, 2, &d2);
                {
                    auto c = ctx->Allocate<Widget>(0, 3, &d3);
                    EXPECT_EQ(c->value, 3);
                }
                EXPECT_TRUE(d3);
                EXPECT_FALSE(d2);
                EXPECT_FALSE(d1);
            }
            EXPECT_TRUE(d2);
            EXPECT_FALSE(d1);
        }
        EXPECT_TRUE(d1);
    });
}

TEST(AllocTest, InterfaceFrom)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        bool destroyed = false;
        {
            auto shape = coop::Alloc<IShape>::From<Rect>(ctx, 0, 3, 4, &destroyed);
            EXPECT_EQ(shape->Area(), 12);
            EXPECT_FALSE(destroyed);
        }
        // Virtual destructor dispatches to Rect::~Rect.
        //
        EXPECT_TRUE(destroyed);
    });
}

TEST(AllocTest, InterfaceFromDifferentConcretes)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        bool destroyed = false;
        {
            auto rect = coop::Alloc<IShape>::From<Rect>(ctx, 0, 5, 6, &destroyed);
            auto circle = coop::Alloc<IShape>::From<Circle>(ctx, 0, 10);
            EXPECT_EQ(rect->Area(), 30);
            EXPECT_EQ(circle->Area(), 300);
        }
        EXPECT_TRUE(destroyed);
    });
}

TEST(AllocTest, AllocBuffer)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        auto buf = ctx->AllocateBuffer(256);
        EXPECT_EQ(buf.size(), 256u);
        memset(buf.data(), 0xCC, 256);
        EXPECT_EQ(static_cast<unsigned char>(buf[0]), 0xCC);
        EXPECT_EQ(static_cast<unsigned char>(buf[255]), 0xCC);
    });
}

TEST(AllocTest, FreeFunctions)
{
    test::RunInCooperator([](coop::Context*)
    {
        bool destroyed = false;
        {
            auto w = coop::Allocate<Widget>(0, 99, &destroyed);
            EXPECT_EQ(w->value, 99);
        }
        EXPECT_TRUE(destroyed);

        auto buf = coop::AllocateBuffer(64);
        EXPECT_EQ(buf.size(), 64u);
    });
}

TEST(AllocTest, DefaultNull)
{
    coop::Alloc<Widget> empty;
    EXPECT_EQ(empty.get(), nullptr);
    // Destructor should be safe on null.
    //
}

TEST(AllocTest, AllocBufferDefaultNull)
{
    coop::AllocBuffer empty;
    EXPECT_EQ(empty.data(), nullptr);
    EXPECT_EQ(empty.size(), 0u);
}

TEST(AllocTest, HeapDoesNotOverlapStack)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        // Allocate several objects and verify they don't overlap each other.
        // Each allocation should be at a higher address than the previous.
        //
        auto a = ctx->Allocate<Widget>(0, 1, nullptr);
        auto b = ctx->Allocate<Widget>(0, 2, nullptr);
        auto c = ctx->Allocate<Widget>(0, 3, nullptr);

        uintptr_t pa = reinterpret_cast<uintptr_t>(a.get());
        uintptr_t pb = reinterpret_cast<uintptr_t>(b.get());
        uintptr_t pc = reinterpret_cast<uintptr_t>(c.get());

        EXPECT_LT(pa, pb);
        EXPECT_LT(pb, pc);

        // All should be within the segment.
        //
        uintptr_t bottom = reinterpret_cast<uintptr_t>(ctx->m_segment.Bottom());
        uintptr_t top = reinterpret_cast<uintptr_t>(ctx->m_segment.Top());
        EXPECT_GE(pa, bottom);
        EXPECT_LT(pc + sizeof(Widget), top);
    });
}

TEST(StackPoolTest, RoundUpCovers4KBThrough1MB)
{
    EXPECT_EQ(coop::StackPool::RoundUpStackSize(0), 4096u);
    EXPECT_EQ(coop::StackPool::RoundUpStackSize(1), 4096u);
    EXPECT_EQ(coop::StackPool::RoundUpStackSize(4096), 4096u);
    EXPECT_EQ(coop::StackPool::RoundUpStackSize(4097), 8192u);
    EXPECT_EQ(coop::StackPool::RoundUpStackSize(131072), 131072u);
    EXPECT_EQ(coop::StackPool::RoundUpStackSize(131073), 262144u);
    EXPECT_EQ(coop::StackPool::RoundUpStackSize(262144), 262144u);
    EXPECT_EQ(coop::StackPool::RoundUpStackSize(262145), 524288u);
    EXPECT_EQ(coop::StackPool::RoundUpStackSize(524288), 524288u);
    EXPECT_EQ(coop::StackPool::RoundUpStackSize(524289), 1048576u);
    EXPECT_EQ(coop::StackPool::RoundUpStackSize(1048576), 1048576u);

    // Sizes above 1MB bypass pooling and are returned unchanged.
    //
    EXPECT_EQ(coop::StackPool::RoundUpStackSize(2097152), 2097152u);
}

TEST(StackPoolTest, TieredBucketsHitAndEnforceCaps)
{
    struct TierCase
    {
        size_t size;
        size_t cap;
    };

    constexpr TierCase kTiers[] = {
        {4096, 32},
        {131072, 32},
        {262144, 16},
        {524288, 8},
        {1048576, 4},
    };

    for (auto const& tier : kTiers)
    {
        coop::StackPool pool;
        size_t const allocCount = tier.cap + 4;
        std::vector<void*> blocks(allocCount, nullptr);

        for (size_t i = 0; i < allocCount; i++)
        {
            blocks[i] = pool.Allocate(tier.size);
            ASSERT_NE(blocks[i], nullptr);
        }

        auto stats = pool.GetStats();
        EXPECT_EQ(stats.misses, allocCount);
        EXPECT_EQ(stats.hits, 0u);
        EXPECT_EQ(stats.cached, 0u);

        for (void* block : blocks)
        {
            pool.Free(block, tier.size);
        }

        stats = pool.GetStats();
        EXPECT_EQ(stats.cached, tier.cap);
        EXPECT_EQ(stats.totalBytes, tier.cap * (sizeof(coop::Context) + tier.size));

        // Re-allocating tier.cap segments must be 100% pool hits; the next one must miss.
        //
        std::vector<void*> reused(tier.cap, nullptr);
        for (size_t i = 0; i < tier.cap; i++)
        {
            reused[i] = pool.Allocate(tier.size);
            ASSERT_NE(reused[i], nullptr);
        }

        stats = pool.GetStats();
        EXPECT_EQ(stats.hits, tier.cap);
        EXPECT_EQ(stats.misses, allocCount);
        EXPECT_EQ(stats.cached, 0u);
        EXPECT_EQ(stats.totalBytes, 0u);

        void* miss = pool.Allocate(tier.size);
        ASSERT_NE(miss, nullptr);
        EXPECT_EQ(pool.GetStats().misses, allocCount + 1);

        pool.Free(miss, tier.size);
        for (void* block : reused)
        {
            pool.Free(block, tier.size);
        }
        pool.Drain();
        EXPECT_EQ(pool.GetStats().cached, 0u);
        EXPECT_EQ(pool.GetStats().totalBytes, 0u);
    }
}

TEST(StackPoolTest, Above1MBBypassesPool)
{
    constexpr size_t kBypassSize = 2 * 1024 * 1024;
    coop::StackPool pool;

    void* first = pool.Allocate(kBypassSize);
    ASSERT_NE(first, nullptr);
    pool.Free(first, kBypassSize);

    auto stats = pool.GetStats();
    EXPECT_EQ(stats.cached, 0u);
    EXPECT_EQ(stats.totalBytes, 0u);
    EXPECT_EQ(stats.hits, 0u);
    EXPECT_EQ(stats.misses, 1u);

    void* second = pool.Allocate(kBypassSize);
    ASSERT_NE(second, nullptr);
    stats = pool.GetStats();
    EXPECT_EQ(stats.hits, 0u);
    EXPECT_EQ(stats.misses, 2u);
    pool.Free(second, kBypassSize);
}

TEST(StackPoolTest, LifoReuseAndFifoOldestEvictionAcrossWraparound)
{
    struct RingCase
    {
        size_t size;
        size_t cap;
    };

    // Exercise a full-width 32-slot bucket, a mid-tier 16-slot consumer bucket (256KB),
    // and the narrowest 4-slot bucket (1MB) across >32 evictions so head wraps past RING_MASK.
    //
    constexpr RingCase kCases[] = {
        {4096, 32},
        {262144, 16},
        {1048576, 4},
    };

    for (auto const& tc : kCases)
    {
        coop::StackPool pool;
        constexpr size_t kOverflows = 36;
        size_t const total = tc.cap + kOverflows;

        // Hold all segments live simultaneously so every pointer is distinct before any Free.
        //
        std::vector<void*> blocks(total, nullptr);
        for (size_t i = 0; i < total; i++)
        {
            blocks[i] = pool.Allocate(tc.size);
            ASSERT_NE(blocks[i], nullptr);
        }

        // Fill the bucket to exact capacity first and verify non-overflowing LIFO pop/push.
        //
        for (size_t i = 0; i < tc.cap; i++)
        {
            pool.Free(blocks[i], tc.size);
        }
        EXPECT_EQ(pool.GetStats().cached, tc.cap);

        void* newest = pool.Allocate(tc.size);
        void* secondNewest = pool.Allocate(tc.size);
        EXPECT_EQ(newest, blocks[tc.cap - 1]);
        EXPECT_EQ(secondNewest, blocks[tc.cap - 2]);

        // Restore the two popped entries in original chronological order, then push kOverflows
        // additional entries to wrap the ring head past 32 slots while evicting the oldest FIFO.
        //
        pool.Free(secondNewest, tc.size);
        pool.Free(newest, tc.size);

        for (size_t i = tc.cap; i < total; i++)
        {
            pool.Free(blocks[i], tc.size);
            EXPECT_EQ(pool.GetStats().cached, tc.cap);
        }

        // blocks[0 .. kOverflows - 1] were evicted in FIFO order; blocks[kOverflows .. total - 1]
        // must remain in the ring and pop in exact reverse (LIFO) order.
        //
        size_t const hitsBefore = pool.GetStats().hits;
        size_t const missesBefore = pool.GetStats().misses;
        std::vector<void*> survivors(tc.cap, nullptr);
        for (size_t i = 0; i < tc.cap; i++)
        {
            survivors[i] = pool.Allocate(tc.size);
            EXPECT_EQ(survivors[i], blocks[total - 1 - i]);
        }

        EXPECT_EQ(pool.GetStats().hits, hitsBefore + tc.cap);
        EXPECT_EQ(pool.GetStats().misses, missesBefore);
        EXPECT_EQ(pool.GetStats().cached, 0u);

        for (void* block : survivors)
        {
            pool.Free(block, tc.size);
        }
        pool.Drain();
    }
}

TEST(StackPoolTest, CooperatorSpawnsReuseLargeConsumerStacks)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        auto* co = ctx->GetCooperator();
        for (size_t stackSize : {size_t(262144), size_t(524288), size_t(1048576)})
        {
            coop::SpawnConfiguration cfg = {.priority = 0, .stackSize = stackSize};
            coop::Context* first = nullptr;
            coop::Context* second = nullptr;

            ASSERT_TRUE(co->Spawn(cfg, [&](coop::Context* child)
            {
                EXPECT_EQ(child->m_segment.Size(), stackSize);
                first = child;
            }));
            ASSERT_TRUE(co->Spawn(cfg, [&](coop::Context* child)
            {
                EXPECT_EQ(child->m_segment.Size(), stackSize);
                second = child;
            }));

            EXPECT_NE(first, nullptr);
            EXPECT_EQ(first, second);
        }
    });
}
