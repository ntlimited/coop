// Tests for the direct context-to-context yield fastpath (CooperatorConfiguration::directYield).
//
// The fastpath lets Context::Yield switch straight into the next runnable context instead of
// trampolining through the cooperator loop. The loop is the only place io_uring is polled, so the
// danger the fastpath must avoid is starving CQE processing -- which is what unblocks blocking IO,
// timers, and the Handle::Flash barriers that run during context teardown. The guard is a bounded
// budget: after directYieldBudget consecutive direct switches, one falls back through the loop and
// polls. These tests pin that guarantee: contexts that do nothing but spin on Yield must not be
// able to prevent a timer from firing, a blocking Recv from completing, or a killed context with
// an in-flight IO from tearing down.
//
// They run with a deliberately small budget so the fallback-and-poll boundary is crossed many
// times, and they would hang (not merely assert) if the bound were broken -- so a regression that
// removes the poll fallback surfaces as a timeout.
//

#include <atomic>
#include <chrono>
#include <functional>

#include <cerrno>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include "coop/context.h"
#include "coop/cooperator.h"
#include "coop/cooperator.hpp"
#include "coop/coordinator.h"
#include "coop/detail/stack_walk.h"
#include "coop/rcu.h"
#include "coop/self.h"
#include "coop/thread.h"

#include "coop/io/descriptor.h"
#include "coop/io/recv.h"

#include "coop/time/sleep.h"

namespace
{

// Run fn on a cooperator whose direct-yield fastpath is enabled with the given budget.
//
void RunWithDirectYield(int budget, std::function<void(coop::Context*)> fn)
{
    coop::CooperatorConfiguration cfg = coop::s_defaultCooperatorConfiguration;
    cfg.directYield = true;
    cfg.directYieldBudget = budget;

    coop::Cooperator co(cfg);
    coop::Thread t(&co);

    co.SubmitSync([&](coop::Context* ctx) { fn(ctx); });
    co.Shutdown();
}

// Contexts that spin on Yield to monopolize the runnable set, so chains of direct yields run long
// enough to repeatedly cross the budget boundary.
//
// Their state is grouped rather than passed as a bare flag pointer because the flag lives on the
// stack of the context that spawns them, and that stack is recycled the moment that context exits.
// Letting the spinners be killed at cooperator shutdown would leave them reading it afterwards; they
// have to be stopped and drained while the frame that owns the flag is still standing.
//
struct Spinners
{
    std::atomic<bool> stop{false};
    int               live{0};
};

void SpawnSpinners(coop::Context* ctx, int count, Spinners* spinners)
{
    spinners->live += count;

    for (int i = 0; i < count; ++i)
    {
        ctx->GetCooperator()->Spawn([spinners](coop::Context* c)
        {
            while (!spinners->stop.load(std::memory_order_relaxed) && !c->IsKilled())
            {
                c->Yield(true /* force */);
            }
            --spinners->live;
        });
    }
}

// Stop the spinners and hand them the CPU until every one has run its exit. Returning before that
// leaves a spinner scheduled against a dead frame.
//
void DrainSpinners(coop::Context* ctx, Spinners* spinners)
{
    spinners->stop.store(true, std::memory_order_relaxed);

    while (spinners->live > 0)
    {
        ctx->Yield(true /* force */);
    }
}

} // namespace

// Every direct-yielding context is scheduled and runs to completion -- the fastpath is a correct
// round-robin, not just a fast one. A small budget forces the loop-fallback path to interleave with
// the direct path throughout.
//
TEST(DirectYieldTest, AllContextsMakeProgress)
{
    RunWithDirectYield(4, [](coop::Context* ctx)
    {
        constexpr int kWorkers = 6;
        constexpr int kRounds = 200;

        int counts[kWorkers] = {};
        int doneCount = 0;

        for (int i = 0; i < kWorkers; ++i)
        {
            int* myCount = &counts[i];
            ctx->GetCooperator()->Spawn([myCount, &doneCount](coop::Context* c)
            {
                for (int r = 0; r < kRounds; ++r)
                {
                    ++*myCount;
                    c->Yield(true /* force */);
                }
                ++doneCount;
            });
        }

        while (doneCount < kWorkers)
        {
            ctx->Yield(true /* force */);
        }

        for (int i = 0; i < kWorkers; ++i)
        {
            EXPECT_EQ(counts[i], kRounds) << "worker " << i << " did not complete its rounds";
        }
    });
}

