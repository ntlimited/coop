#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <pthread.h>
#include <semaphore>
#include <span>
#include <stdexcept>
#include <string>
#include <sys/syscall.h>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <vector>

#include <gtest/gtest.h>

#include "coop/context.h"
#include "coop/cooperator.h"
#include "coop/countdown_latch.h"
#include "coop/group.h"
#include "coop/io/descriptor.h"
#include "coop/io/read.h"
#include "coop/io/write.h"
#include "coop/perf/counters.h"
#include "coop/self.h"
#include "coop/thread.h"
#include "coop/time/sleep.h"
#include "coop/work/ask.h"
#include "coop/work/blocking_pool.h"
#include "coop/work/grid.h"
#include "test_helpers.h"

void CoopTestBeginAllocationProbe(size_t index, pid_t tid);
unsigned CoopTestReadAllocationProbe(size_t index);
void CoopTestEndAllocationProbe(size_t index);

namespace
{

using Clock = std::chrono::steady_clock;

struct CrossThreadAllocationProbe
{
    size_t m_index;

    explicit CrossThreadAllocationProbe(
        size_t index,
        pid_t tid = static_cast<pid_t>(syscall(SYS_gettid)))
    : m_index(index)
    {
        CoopTestBeginAllocationProbe(m_index, tid);
    }

    ~CrossThreadAllocationProbe()
    {
        CoopTestEndAllocationProbe(m_index);
    }

    CrossThreadAllocationProbe(CrossThreadAllocationProbe const&) = delete;
    CrossThreadAllocationProbe& operator=(CrossThreadAllocationProbe const&) = delete;

    unsigned Count() const
    {
        return CoopTestReadAllocationProbe(m_index);
    }
};

// Move-only, non-default-constructible payload with live/destroyed tracking and magic sentinel.
//
struct TrackedPayload
{
    static constexpr uint64_t kAliveMagic = 0x41534B5F4C495645ULL;
    static constexpr uint64_t kDeadMagic  = 0x41534B5F44454144ULL;

    uint64_t           m_magic{kAliveMagic};
    int64_t            m_value;
    std::atomic<int>*  m_live;
    std::atomic<int>*  m_destroyed;

    TrackedPayload() = delete;

    TrackedPayload(int64_t v, std::atomic<int>* live, std::atomic<int>* destroyed) noexcept
    : m_value(v)
    , m_live(live)
    , m_destroyed(destroyed)
    {
        if (m_live)
        {
            m_live->fetch_add(1, std::memory_order_relaxed);
        }
    }

    TrackedPayload(TrackedPayload&& other) noexcept
    : m_magic(other.m_magic)
    , m_value(other.m_value)
    , m_live(other.m_live)
    , m_destroyed(other.m_destroyed)
    {
        assert(other.m_magic == kAliveMagic);
        other.m_value = -1;
        other.m_live = nullptr;
        other.m_destroyed = nullptr;
    }

    TrackedPayload(TrackedPayload const&) = delete;
    TrackedPayload& operator=(TrackedPayload const&) = delete;
    TrackedPayload& operator=(TrackedPayload&&) = delete;

    ~TrackedPayload()
    {
        assert(m_magic == kAliveMagic);
        m_magic = kDeadMagic;
        if (m_destroyed)
        {
            m_destroyed->fetch_add(1, std::memory_order_relaxed);
        }
        if (m_live)
        {
            m_live->fetch_sub(1, std::memory_order_acq_rel);
        }
    }
};

inline void SpinBusyNs(uint64_t ns) noexcept
{
    if (ns == 0)
    {
        return;
    }
    auto const start = Clock::now();
    volatile uint64_t sink = 0;
    while (std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count() <
           static_cast<int64_t>(ns))
    {
        for (uint64_t i = 0; i < 64; ++i)
        {
            sink = sink + i;
        }
    }
    (void)sink;
}

struct GridCluster
{
    int m_size;
    coop::work::Grid m_grid;
    std::vector<std::unique_ptr<coop::Cooperator>> m_coops;
    std::vector<std::unique_ptr<coop::Thread>> m_threads;

    explicit GridCluster(
        int n,
        coop::time::Interval recheckMin = std::chrono::hours(1),
        coop::time::Interval recheckMax = std::chrono::hours(1))
    : m_size(n)
    , m_coops(static_cast<size_t>(n))
    , m_threads(static_cast<size_t>(n))
    {
        m_grid.Init(n, recheckMin, recheckMax);
        for (int i = 0; i < n; ++i)
        {
            m_coops[static_cast<size_t>(i)] = std::make_unique<coop::Cooperator>();
            m_threads[static_cast<size_t>(i)] =
                std::make_unique<coop::Thread>(m_coops[static_cast<size_t>(i)].get());
            m_grid.Join(m_coops[static_cast<size_t>(i)].get());
        }
        for (int i = 0; i < n; ++i)
        {
            bool const ok = m_coops[static_cast<size_t>(i)]->SubmitSync([](coop::Context*) {});
            assert(ok);
            (void)ok;
        }
    }

    ~GridCluster()
    {
        Shutdown();
    }

    void Shutdown()
    {
        for (auto& co : m_coops)
        {
            if (co)
            {
                co->Shutdown();
            }
        }
        m_threads.clear();
        m_coops.clear();
    }
};

} // end anonymous namespace

// ---------------------------------------------------------------------------
// coop::work::Ask & AskKill Tests
// ---------------------------------------------------------------------------