// A timer must fire even while other contexts spin on Yield. The sleeping context blocks (leaving
// the runnable set to the spinners); only the loop-fallback poll services the timer, so if the
// bound were broken this Sleep would never wake and the test would hang.
//
TEST(DirectYieldTest, BoundedPollServicesTimerUnderSpinners)
{
    RunWithDirectYield(4, [](coop::Context* ctx)
    {
        Spinners spinners;
        SpawnSpinners(ctx, 4, &spinners);

        // Let the spinners reach their yield loops.
        //
        for (int i = 0; i < 16; ++i) ctx->Yield(true);

        const auto t0 = std::chrono::steady_clock::now();
        coop::time::SleepResult res = coop::time::Sleep(ctx, std::chrono::milliseconds(50));
        const auto elapsed = std::chrono::steady_clock::now() - t0;

        DrainSpinners(ctx, &spinners);

        EXPECT_EQ(res, coop::time::SleepResult::Ok);

        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
        EXPECT_GE(ms, 40) << "slept far too short -- timer fired early?";
        EXPECT_LT(ms, 5000) << "timer starved by direct-yield spinners (poll fallback broken)";
    });
}

// A blocking Recv with no inbound data must complete (here via cancellation on kill) while spinners
// run. The kill cancels the in-flight io_uring op; the resulting CQE and the Handle teardown barrier
// are only serviced by the loop, so this also exercises the Flash-style teardown path under the
// fastpath. A broken poll bound hangs at the `while (!done)` drain.
//
TEST(DirectYieldTest, KilledInflightRecvTearsDownUnderSpinners)
{
    RunWithDirectYield(4, [](coop::Context* ctx)
    {
        int fds[2];
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);

        Spinners spinners;
        SpawnSpinners(ctx, 4, &spinners);

        auto* uring = coop::GetUring();
        coop::Coordinator ready;
        ready.TryAcquire(ctx);

        coop::Context::Handle childHandle;
        int result = 0;
        bool done = false;

        ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            coop::io::Descriptor reader(fds[0], uring);
            char buf[64] = {};
            ready.Release(child, false);
            result = coop::io::RecvKill(reader, buf, sizeof(buf));
            done = true;
        }, &childHandle);

        ready.Acquire(ctx);
        ready.Release(ctx, false);

        childHandle.Kill();
        while (!done)
        {
            ctx->Yield(true);
        }

        DrainSpinners(ctx, &spinners);

        EXPECT_EQ(result, -ECANCELED);

        close(fds[1]);
    });
}

TEST(DirectYieldTest, YieldFastLoneElidesSwitchAndRefreshesHeartbeatAtBudget)
{
    RunWithDirectYield(8, [](coop::Context* ctx)
    {
        auto* co = ctx->GetCooperator();
        if (co->IsSeededScheduling())
        {
            GTEST_SKIP() << "seeded scheduling disables quiet lone-yield elision";
        }

        // Prime onto a fresh Resume() budget boundary.
        //
        ctx->Yield(true);
        uint64_t const loopsBefore = co->Loops();
        size_t const yieldsBefore = ctx->m_statistics.yields;

        int switchedCount = 0;
        for (int i = 0; i < 8; ++i)
        {
            if (coop::YieldFast(true))
            {
                ++switchedCount;
            }
        }
        EXPECT_EQ(switchedCount, 0);
        EXPECT_EQ(ctx->m_statistics.yields, yieldsBefore);

        // The 9th call hits m_directYieldsRemaining == 0 and trampolines through the loop.
        // Driving 16 budget cycles crosses the 16-resume inner batch and advances Loops().
        //
        EXPECT_TRUE(coop::YieldFast(true));
        EXPECT_EQ(ctx->m_statistics.yields, yieldsBefore + 1);
        for (int cycle = 0; cycle < 16; ++cycle)
        {
            int cycleSwitches = 0;
            for (int i = 0; i < 9; ++i)
            {
                if (coop::YieldFast(true))
                {
                    ++cycleSwitches;
                }
            }
            EXPECT_EQ(cycleSwitches, 1);
        }
        EXPECT_GT(co->Loops(), loopsBefore);
    });
}

TEST(DirectYieldTest, YieldFastInteroperatesWithFullYieldBlockAndStackWalk)
{
    RunWithDirectYield(5, [](coop::Context* ctx)
    {
        constexpr int kWorkers = 6;
        constexpr int kRounds = 120;

        coop::Coordinator baton;
        int counts[kWorkers] = {};
        int doneCount = 0;
        int walkedFastFrames = 0;

        for (int i = 0; i < kWorkers; ++i)
        {
            int* myCount = &counts[i];
            ctx->GetCooperator()->Spawn([i, myCount, &doneCount, &baton](coop::Context* c)
            {
                uint64_t localToken = 0x9e3779b97f4a7c15ULL ^ static_cast<uint64_t>(i * 97 + 13);
                for (int r = 0; r < kRounds; ++r)
                {
                    uint64_t expected = localToken + static_cast<uint64_t>(r);
                    asm volatile("" : "+r"(expected));

                    if ((r % 7) == 0)
                    {
                        baton.Acquire(c);
                        coop::YieldFast(true);
                        baton.Release(c);
                    }
                    else if (((i + r) & 1) == 0)
                    {
                        coop::YieldFast(true);
                    }
                    else
                    {
                        c->Yield(true);
                    }

                    asm volatile("" : "+r"(expected));
                    EXPECT_EQ(expected, localToken + static_cast<uint64_t>(r));
                    ++*myCount;
                }
                ++doneCount;
            });
        }

        while (doneCount < kWorkers)
        {
            ctx->GetCooperator()->VisitContexts([&](coop::Context* other) -> bool
            {
                if (other != ctx && other->m_state == coop::SchedulerState::YIELDED &&
                    other->m_fastSaved)
                {
                    auto const lo = reinterpret_cast<uintptr_t>(other->m_segment.Bottom());
                    coop::detail::StackBounds bounds{lo, lo + other->m_segment.Size()};
                    uintptr_t pc = 0;
                    uintptr_t fp = 0;
                    if (coop::detail::ReadSavedStack(
                            reinterpret_cast<uintptr_t>(other->m_sp), bounds, pc, fp) &&
                        pc != 0)
                    {
                        ++walkedFastFrames;
                    }
                }
                return true;
            });
            coop::YieldFast(true);
        }

        for (int i = 0; i < kWorkers; ++i)
        {
            EXPECT_EQ(counts[i], kRounds);
        }
#if COOP_HAVE_PRESERVE_NONE
        EXPECT_GT(walkedFastFrames, 0);
#endif
    });
}