TEST(AskBlockingTest, AskExplicitAndImplicitGridMoveOnlyNonDefaultConstructibleAndExceptions)
{
    GridCluster cluster(3);
    std::atomic<int> live{0};
    std::atomic<int> destroyed{0};

    ASSERT_TRUE(cluster.m_coops[0]->SubmitSync([&](coop::Context* ctx)
    {
        // Explicit (ctx, grid, fn) with non-default-constructible move-only payload.
        //
        {
            TrackedPayload p = coop::work::Ask(ctx, cluster.m_grid, [&]
            {
#ifndef NDEBUG
                EXPECT_TRUE(coop::detail::InThunk());
#endif
                return TrackedPayload(4242, &live, &destroyed);
            });
            EXPECT_EQ(p.m_value, 4242);
            EXPECT_EQ(live.load(), 1);
        }
        EXPECT_EQ(live.load(), 0);
        EXPECT_EQ(destroyed.load(), 1);

        // Self() overload Ask(grid, fn) and void return.
        //
        int observed = 0;
        coop::work::Ask(cluster.m_grid, [&] { observed = 99; });
        EXPECT_EQ(observed, 99);

        int v = coop::work::Ask<int>(cluster.m_grid, [] { return 314; });
        EXPECT_EQ(v, 314);

        // Implicit-grid Self() overload Ask(fn).
        //
        int v2 = coop::work::Ask([] { return 2718; });
        EXPECT_EQ(v2, 2718);

        // Exception propagation across Grid stealer via std::exception_ptr.
        //
        EXPECT_THROW(
            coop::work::Ask(ctx, cluster.m_grid, []() -> TrackedPayload
            {
                throw std::domain_error("ask compute failure");
            }),
            std::domain_error);
    }));

    EXPECT_EQ(live.load(), 0);
}

TEST(AskBlockingTest, AskAndAskKillZeroHeapAllocationsAcrossParticipatingAndExternalCooperators)
{
    GridCluster compute(4);
    std::vector<pid_t> computeTids(4);
    for (size_t i = 0; i < 4; ++i)
    {
        computeTids[i] = static_cast<pid_t>(compute.m_coops[i]->Tid());
        ASSERT_GT(computeTids[i], 0);
    }

    // 1. Participating cooperator calling Ask and AskKill across the 4-cooperator Grid.
    //
    ASSERT_TRUE(compute.m_coops[0]->SubmitSync([&](coop::Context* ctx)
    {
        CrossThreadAllocationProbe p0(0, computeTids[0]);
        CrossThreadAllocationProbe p1(1, computeTids[1]);
        CrossThreadAllocationProbe p2(2, computeTids[2]);
        CrossThreadAllocationProbe p3(3, computeTids[3]);

        std::atomic<int> live{0};
        std::atomic<int> destroyed{0};
        for (int iter = 0; iter < 48; ++iter)
        {
            TrackedPayload p = coop::work::Ask(ctx, compute.m_grid, [&, iter]
            {
                return TrackedPayload(iter * 3 + 1, &live, &destroyed);
            });
            EXPECT_EQ(p.m_value, iter * 3 + 1);

            auto kr = coop::work::AskKill(ctx, compute.m_grid, [&, iter]
            {
                return TrackedPayload(iter * 5 + 2, &live, &destroyed);
            });
            ASSERT_TRUE(kr.Ok());
            EXPECT_EQ(kr->m_value, iter * 5 + 2);
        }

        int voidSide = 0;
        EXPECT_EQ(
            coop::work::AskKill(ctx, compute.m_grid, [&] { voidSide = 777; }),
            coop::work::AskStatus::Completed);
        EXPECT_EQ(voidSide, 777);

        EXPECT_EQ(p0.Count(), 0u);
        EXPECT_EQ(p1.Count(), 0u);
        EXPECT_EQ(p2.Count(), 0u);
        EXPECT_EQ(p3.Count(), 0u);
        EXPECT_EQ(live.load(), 0);
        EXPECT_EQ(destroyed.load(), 96);
    }));

    // 2. External non-member IO Cooperator offloading compute onto `compute.m_grid` with zero
    //    heap allocations and zero context spawns.
    //
    test::RunInCooperator([&](coop::Context* ioCtx)
    {
        EXPECT_EQ(ioCtx->GetCooperator()->GetGrid(), nullptr);

        std::array<uint64_t, 4> spawnsBefore{};
        for (size_t i = 0; i < 4; ++i)
        {
            spawnsBefore[i] =
                compute.m_coops[i]->GetPerfCounters().Get(coop::perf::Counter::ContextSpawn);
        }

        CrossThreadAllocationProbe callerProbe(0);
        CrossThreadAllocationProbe gp0(1, computeTids[0]);
        CrossThreadAllocationProbe gp1(2, computeTids[1]);
        CrossThreadAllocationProbe gp2(3, computeTids[2]);
        CrossThreadAllocationProbe gp3(4, computeTids[3]);

        std::array<std::atomic<int>, 4> ranOn{};
        for (auto& c : ranOn)
        {
            c.store(0, std::memory_order_relaxed);
        }

        for (int i = 0; i < 32; ++i)
        {
            int res = coop::work::Ask(ioCtx, compute.m_grid, [&, i]
            {
                coop::Cooperator* me = coop::GetCooperator();
                EXPECT_NE(me, ioCtx->GetCooperator());
                for (size_t m = 0; m < 4; ++m)
                {
                    if (compute.m_coops[m].get() == me)
                    {
                        ranOn[m].fetch_add(1, std::memory_order_relaxed);
                        break;
                    }
                }
                return i * 10;
            });
            EXPECT_EQ(res, i * 10);
        }

        EXPECT_EQ(callerProbe.Count(), 0u);
        EXPECT_EQ(gp0.Count(), 0u);
        EXPECT_EQ(gp1.Count(), 0u);
        EXPECT_EQ(gp2.Count(), 0u);
        EXPECT_EQ(gp3.Count(), 0u);
        int shardsUsed = 0;
        for (size_t i = 0; i < 4; ++i)
        {
            EXPECT_EQ(
                compute.m_coops[i]->GetPerfCounters().Get(coop::perf::Counter::ContextSpawn),
                spawnsBefore[i]);
            if (ranOn[i].load(std::memory_order_relaxed) > 0)
            {
                ++shardsUsed;
            }
        }
        EXPECT_GT(shardsUsed, 1);
    });
}

TEST(AskBlockingTest, AskKillPreKilledExpiredDeadlineAndExternalRefusal)
{
    GridCluster cluster(2);

    ASSERT_TRUE(cluster.m_coops[0]->SubmitSync([&](coop::Context* ctx)
    {
        bool invoked = false;

        // Pre-killed context before AskKill.
        //
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            child->KillSelf(coop::KillCause::Kill);
            auto st = coop::work::AskKill(child, cluster.m_grid, [&] { invoked = true; });
            EXPECT_EQ(st, coop::work::AskStatus::Cancelled);

            auto val = coop::work::AskKill(child, cluster.m_grid, [&]
            {
                invoked = true;
                return 123;
            });
            EXPECT_FALSE(val);
            EXPECT_TRUE(val.Cancelled());
            EXPECT_EQ(std::move(val).ToOptional(), std::nullopt);
        }));
        EXPECT_FALSE(invoked);

        // Expired deadline before AskKill.
        //
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            child->SetDeadline(1);
            auto val = coop::work::AskKill(child, cluster.m_grid, [&]
            {
                invoked = true;
                return 456;
            });
            EXPECT_FALSE(val);
            EXPECT_EQ(val.Status(), coop::work::AskStatus::Cancelled);
            EXPECT_EQ(child->WhyKilled(), coop::KillCause::Deadline);
        }));
        EXPECT_FALSE(invoked);
    }));

    // Shut down all Grid cooperators and verify an external caller receives AskStatus::Refused.
    //
    cluster.Shutdown();
    test::RunInCooperator([&](coop::Context* extCtx)
    {
        bool invoked = false;
        auto res = coop::work::AskKill(extCtx, cluster.m_grid, [&]
        {
            invoked = true;
            return 99;
        });
        EXPECT_FALSE(res);
        EXPECT_TRUE(res.Refused());
        EXPECT_EQ(res.Status(), coop::work::AskStatus::Refused);
        EXPECT_FALSE(invoked);
    });
}

TEST(AskBlockingTest, AskKillCancelsQueuedErgAndWaitsForInFlightStealerBeforeUnwindingStack)
{
    // 1. Queued cancellation: hold the single Grid stealer inside a blocker Erg, queue an AskKill
    //    behind it, kill the calling context while queued, verify the stack does NOT unwind until
    //    the stealer retires the slot, and verify the cancelled callable is NEVER invoked.
    //
    {
        GridCluster single(1);
        std::binary_semaphore stealerBusy(0);
        std::binary_semaphore releaseStealer(0);

        coop::Cooperator externalCaller;
        coop::Thread externalThread(&externalCaller);

        ASSERT_TRUE(single.m_coops[0]->Submit([&](coop::Context*)
        {
            coop::Shed([&]
            {
                stealerBusy.release();
                releaseStealer.acquire();
            });
        }));
        stealerBusy.acquire();

        ASSERT_TRUE(externalCaller.SubmitSync([&](coop::Context* ctx)
        {
            std::atomic<bool> invoked{false};
            std::atomic<bool> returned{false};
            coop::Context::Handle childHandle;

            ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* child)
            {
                std::array<uint64_t, 16> stackCanary{};
                stackCanary.fill(0xA5A5F00DF00DA5A5ULL);

                auto res = coop::work::AskKill(child, single.m_grid, [&]
                {
                    invoked.store(true, std::memory_order_release);
                    return stackCanary[7];
                });
                EXPECT_FALSE(res);
                EXPECT_EQ(res.Status(), coop::work::AskStatus::Cancelled);
                returned.store(true, std::memory_order_release);
            }, &childHandle));

            // Yield so child posts onto single.m_grid and blocks in WaitKill.
            //
            for (int i = 0; i < 8; ++i)
            {
                ctx->Yield(true);
            }

            childHandle.Kill();
            for (int i = 0; i < 8; ++i)
            {
                ctx->Yield(true);
            }
            // Stack frame MUST remain alive while `&slot` is still queued on single.m_grid!
            //
            EXPECT_FALSE(returned.load(std::memory_order_acquire));

            releaseStealer.release();
            while (!returned.load(std::memory_order_acquire))
            {
                ctx->Yield(true);
            }
            EXPECT_FALSE(invoked.load(std::memory_order_acquire));
        }));

        externalCaller.Shutdown();
    }

    // 2. In-flight cancellation: stealer has ALREADY started executing `fn()` and is reading
    //    `stackCanary` on `child`'s stack when `child` is killed. `AskKill` must wait for the
    //    stealer to finish touching `stackCanary` before unwinding `child`'s stack frame.
    //
    {
        GridCluster single(1);
        std::binary_semaphore fnEntered(0);
        std::binary_semaphore finishFn(0);

        coop::Cooperator externalCaller;
        coop::Thread externalThread(&externalCaller);

        ASSERT_TRUE(externalCaller.SubmitSync([&](coop::Context* ctx)
        {
            std::atomic<bool> returned{false};
            std::atomic<int> live{0};
            std::atomic<int> destroyed{0};
            coop::Context::Handle childHandle;

            ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* child)
            {
                std::array<uint64_t, 16> stackCanary{};
                stackCanary.fill(0x1122334455667788ULL);

                auto res = coop::work::AskKill(child, single.m_grid, [&]
                {
                    fnEntered.release();
                    finishFn.acquire();
                    // Touch caller's stack frame AFTER caller has already been killed!
                    //
                    EXPECT_EQ(stackCanary[0], 0x1122334455667788ULL);
                    EXPECT_EQ(stackCanary[15], 0x1122334455667788ULL);
                    return TrackedPayload(8080, &live, &destroyed);
                });
                EXPECT_TRUE(child->IsKilled());
                ASSERT_TRUE(res.Ok());
                EXPECT_EQ(res->m_value, 8080);
                returned.store(true, std::memory_order_release);
            }, &childHandle));

            fnEntered.acquire();

            // Kill child while the stealer on single.m_grid is inside `fn()`.
            //
            childHandle.Kill();
            for (int i = 0; i < 16; ++i)
            {
                ctx->Yield(true);
            }
            EXPECT_FALSE(returned.load(std::memory_order_acquire))
                << "AskKill must not unwind stack while stealer is executing fn()";

            finishFn.release();
            while (!returned.load(std::memory_order_acquire))
            {
                ctx->Yield(true);
            }
            EXPECT_EQ(live.load(), 0);
            EXPECT_EQ(destroyed.load(), 1);
        }));

        externalCaller.Shutdown();
    }
}