namespace
{

// Over-aligned local (+ dynamic __builtin_alloca on AArch64; Clang's x86-64 backend rejects
// preserve_none calls inside frames combining stack realignment with dynamic alloca at compile
// time, whereas AArch64 permits them and reserves x19 as the base pointer across YieldFast()).
//
__attribute__((noinline)) uint64_t ExerciseRealignedStackAcrossYieldFast(
    coop::Context* ctx, size_t dynWords, uint64_t seed, int rounds)
{
    alignas(64) uint64_t alignedBuf[8];
#if defined(__aarch64__)
    auto* dynBuf = static_cast<uint64_t*>(__builtin_alloca(dynWords * sizeof(uint64_t)));
#else
    uint64_t fixedDynBuf[16];
    assert(dynWords <= 16);
    uint64_t* dynBuf = fixedDynBuf;
#endif
    for (int i = 0; i < 8; ++i)
    {
        alignedBuf[i] = seed ^ (0x9e3779b97f4a7c15ULL * static_cast<uint64_t>(i + 1));
    }
    for (size_t i = 0; i < dynWords; ++i)
    {
        dynBuf[i] = (seed + i) ^ 0xa5a5a5a55a5a5a5aULL;
    }

    for (int r = 0; r < rounds; ++r)
    {
        asm volatile("" : "+m"(alignedBuf), "+r"(dynBuf));
        if ((r % 5) == 0)
        {
            ctx->Yield(true);
        }
        else
        {
            coop::YieldFast(true);
        }
        asm volatile("" : "+m"(alignedBuf), "+r"(dynBuf));
        alignedBuf[r & 7] += 1;
        dynBuf[static_cast<size_t>(r) % dynWords] += 3;
    }

    uint64_t acc = reinterpret_cast<uintptr_t>(alignedBuf) & 63u;
    for (int i = 0; i < 8; ++i) acc ^= alignedBuf[i];
    for (size_t i = 0; i < dynWords; ++i) acc ^= dynBuf[i];
    return acc;
}

} // namespace

TEST(DirectYieldTest, YieldFastPreservesRealignedStackAndBasePointer)
{
    RunWithDirectYield(4, [](coop::Context* ctx)
    {
        auto computeExpected = [](size_t dynWords, uint64_t seed, int rounds) -> uint64_t
        {
            uint64_t aligned[8];
            std::vector<uint64_t> dyn(dynWords);
            for (int i = 0; i < 8; ++i)
            {
                aligned[i] = seed ^ (0x9e3779b97f4a7c15ULL * static_cast<uint64_t>(i + 1));
            }
            for (size_t i = 0; i < dynWords; ++i)
            {
                dyn[i] = (seed + i) ^ 0xa5a5a5a55a5a5a5aULL;
            }
            for (int r = 0; r < rounds; ++r)
            {
                aligned[r & 7] += 1;
                dyn[static_cast<size_t>(r) % dynWords] += 3;
            }
            uint64_t acc = 0;
            for (int i = 0; i < 8; ++i) acc ^= aligned[i];
            for (size_t i = 0; i < dynWords; ++i) acc ^= dyn[i];
            return acc;
        };

        // 1. Lone context (exercises both quiet-elided returns and budget-fallback switches).
        //
        EXPECT_EQ(ExerciseRealignedStackAcrossYieldFast(ctx, 11, 0x13579bdf2468ace0ULL, 40),
                  computeExpected(11, 0x13579bdf2468ace0ULL, 40));

        // 2. Concurrent peers with distinct seeds and sizes (exercises fast<->fast and
        //    fast<->full transitions).
        //
        uint64_t obsA = 0;
        uint64_t obsB = 0;
        ctx->GetCooperator()->Spawn([&](coop::Context* a)
        {
            obsA = ExerciseRealignedStackAcrossYieldFast(a, 7, 0xfeedfacecafebeefULL, 64);
        });
        ctx->GetCooperator()->Spawn([&](coop::Context* b)
        {
            obsB = ExerciseRealignedStackAcrossYieldFast(b, 13, 0x0f1e2d3c4b5a6978ULL, 64);
        });
        ctx->JoinChildren();

        EXPECT_EQ(obsA, computeExpected(7, 0xfeedfacecafebeefULL, 64));
        EXPECT_EQ(obsB, computeExpected(13, 0x0f1e2d3c4b5a6978ULL, 64));
    });
}