// ---------------------------------------------------------------------------
// coop::work::Task, SpawnTask, DeferTask, StartBatch, AskAll, ParallelMap
// ---------------------------------------------------------------------------

TEST(AskBlockingTest, TaskFanoutOverlapsWithIoUringAndZeroHeapAllocations)
{
    GridCluster cluster(4);
    std::vector<pid_t> tids(4);
    for (size_t i = 0; i < 4; ++i)
    {
        tids[i] = static_cast<pid_t>(cluster.m_coops[i]->Tid());
    }

    ASSERT_TRUE(cluster.m_coops[0]->SubmitSync([&](coop::Context* ctx)
    {
        constexpr size_t kFanout = 8;
        std::atomic<int> live{0};
        std::atomic<int> destroyed{0};
        std::array<std::atomic<int>, 4> ranOn{};
        for (auto& c : ranOn)
        {
            c.store(0, std::memory_order_relaxed);
        }

        // Pre-open a pipe outside the allocation probe to verify overlapping io_uring IO while
        // compute Tasks execute across the Grid with zero heap allocations.
        //
        int pipeFds[2];
        ASSERT_EQ(::pipe(pipeFds), 0);
        coop::io::Descriptor rd(pipeFds[0]);
        coop::io::Descriptor wr(pipeFds[1]);

        CrossThreadAllocationProbe p0(0, tids[0]);
        CrossThreadAllocationProbe p1(1, tids[1]);
        CrossThreadAllocationProbe p2(2, tids[2]);
        CrossThreadAllocationProbe p3(3, tids[3]);

        auto makeClosure = [&](size_t idx)
        {
            return [&, idx]() -> TrackedPayload
            {
                SpinBusyNs(40000);
                coop::Cooperator* me = coop::GetCooperator();
                for (size_t m = 0; m < 4; ++m)
                {
                    if (cluster.m_coops[m].get() == me)
                    {
                        ranOn[m].fetch_add(1, std::memory_order_relaxed);
                        break;
                    }
                }
                return TrackedPayload(static_cast<int64_t>(idx * 100 + 7), &live, &destroyed);
            };
        };
        using Closure = decltype(makeClosure(0));

        std::array<coop::work::Task<Closure>, kFanout> tasks;
        for (size_t i = 0; i < kFanout; ++i)
        {
            tasks[i] = coop::work::DeferTask(cluster.m_grid, makeClosure(i));
            EXPECT_TRUE(tasks[i].IsDeferred());
        }

        coop::work::StartBatch(ctx, std::span<coop::work::Task<Closure>>(tasks));

        // Perform real io_uring pipe IO on `ctx` while all 8 Tasks run across peer stealers!
        //
        uint64_t const ping = 0xDEADBEEF12345678ULL;
        uint64_t pong = 0;
        EXPECT_EQ(coop::io::Write(wr, &ping, sizeof(ping)), static_cast<int>(sizeof(ping)));
        EXPECT_EQ(coop::io::Read(rd, &pong, sizeof(pong)), static_cast<int>(sizeof(pong)));
        EXPECT_EQ(pong, ping);

        for (size_t i = 0; i < kFanout; ++i)
        {
            TrackedPayload out = tasks[i].Join(ctx);
            EXPECT_EQ(out.m_value, static_cast<int64_t>(i * 100 + 7));
        }

        // Also test direct SpawnTask + Await + move of armed Task.
        //
        auto direct = coop::work::SpawnTask(ctx, cluster.m_grid, [] { return 5150; });
        auto moved = std::move(direct);
        EXPECT_TRUE(direct.IsEmpty());
        EXPECT_EQ(moved.Await(ctx), 5150);

        EXPECT_EQ(p0.Count(), 0u);
        EXPECT_EQ(p1.Count(), 0u);
        EXPECT_EQ(p2.Count(), 0u);
        EXPECT_EQ(p3.Count(), 0u);
        EXPECT_EQ(live.load(), 0);
        EXPECT_EQ(destroyed.load(), static_cast<int>(kFanout));

        int usedShards = 0;
        for (size_t i = 0; i < 4; ++i)
        {
            if (ranOn[i].load(std::memory_order_relaxed) > 0)
            {
                ++usedShards;
            }
        }
        EXPECT_GT(usedShards, 1);
    }));
}

TEST(AskBlockingTest, TaskRaiiDestructorDrainsInFlightStealerDuringExceptionUnwind)
{
    GridCluster cluster(2);
    std::atomic<bool> t2Entered{false};
    std::binary_semaphore t2Started(0);
    std::binary_semaphore allowT2Exit(0);
    std::atomic<bool> t2CleanlyTouchedStack{false};
    std::atomic<bool> unwindFinished{false};

    std::thread unblocker([&]
    {
        t2Started.acquire();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        EXPECT_FALSE(unwindFinished.load(std::memory_order_acquire))
            << "~Task() must block stack unwinding until peer stealer finishes t2";
        allowT2Exit.release();
    });

    test::RunInCooperator([&](coop::Context* ctx)
    {
        EXPECT_THROW(
            ([&]
            {
                std::array<uint64_t, 8> localFrameCanary{};
                localFrameCanary.fill(0x9988776655443322ULL);

                auto t1 = coop::work::DeferTask(cluster.m_grid, []() -> int
                {
                    throw std::runtime_error("t1 exploded");
                });
                auto t2 = coop::work::SpawnTask(ctx, cluster.m_grid, [&]() -> int
                {
                    t2Entered.store(true, std::memory_order_release);
                    t2Started.release();
                    allowT2Exit.acquire();
                    if (localFrameCanary[3] == 0x9988776655443322ULL)
                    {
                        t2CleanlyTouchedStack.store(true, std::memory_order_release);
                    }
                    return 7;
                });

                // Wait until t2 is actively executing on a Grid stealer thread, then start & await
                // t1 so t1 throws while t2 is mid-execution touching localFrameCanary!
                //
                while (!t2Entered.load(std::memory_order_acquire))
                {
                    ctx->Yield(true);
                }
                (void)t1.Await(ctx);
            }()),
            std::runtime_error);

        unwindFinished.store(true, std::memory_order_release);
    });

    unblocker.join();
    EXPECT_TRUE(t2CleanlyTouchedStack.load(std::memory_order_acquire));
}

TEST(AskBlockingTest, AskAllAndParallelMapZeroAllocAndExceptionSafety)
{
    GridCluster cluster(4);
    std::vector<pid_t> tids(4);
    for (size_t i = 0; i < 4; ++i)
    {
        tids[i] = static_cast<pid_t>(cluster.m_coops[i]->Tid());
    }

    ASSERT_TRUE(cluster.m_coops[0]->SubmitSync([&](coop::Context* ctx)
    {
        std::atomic<int> live{0};
        std::atomic<int> destroyed{0};
        std::vector<uint64_t> mapped(512, 0);

        {
            CrossThreadAllocationProbe p0(0, tids[0]);
            CrossThreadAllocationProbe p1(1, tids[1]);
            CrossThreadAllocationProbe p2(2, tids[2]);
            CrossThreadAllocationProbe p3(3, tids[3]);

            int sideEffect = 0;
            auto [sum, payload, voidSlot] = coop::work::AskAll(
                ctx,
                cluster.m_grid,
                [] { return 10 + 20; },
                [&] { return TrackedPayload(9001, &live, &destroyed); },
                [&] { sideEffect = 55; });
            (void)voidSlot;
            EXPECT_EQ(sum, 30);
            EXPECT_EQ(payload.m_value, 9001);
            EXPECT_EQ(sideEffect, 55);

            // All-void AskAll returns void.
            //
            std::atomic<int> voidCounter{0};
            coop::work::AskAll(
                ctx,
                cluster.m_grid,
                [&] { voidCounter.fetch_add(1, std::memory_order_relaxed); },
                [&] { voidCounter.fetch_add(10, std::memory_order_relaxed); },
                [&] { voidCounter.fetch_add(100, std::memory_order_relaxed); });
            EXPECT_EQ(voidCounter.load(), 111);

            // ParallelMap / AskBatch over output span.
            //
            coop::work::ParallelMap(
                ctx,
                cluster.m_grid,
                std::span<uint64_t>(mapped),
                [](size_t idx) -> uint64_t
                {
                    return static_cast<uint64_t>(idx * idx + 3);
                });

            EXPECT_EQ(p0.Count(), 0u);
            EXPECT_EQ(p1.Count(), 0u);
            EXPECT_EQ(p2.Count(), 0u);
            EXPECT_EQ(p3.Count(), 0u);
        }

        EXPECT_EQ(live.load(), 0);
        for (size_t i = 0; i < mapped.size(); ++i)
        {
            ASSERT_EQ(mapped[i], i * i + 3);
        }

        // Exception in AskAll drains all sibling closures before rethrowing.
        //
        std::atomic<int> inFlight{0};
        EXPECT_THROW(
            coop::work::AskAll(
                ctx,
                cluster.m_grid,
                [&]
                {
                    inFlight.fetch_add(1, std::memory_order_acq_rel);
                    SpinBusyNs(80000);
                    inFlight.fetch_sub(1, std::memory_order_acq_rel);
                    return 1;
                },
                []() -> int
                {
                    throw std::invalid_argument("askall boom");
                },
                [&]
                {
                    inFlight.fetch_add(1, std::memory_order_acq_rel);
                    SpinBusyNs(80000);
                    inFlight.fetch_sub(1, std::memory_order_acq_rel);
                    return 3;
                }),
            std::invalid_argument);
        EXPECT_EQ(inFlight.load(std::memory_order_acquire), 0);
    }));
}

// ---------------------------------------------------------------------------
// coop::work::BlockingPool, OffloadBlocking, & OffloadBlockingKill Tests
// ---------------------------------------------------------------------------