TEST(DirectYieldTest, YieldFastSpinnersDoNotStarveTimersOrInflightCancel)
{
    RunWithDirectYield(4, [](coop::Context* ctx)
    {
        int fds[2];
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);

        Spinners spinners;
        spinners.live = 4;
        for (int i = 0; i < 4; ++i)
        {
            ctx->GetCooperator()->Spawn([&spinners](coop::Context* c)
            {
                while (!spinners.stop.load(std::memory_order_relaxed) && !c->IsKilled())
                {
                    coop::YieldFast(true);
                }
                --spinners.live;
            });
        }

        for (int i = 0; i < 16; ++i) coop::YieldFast(true);

        auto const t0 = std::chrono::steady_clock::now();
        EXPECT_EQ(coop::time::Sleep(ctx, std::chrono::milliseconds(30)),
                  coop::time::SleepResult::Ok);
        auto const ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        EXPECT_GE(ms, 20);
        EXPECT_LT(ms, 5000);

        // Also exercise in-flight io_uring cancellation + Handle::Flash teardown under YieldFast
        // spinners.
        //
        auto* uring = coop::GetUring();
        coop::Coordinator ready;
        ready.TryAcquire(ctx);
        coop::Context::Handle childHandle;
        int recvResult = 0;
        bool recvDone = false;

        ctx->GetCooperator()->Spawn([&](coop::Context* child)
        {
            coop::io::Descriptor reader(fds[0], uring);
            char buf[64] = {};
            ready.Release(child, false);
            recvResult = coop::io::RecvKill(reader, buf, sizeof(buf));
            recvDone = true;
        }, &childHandle);

        ready.Acquire(ctx);
        ready.Release(ctx, false);
        childHandle.Kill();
        while (!recvDone)
        {
            coop::YieldFast(true);
        }
        EXPECT_EQ(recvResult, -ECANCELED);
        close(fds[1]);

        DrainSpinners(ctx, &spinners);
    });
}

TEST(DirectYieldTest, CheckpointZeroSwitchAdvancesRcuStallAndServicesPeerAndExternalSubmit)
{
    RunWithDirectYield(16, [](coop::Context* ctx)
    {
        auto* co = ctx->GetCooperator();
        co->ArmStall(true);

        ctx->Yield(true);
        size_t const yieldsBefore = ctx->m_statistics.yields;
        uint64_t const stallBefore = co->StallState();
        uint64_t const loopsBefore = co->Loops();

        struct RcuProbe : coop::rcu::RetireEntry
        {
            bool reclaimed = false;
            static void Reclaim(coop::rcu::RetireEntry* base) noexcept
            {
                static_cast<RcuProbe*>(base)->reclaimed = true;
            }
        } probe;
        probe.m_reclaim = &RcuProbe::Reclaim;
        coop::rcu::Retire(&probe);

        int yieldedCheckpoints = 0;
        for (int i = 0; i < 1024; ++i)
        {
            if (coop::Checkpoint())
            {
                ++yieldedCheckpoints;
            }
        }
        // ReclaimCompleted() does NOT issue its own RcuQuiesce(); reclamation here proves
        // CheckpointSlow()'s budget-refill RcuQuiesce() advanced the grace period.
        //
        coop::rcu::ReclaimCompleted();

        if (!co->IsSeededScheduling())
        {
            EXPECT_EQ(yieldedCheckpoints, 0);
            EXPECT_EQ(ctx->m_statistics.yields, yieldsBefore);
            EXPECT_GT(co->StallState(), stallBefore);
            EXPECT_GT(co->Loops(), loopsBefore);
        }
        EXPECT_TRUE(probe.reclaimed);

        // Spawn a deferred peer (runnable on m_yielded without immediate switch): the very next
        // Checkpoint() must notice !m_yielded.IsEmpty() immediately and yield to run it.
        //
        bool peerRan = false;
        ASSERT_TRUE(co->SpawnDeferred([&](coop::Context*) { peerRan = true; }));
        EXPECT_TRUE(coop::Checkpoint());
        EXPECT_TRUE(peerRan);

        // External thread submission must also wake a tight Checkpoint() loop within budget.
        //
        std::atomic<bool> submittedRan{false};
        std::thread submitter([co, &submittedRan]
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            co->Submit([&submittedRan](coop::Context*)
            {
                submittedRan.store(true, std::memory_order_release);
            });
        });

        int safety = 0;
        while (!submittedRan.load(std::memory_order_acquire))
        {
            coop::Checkpoint();
            if (++safety > 50000000)
            {
                break;
            }
        }
        submitter.join();
        EXPECT_TRUE(submittedRan.load(std::memory_order_acquire));
        co->ArmStall(false);
    });
}