TEST(AskBlockingTest, BlockingPoolLifecycleThreadNamesExceptionsAndPostShutdownRefusal)
{
    coop::work::BlockingPool pool(3, "bg-test");
    EXPECT_EQ(pool.ThreadCount(), 3u);
    EXPECT_FALSE(pool.IsShutdown());
    EXPECT_EQ(pool.CompletedTasks(), 0u);

    std::atomic<int> live{0};
    std::atomic<int> destroyed{0};

    test::RunInCooperator([&](coop::Context* ctx)
    {
        // Verify worker runs on a dedicated non-cooperator OS thread with expected name prefix.
        //
        std::string workerName = coop::work::OffloadBlocking(ctx, pool, []
        {
            EXPECT_EQ(coop::Cooperator::thread_cooperator, nullptr);
            char comm[16]{};
            EXPECT_EQ(::pthread_getname_np(::pthread_self(), comm, sizeof(comm)), 0);
            return std::string(comm);
        });
        EXPECT_EQ(workerName.rfind("bg-test-", 0), 0u) << "worker thread name was: " << workerName;
        EXPECT_EQ(pool.CompletedTasks(), 1u);

        // Move-only non-default-constructible return via Self() overload.
        //
        {
            TrackedPayload p = coop::work::OffloadBlocking(pool, [&]
            {
                return TrackedPayload(1337, &live, &destroyed);
            });
            EXPECT_EQ(p.m_value, 1337);
            EXPECT_EQ(live.load(), 1);
        }
        EXPECT_EQ(live.load(), 0);
        EXPECT_EQ(destroyed.load(), 1);
        EXPECT_EQ(pool.CompletedTasks(), 2u);

        // Void return.
        //
        int flag = 0;
        coop::work::OffloadBlocking(ctx, pool, [&] { flag = 42; });
        EXPECT_EQ(flag, 42);
        EXPECT_EQ(pool.CompletedTasks(), 3u);

        // Exception propagation across OS worker thread -> fiber Context.
        //
        EXPECT_THROW(
            coop::work::OffloadBlocking(ctx, pool, []() -> int
            {
                throw std::out_of_range("blocking syscall failed");
            }),
            std::out_of_range);
        EXPECT_EQ(pool.CompletedTasks(), 4u);

        // Shutdown is idempotent and closes new admission cleanly.
        //
        pool.Shutdown();
        pool.Shutdown();
        EXPECT_TRUE(pool.IsShutdown());

        bool ranAfterShutdown = false;
        EXPECT_THROW(
            coop::work::OffloadBlocking(ctx, pool, [&] { ranAfterShutdown = true; }),
            std::runtime_error);
        EXPECT_FALSE(ranAfterShutdown);

        auto killStatus = coop::work::OffloadBlockingKill(ctx, pool, [&]
        {
            ranAfterShutdown = true;
            return 7;
        });
        EXPECT_FALSE(killStatus);
        EXPECT_TRUE(killStatus.Refused());
        EXPECT_EQ(killStatus.Status(), coop::work::BlockingStatus::Refused);
        EXPECT_FALSE(ranAfterShutdown);
    });
}

TEST(AskBlockingTest, BlockingPoolNeverStallsOriginCooperatorOrMigratesFiberStack)
{
    coop::work::BlockingPool pool(2, "bg-io");

    test::RunInCooperator([&](coop::Context* ctx)
    {
        coop::Cooperator* const originCoop = ctx->GetCooperator();
        int const originTid = originCoop->Tid();
        uint64_t stackLocalAnchor = 0xCAFE12345678BEEFULL;
        uintptr_t const anchorAddrBefore = reinterpret_cast<uintptr_t>(&stackLocalAnchor);

        std::binary_semaphore blockingEntered(0);
        std::binary_semaphore releaseBlocking(0);
        std::atomic<int> ioCompletionsWhileBlocked{0};

        int pipeFds[2];
        ASSERT_EQ(::pipe(pipeFds), 0);
        coop::io::Descriptor rd(pipeFds[0]);
        coop::io::Descriptor wr(pipeFds[1]);

        coop::Group group(ctx);
        ASSERT_TRUE(group.Go([&](coop::Context* bgCaller)
        {
            uint64_t localMarker = 0xABCD0123ULL;
            uintptr_t const localAddr = reinterpret_cast<uintptr_t>(&localMarker);

            int workerTid = coop::work::OffloadBlocking(bgCaller, pool, [&]
            {
                blockingEntered.release();
                // Real OS thread block that would stall io_uring completely if run on Cooperator!
                //
                releaseBlocking.acquire();
                return static_cast<int>(syscall(SYS_gettid));
            });

            EXPECT_NE(workerTid, originTid);
            EXPECT_EQ(bgCaller->GetCooperator(), originCoop);
            EXPECT_EQ(static_cast<int>(syscall(SYS_gettid)), originTid);
            EXPECT_EQ(reinterpret_cast<uintptr_t>(&localMarker), localAddr)
                << "fiber stack must never migrate across OS threads";
        }));

        // Wait cooperatively until the worker thread is blocked inside `releaseBlocking.acquire()`.
        //
        while (!blockingEntered.try_acquire())
        {
            ctx->Yield(true);
        }

        // Now execute 8 real io_uring pipe round-trips and sleeps on `originCoop` while the
        // blocking job is parked on `pool`!
        //
        for (int i = 0; i < 8; ++i)
        {
            uint32_t const msg = static_cast<uint32_t>(1000 + i);
            uint32_t reply = 0;
            EXPECT_EQ(coop::io::Write(wr, &msg, sizeof(msg)), static_cast<int>(sizeof(msg)));
            EXPECT_EQ(
                coop::time::Sleep(ctx, std::chrono::microseconds(250)),
                coop::time::SleepResult::Ok);
            EXPECT_EQ(coop::io::Read(rd, &reply, sizeof(reply)), static_cast<int>(sizeof(reply)));
            EXPECT_EQ(reply, msg);
            ioCompletionsWhileBlocked.fetch_add(1, std::memory_order_relaxed);
        }

        EXPECT_EQ(ioCompletionsWhileBlocked.load(), 8);
        releaseBlocking.release();
        EXPECT_TRUE(group.Wait());

        EXPECT_EQ(ctx->GetCooperator(), originCoop);
        EXPECT_EQ(reinterpret_cast<uintptr_t>(&stackLocalAnchor), anchorAddrBefore);
    });
}

TEST(AskBlockingTest, BlockingPoolZeroHeapAllocationsAcrossCooperatorAndWorkers)
{
    coop::work::BlockingPool pool(2, "bg-zero");

    // Barrier-discover the exact OS TIDs of all 2 worker threads so we can attach allocation
    // probes to BOTH worker threads AND the calling Cooperator thread!
    //
    std::array<pid_t, 2> workerTids{};
    {
        std::atomic<size_t> arrived{0};
        std::counting_semaphore<2> releaseAll(0);

        test::RunInCooperator([&](coop::Context* ctx)
        {
            coop::Group g(ctx);
            for (size_t i = 0; i < 2; ++i)
            {
                ASSERT_TRUE(g.Go([&, i](coop::Context* c)
                {
                    workerTids[i] = coop::work::OffloadBlocking(c, pool, [&]
                    {
                        arrived.fetch_add(1, std::memory_order_release);
                        releaseAll.acquire();
                        return static_cast<pid_t>(syscall(SYS_gettid));
                    });
                }));
            }
            while (arrived.load(std::memory_order_acquire) < 2)
            {
                ctx->Yield(true);
            }
            releaseAll.release(2);
            EXPECT_TRUE(g.Wait());
        });
    }
    ASSERT_GT(workerTids[0], 0);
    ASSERT_GT(workerTids[1], 0);
    ASSERT_NE(workerTids[0], workerTids[1]);

    test::RunInCooperator([&](coop::Context* ctx)
    {
        CrossThreadAllocationProbe coopProbe(0);
        CrossThreadAllocationProbe workerProbe0(1, workerTids[0]);
        CrossThreadAllocationProbe workerProbe1(2, workerTids[1]);

        std::atomic<int> live{0};
        std::atomic<int> destroyed{0};

        for (int i = 0; i < 64; ++i)
        {
            TrackedPayload p = coop::work::OffloadBlocking(ctx, pool, [&, i]
            {
                return TrackedPayload(i + 100, &live, &destroyed);
            });
            EXPECT_EQ(p.m_value, i + 100);

            auto kr = coop::work::OffloadBlockingKill(ctx, pool, [&, i]
            {
                return TrackedPayload(i + 200, &live, &destroyed);
            });
            ASSERT_TRUE(kr.Ok());
            EXPECT_EQ((*kr).m_value, i + 200);
        }

        int voidAcc = 0;
        coop::work::OffloadBlocking(ctx, pool, [&] { voidAcc += 5; });
        EXPECT_EQ(
            coop::work::OffloadBlockingKill(ctx, pool, [&] { voidAcc += 7; }),
            coop::work::BlockingStatus::Completed);
        EXPECT_EQ(voidAcc, 12);

        EXPECT_EQ(coopProbe.Count(), 0u);
        EXPECT_EQ(workerProbe0.Count(), 0u);
        EXPECT_EQ(workerProbe1.Count(), 0u);
        EXPECT_EQ(live.load(), 0);
        EXPECT_EQ(destroyed.load(), 128);
    });
}

TEST(AskBlockingTest, OffloadBlockingKillUnlinksQueuedJobImmediatelyWhileAllWorkersBlocked)
{
    coop::work::BlockingPool pool(2, "bg-cancel");
    std::atomic<int> blockersEntered{0};
    std::counting_semaphore<2> releaseBlockers(0);

    test::RunInCooperator([&](coop::Context* ctx)
    {
        coop::Group blockers(ctx);
        for (int i = 0; i < 2; ++i)
        {
            ASSERT_TRUE(blockers.Go([&](coop::Context* c)
            {
                coop::work::OffloadBlocking(c, pool, [&]
                {
                    blockersEntered.fetch_add(1, std::memory_order_release);
                    releaseBlockers.acquire();
                });
            }));
        }

        while (blockersEntered.load(std::memory_order_acquire) < 2)
        {
            ctx->Yield(true);
        }

        // All 2 worker threads in `pool` are now completely occupied.
        // Case A: Queued job cancelled by explicit Kill() MUST unlink immediately and unwind
        // without waiting for `releaseBlockers`!
        //
        std::atomic<bool> queuedKillRan{false};
        std::atomic<bool> queuedKillReturned{false};
        coop::Context::Handle killChild;

        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            auto res = coop::work::OffloadBlockingKill(child, pool, [&]
            {
                queuedKillRan.store(true, std::memory_order_release);
                return 12345;
            });
            EXPECT_FALSE(res);
            EXPECT_TRUE(res.Cancelled());
            queuedKillReturned.store(true, std::memory_order_release);
        }, &killChild));

        while (pool.QueuedTasks() == 0)
        {
            ctx->Yield(true);
        }
        EXPECT_EQ(pool.QueuedTasks(), 1u);

        killChild.Kill();
        while (!queuedKillReturned.load(std::memory_order_acquire))
        {
            ctx->Yield(true);
        }
        // Returned WHILE both worker threads are still blocked in `releaseBlockers`!
        //
        EXPECT_EQ(pool.QueuedTasks(), 0u);
        EXPECT_FALSE(queuedKillRan.load(std::memory_order_acquire));

        // Case B: Queued job cancelled by Context deadline expiry also unlinks immediately!
        //
        std::atomic<bool> deadlineJobRan{false};
        std::atomic<bool> deadlineJobReturned{false};
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            child->SetDeadline(child->GetCooperator()->NowUs() + 3000); // 3ms deadline
            auto st = coop::work::OffloadBlockingKill(child, pool, [&]
            {
                deadlineJobRan.store(true, std::memory_order_release);
            });
            EXPECT_EQ(st, coop::work::BlockingStatus::Cancelled);
            EXPECT_EQ(child->WhyKilled(), coop::KillCause::Deadline);
            deadlineJobReturned.store(true, std::memory_order_release);
        }));
        while (!deadlineJobReturned.load(std::memory_order_acquire))
        {
            ctx->Yield(true);
        }
        EXPECT_EQ(pool.QueuedTasks(), 0u);
        EXPECT_FALSE(deadlineJobRan.load(std::memory_order_acquire));

        // Finally release the 2 background blockers and verify neither cancelled job ever executes.
        //
        releaseBlockers.release(2);
        EXPECT_TRUE(blockers.Wait());
        EXPECT_FALSE(queuedKillRan.load(std::memory_order_acquire));
        EXPECT_FALSE(deadlineJobRan.load(std::memory_order_acquire));
        EXPECT_EQ(pool.CompletedTasks(), 2u);
    });
}

TEST(AskBlockingTest, OffloadBlockingKillWaitsForInFlightWorkerBeforeUnwindingStack)
{
    coop::work::BlockingPool pool(1, "bg-inflight");
    std::binary_semaphore workerEntered(0);
    std::binary_semaphore allowWorkerFinish(0);

    test::RunInCooperator([&](coop::Context* ctx)
    {
        std::atomic<bool> offloadReturned{false};
        std::atomic<int> live{0};
        std::atomic<int> destroyed{0};
        coop::Context::Handle childHandle;

        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            std::array<uint64_t, 16> stackCanary{};
            stackCanary.fill(0xFEDCBA9876543210ULL);

            auto res = coop::work::OffloadBlockingKill(child, pool, [&]
            {
                workerEntered.release();
                allowWorkerFinish.acquire();
                // Touch caller's stack frame AFTER caller was killed!
                //
                EXPECT_EQ(stackCanary[0], 0xFEDCBA9876543210ULL);
                EXPECT_EQ(stackCanary[15], 0xFEDCBA9876543210ULL);
                return TrackedPayload(2026, &live, &destroyed);
            });

            EXPECT_TRUE(child->IsKilled());
            ASSERT_TRUE(res.Ok());
            EXPECT_EQ(res.Value().m_value, 2026);
            offloadReturned.store(true, std::memory_order_release);
        }, &childHandle));

        while (!workerEntered.try_acquire())
        {
            ctx->Yield(true);
        }

        // Kill `child` while the OS worker thread is mid-execution touching `stackCanary`!
        //
        childHandle.Kill();
        for (int i = 0; i < 16; ++i)
        {
            ctx->Yield(true);
        }
        EXPECT_FALSE(offloadReturned.load(std::memory_order_acquire))
            << "OffloadBlockingKill must wait for running worker before unwinding stack";

        allowWorkerFinish.release();
        while (!offloadReturned.load(std::memory_order_acquire))
        {
            ctx->Yield(true);
        }
        EXPECT_EQ(live.load(), 0);
        EXPECT_EQ(destroyed.load(), 1);
        EXPECT_EQ(pool.CompletedTasks(), 1u);
    });
}

TEST(AskBlockingTest, MultiCooperatorAskTaskAndBlockingPoolConcurrencyStress)
{
    GridCluster cluster(4, std::chrono::microseconds(25), std::chrono::microseconds(200));
    coop::work::BlockingPool pool(4, "bg-stress");

    constexpr int kCoops = 4;
    constexpr int kFibersPerCoop = 4;
    constexpr int kRounds = 20;

    std::atomic<uint64_t> totalChecksum{0};
    std::vector<std::binary_semaphore*> doneSems;
    std::array<std::binary_semaphore, kCoops> sems{
        std::binary_semaphore(0),
        std::binary_semaphore(0),
        std::binary_semaphore(0),
        std::binary_semaphore(0),
    };

    for (int m = 0; m < kCoops; ++m)
    {
        ASSERT_TRUE(cluster.m_coops[static_cast<size_t>(m)]->Submit([&, m](coop::Context* root)
        {
            coop::Group fibers(root);
            for (int f = 0; f < kFibersPerCoop; ++f)
            {
                ASSERT_TRUE(fibers.Go([&, m, f](coop::Context* ctx)
                {
                    uint64_t localSum = 0;
                    for (int r = 0; r < kRounds; ++r)
                    {
                        uint64_t const base =
                            static_cast<uint64_t>(m * 1000 + f * 100 + r + 1);

                        auto t1 = coop::work::SpawnTask(ctx, cluster.m_grid, [base]
                        {
                            return base * 2;
                        });
                        auto t2 = coop::work::SpawnTask(ctx, cluster.m_grid, [base]
                        {
                            return base * 3;
                        });

                        uint64_t const bg = coop::work::OffloadBlocking(ctx, pool, [base]
                        {
                            return base * 5;
                        });
                        uint64_t const asked = coop::work::Ask(ctx, cluster.m_grid, [base]
                        {
                            return base * 7;
                        });

                        localSum += t1.Await(ctx) + t2.Await(ctx) + bg + asked;
                    }
                    totalChecksum.fetch_add(localSum, std::memory_order_relaxed);
                }));
            }
            EXPECT_TRUE(fibers.Wait());
            sems[static_cast<size_t>(m)].release();
        }));
    }

    for (int m = 0; m < kCoops; ++m)
    {
        sems[static_cast<size_t>(m)].acquire();
    }

    uint64_t expected = 0;
    for (int m = 0; m < kCoops; ++m)
    {
        for (int f = 0; f < kFibersPerCoop; ++f)
        {
            for (int r = 0; r < kRounds; ++r)
            {
                uint64_t const base = static_cast<uint64_t>(m * 1000 + f * 100 + r + 1);
                expected += base * (2 + 3 + 5 + 7);
            }
        }
    }

    EXPECT_EQ(totalChecksum.load(), expected);
    EXPECT_EQ(
        pool.CompletedTasks(),
        static_cast<uint64_t>(kCoops * kFibersPerCoop * kRounds));
}
