#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <sys/uio.h>
#include <unistd.h>
#include <vector>

#include <gtest/gtest.h>

#include "coop/coalescer.h"
#include "coop/cooperator.h"
#include "coop/coordinator.h"
#include "coop/group.h"
#include "coop/io/close.h"
#include "coop/io/descriptor.h"
#include "coop/io/fsync.h"
#include "coop/io/writev.h"
#include "coop/self.h"
#include "coop/thread.h"
#include "coop/time/sleep.h"

#include "test_helpers.h"

TEST(CoalescerTest, SingleCallerVoidAndPayload)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::Coalescer<> voidCoalescer;
        int batches = 0;

        auto r1 = voidCoalescer.Execute(ctx, [&](coop::Context*, auto& batch)
        {
            ++batches;
            EXPECT_EQ(batch.Size(), 1u);
            batch.Front()->SetStatus(17);
        });

        EXPECT_TRUE(static_cast<bool>(r1));
        EXPECT_TRUE(r1.Executed());
        EXPECT_FALSE(r1.Killed());
        EXPECT_TRUE(r1.Led());
        EXPECT_EQ(r1.Status(), 17);
        EXPECT_EQ(batches, 1);
        EXPECT_FALSE(voidCoalescer.IsBusy());
        EXPECT_EQ(voidCoalescer.Pending(), 0u);

        coop::Coalescer<int> intCoalescer;
        auto r2 = intCoalescer.Execute(99, [&](coop::Context*, auto& batch) -> int
        {
            EXPECT_EQ(batch.Size(), 1u);
            return batch.Front()->Data() + 1;
        });

        EXPECT_TRUE(static_cast<bool>(r2));
        EXPECT_TRUE(r2.Led());
        EXPECT_EQ(r2.Status(), 100);

        auto rErr = intCoalescer.Execute(5, [&](coop::Context*, auto&) -> int
        {
            return -EIO;
        });
        EXPECT_FALSE(static_cast<bool>(rErr));
        EXPECT_TRUE(rErr.Executed());
        EXPECT_FALSE(rErr.Killed());
        EXPECT_EQ(rErr.Status(), -EIO);
    });
}

TEST(CoalescerTest, GroupCommitWritevAndFsyncBatchesFollowers)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        char tmpl[] = "/tmp/coop_coalescer_wal_XXXXXX";
        int rawFd = ::mkostemp(tmpl, O_APPEND);
        ASSERT_GE(rawFd, 0);
        ::unlink(tmpl);
        coop::io::Descriptor walDesc(rawFd);

        struct LogReq
        {
            char const* data;
            size_t      len;
            uint64_t    assignedOffset{0};
        };

        coop::Coalescer<LogReq*> coalescer;
        uint64_t nextOffset = 0;
        size_t batchCalls = 0;
        size_t fsyncCalls = 0;

        auto commitFn = [&](coop::Context* leaderCtx, auto& batch)
        {
            ++batchCalls;
            std::vector<iovec> iov;
            iov.reserve(batch.Size());
            size_t expectedBytes = 0;

            for (auto* slot : batch)
            {
                LogReq* req = slot->Data();
                req->assignedOffset = nextOffset;
                nextOffset += req->len;
                expectedBytes += req->len;
                iov.push_back(iovec{
                    .iov_base = const_cast<char*>(req->data),
                    .iov_len = req->len,
                });
            }

            // Yield once before Writev so concurrent writers deterministically form a cohort behind
            // the first leader.
            //
            leaderCtx->Yield(true);

            int written = coop::io::WritevAll(walDesc, iov.data(), static_cast<int>(iov.size()));
            if (written < 0)
            {
                batch.SetStatus(written);
                return;
            }
            EXPECT_EQ(static_cast<size_t>(written), expectedBytes);

            ++fsyncCalls;
            int syncRc = coop::io::Fsync(walDesc);
            if (syncRc < 0)
            {
                batch.SetStatus(syncRc);
                return;
            }

            for (auto* slot : batch)
            {
                slot->SetStatus(static_cast<int>(slot->Data()->len));
            }
        };

        constexpr size_t kWriters = 16;
        std::array<std::array<char, 8>, kWriters> payloads{};
        std::array<LogReq, kWriters> reqs{};
        std::array<coop::CoalesceResult, kWriters> results{};

        for (size_t i = 0; i < kWriters; ++i)
        {
            std::memset(payloads[i].data(), static_cast<int>('A' + i), payloads[i].size());
            reqs[i] = LogReq{.data = payloads[i].data(), .len = payloads[i].size()};
        }

        {
            coop::Group group(ctx);
            for (size_t i = 0; i < kWriters; ++i)
            {
                group.Go([&, i](coop::Context* c)
                {
                    results[i] = coalescer.Execute(c, &reqs[i], commitFn);
                });
            }
            EXPECT_TRUE(group.Wait());
        }

        size_t leaderCount = 0;
        for (size_t i = 0; i < kWriters; ++i)
        {
            EXPECT_TRUE(static_cast<bool>(results[i]));
            EXPECT_TRUE(results[i].Executed());
            EXPECT_EQ(results[i].Status(), 8);
            if (results[i].Led())
            {
                ++leaderCount;
            }
        }

        // First writer leads alone while the other 15 queue; the baton handoff lets the second
        // leader collapse the remaining writers into far fewer fsyncs than kWriters.
        //
        EXPECT_EQ(leaderCount, batchCalls);
        EXPECT_EQ(fsyncCalls, batchCalls);
        EXPECT_LE(batchCalls, 3u);
        EXPECT_EQ(nextOffset, kWriters * 8);

        // Verify file contents match assigned offsets byte-for-byte.
        //
        std::array<char, kWriters * 8> diskBuf{};
        ASSERT_EQ(::pread(rawFd, diskBuf.data(), diskBuf.size(), 0),
                  static_cast<ssize_t>(diskBuf.size()));
        for (size_t i = 0; i < kWriters; ++i)
        {
            ASSERT_LE(reqs[i].assignedOffset + 8, diskBuf.size());
            EXPECT_EQ(std::memcmp(diskBuf.data() + reqs[i].assignedOffset, payloads[i].data(), 8),
                      0);
        }
    });
}

TEST(CoalescerTest, KillWhilePendingUnlinksImmediatelyWithoutTouchingStack)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::Coalescer<int> coalescer;
        coop::Coordinator leaderGate(ctx);
        coop::Coordinator leaderEntered(ctx);
        coop::Coordinator f2Exited(ctx);

        std::vector<int> executedPayloads;
        auto leaderFn = [&](coop::Context* c, auto& batch)
        {
            if (batch.Front()->Data() == 100)
            {
                leaderEntered.Release(c, false);
                leaderGate.Acquire(c);
                leaderGate.Release(c, false);
            }
            for (auto* slot : batch)
            {
                executedPayloads.push_back(slot->Data());
                slot->SetStatus(slot->Data());
            }
        };

        // Start leader 1 and hold it inside leaderFn.
        //
        coop::CoalesceResult rLeader;
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            rLeader = coalescer.Execute(c, 100, leaderFn);
        }));
        leaderEntered.Acquire(ctx);
        leaderEntered.Release(ctx, false);

        // Queue three followers [1, 2, 3]; kill follower 2 while still Pending.
        //
        coop::CoalesceResult r1, r2, r3;
        coop::Context::Handle h2;
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            r1 = coalescer.ExecuteKill(c, 1, leaderFn);
        }));
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            int stackLocalValue = 2;
            r2 = coalescer.ExecuteKill(c, stackLocalValue, leaderFn);
            f2Exited.Release(c, false);
        }, &h2));
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            r3 = coalescer.ExecuteKill(c, 3, leaderFn);
        }));

        while (coalescer.Pending() < 3)
        {
            ctx->Yield(true);
        }
        EXPECT_EQ(coalescer.Pending(), 3u);

        // Kill follower 2 while leader 1 is still parked on leaderGate. Follower 2 must unlink in
        // O(1) and exit completely (unwinding its stack frame) before leader 1 resumes.
        //
        h2.Kill();
        f2Exited.Acquire(ctx);
        f2Exited.Release(ctx, false);

        EXPECT_EQ(coalescer.Pending(), 2u);
        EXPECT_FALSE(static_cast<bool>(r2));
        EXPECT_FALSE(r2.Executed());
        EXPECT_TRUE(r2.Killed());
        EXPECT_EQ(r2.Status(), -ECANCELED);

        // Release leader 1; follower 1 receives the baton and batches [1, 3] in FIFO order.
        //
        leaderGate.Release(ctx, false);
        ctx->JoinChildren();

        EXPECT_TRUE(rLeader.Executed());
        EXPECT_TRUE(rLeader.Led());
        EXPECT_EQ(rLeader.Status(), 100);

        EXPECT_TRUE(r1.Executed());
        EXPECT_TRUE(r1.Led());
        EXPECT_EQ(r1.Status(), 1);

        EXPECT_TRUE(r3.Executed());
        EXPECT_FALSE(r3.Led());
        EXPECT_EQ(r3.Status(), 3);

        ASSERT_EQ(executedPayloads.size(), 3u);
        EXPECT_EQ(executedPayloads[0], 100);
        EXPECT_EQ(executedPayloads[1], 1);
        EXPECT_EQ(executedPayloads[2], 3);
        EXPECT_FALSE(coalescer.IsBusy());
    });
}

TEST(CoalescerTest, KillDesignatedNextLeaderPassesBatonOrClearsBusy)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::Coalescer<int> coalescer;

        // Case A: [F1, F2] pending; L0 finishes and hands baton to F1, and F1 is killed in the
        // same scheduling turn before F1 resumes. F1 must forward the baton to F2.
        //
        {
            coop::Coordinator l0Entered(ctx);
            coop::Coordinator l0Gate(ctx);

            auto fn = [&](coop::Context* c, auto& batch)
            {
                if (batch.Front()->Data() == 0)
                {
                    l0Entered.Release(c, false);
                    l0Gate.Acquire(c);
                    l0Gate.Release(c, false);
                }
                for (auto* s : batch)
                {
                    s->SetStatus(s->Data() * 10);
                }
            };

            coop::Context::Handle hF1;
            coop::CoalesceResult rL0, rF1, rF2;
            coop::Coordinator l0Done(ctx);

            ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
            {
                rL0 = coalescer.Execute(c, 0, fn);
                // Immediately kill F1 right after L0 handed F1 the baton (schedule=false left F1
                // queued on m_yielded in SlotState::Leading).
                //
                hF1.Kill();
                l0Done.Release(c, false);
            }));

            l0Entered.Acquire(ctx);
            l0Entered.Release(ctx, false);

            ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
            {
                rF1 = coalescer.ExecuteKill(c, 1, fn);
            }, &hF1));
            ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
            {
                rF2 = coalescer.ExecuteKill(c, 2, fn);
            }));

            while (coalescer.Pending() < 2)
            {
                ctx->Yield(true);
            }

            l0Gate.Release(ctx, false);
            l0Done.Acquire(ctx);
            l0Done.Release(ctx, false);
            ctx->JoinChildren();

            EXPECT_TRUE(rL0.Executed());
            EXPECT_FALSE(rF1.Executed());
            EXPECT_TRUE(rF1.Killed());
            EXPECT_EQ(rF1.Status(), -ECANCELED);

            EXPECT_TRUE(rF2.Executed());
            EXPECT_TRUE(rF2.Led());
            EXPECT_EQ(rF2.Status(), 20);
            EXPECT_FALSE(coalescer.IsBusy());
        }

        // Case B: Sole pending follower F1 receives the baton and is killed before resuming -> F1
        // clears m_busy so a subsequent caller becomes leader without hanging.
        //
        {
            coop::Coordinator l0Entered(ctx);
            coop::Coordinator l0Gate(ctx);

            auto fn = [&](coop::Context* c, auto& batch)
            {
                if (batch.Front()->Data() == 0)
                {
                    l0Entered.Release(c, false);
                    l0Gate.Acquire(c);
                    l0Gate.Release(c, false);
                }
                for (auto* s : batch)
                {
                    s->SetStatus(s->Data() + 7);
                }
            };

            coop::Context::Handle hF1;
            coop::CoalesceResult rF1;

            ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
            {
                (void)coalescer.Execute(c, 0, fn);
                hF1.Kill();
            }));

            l0Entered.Acquire(ctx);
            l0Entered.Release(ctx, false);

            ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
            {
                rF1 = coalescer.ExecuteKill(c, 1, fn);
            }, &hF1));

            while (coalescer.Pending() < 1)
            {
                ctx->Yield(true);
            }

            l0Gate.Release(ctx, false);
            ctx->JoinChildren();

            EXPECT_TRUE(rF1.Killed());
            EXPECT_FALSE(coalescer.IsBusy());
            EXPECT_EQ(coalescer.Pending(), 0u);

            auto rAfter = coalescer.Execute(ctx, 5, fn);
            EXPECT_TRUE(rAfter.Executed());
            EXPECT_TRUE(rAfter.Led());
            EXPECT_EQ(rAfter.Status(), 12);
        }
    });
}

TEST(CoalescerTest, KillAfterAdoptionDrainsCompletionBeforeStackUnwind)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        struct StackBufferReq
        {
            char const* input;
            size_t      len;
            uint32_t*   checksumOut;
        };

        coop::Coalescer<StackBufferReq> coalescer;
        coop::Coordinator batch1Entered(ctx);
        coop::Coordinator batch1Gate(ctx);
        coop::Coordinator batch2Adopted(ctx);
        coop::Coordinator batch2Gate(ctx);

        auto leaderFn = [&](coop::Context* c, auto& batch)
        {
            if (batch.Front()->Data().len == 0)
            {
                batch1Entered.Release(c, false);
                batch1Gate.Acquire(c);
                batch1Gate.Release(c, false);
                return;
            }

            // Batch 2 has now adopted F2's stack-resident Slot and stack buffer pointers. Suspend
            // before dereferencing them so the test can kill F2 mid-batch.
            //
            EXPECT_EQ(batch.Size(), 2u);
            batch2Adopted.Release(c, false);
            batch2Gate.Acquire(c);
            batch2Gate.Release(c, false);

            for (auto* slot : batch)
            {
                auto const& req = slot->Data();
                uint32_t sum = 0;
                for (size_t i = 0; i < req.len; ++i)
                {
                    sum += static_cast<uint8_t>(req.input[i]);
                }
                *req.checksumOut = sum;
                slot->SetStatus(static_cast<int>(sum));
            }
        };

        // Batch 1 holds the coalescer so F1 and F2 queue together for Batch 2.
        //
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            uint32_t dummy = 0;
            (void)coalescer.Execute(c, StackBufferReq{nullptr, 0, &dummy}, leaderFn);
        }));
        batch1Entered.Acquire(ctx);
        batch1Entered.Release(ctx, false);

        coop::CoalesceResult rF1, rF2;
        bool f2Unwound = false;
        bool f2SawKillOnContext = false;
        uint32_t f2ObservedChecksum = 0;
        coop::Context::Handle hF2;

        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            char stackBuf[16];
            std::memset(stackBuf, 3, sizeof(stackBuf));
            uint32_t stackChecksum = 0;
            rF1 = coalescer.ExecuteKill(c, StackBufferReq{stackBuf, sizeof(stackBuf), &stackChecksum},
                                        leaderFn);
            EXPECT_EQ(stackChecksum, 48u);
        }));

        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            // All buffers and output targets live directly on F2's stack frame. If ExecuteKill
            // unwound on kill while Adopted, Batch 2's leader would UAF this stack memory.
            //
            char stackBuf[32];
            std::memset(stackBuf, 5, sizeof(stackBuf));
            uint32_t stackChecksum = 0;
            rF2 = coalescer.ExecuteKill(c, StackBufferReq{stackBuf, sizeof(stackBuf), &stackChecksum},
                                        leaderFn);
            f2ObservedChecksum = stackChecksum;
            f2SawKillOnContext = c->IsKilled();
            f2Unwound = true;
        }, &hF2));

        while (coalescer.Pending() < 2)
        {
            ctx->Yield(true);
        }

        // Release Batch 1 -> F1 wakes and adopts F2 into Batch 2, then parks on batch2Gate.
        //
        batch1Gate.Release(ctx, false);
        batch2Adopted.Acquire(ctx);
        batch2Adopted.Release(ctx, false);
        EXPECT_EQ(coalescer.Pending(), 0u);

        // Kill F2 AFTER adoption while Batch 2 is mid-flight, and yield repeatedly to give F2
        // every opportunity to run its kill wakeup and enter its unconditional m_done drain.
        //
        hF2.Kill();
        for (int i = 0; i < 16; ++i)
        {
            ctx->Yield(true);
        }
        EXPECT_FALSE(f2Unwound);

        // Now let Batch 2 touch F2's stack buffers, write stackChecksum, and finish.
        //
        batch2Gate.Release(ctx, false);
        ctx->JoinChildren();

        EXPECT_TRUE(f2Unwound);
        EXPECT_TRUE(f2SawKillOnContext);
        EXPECT_EQ(f2ObservedChecksum, 160u);
        EXPECT_TRUE(rF2.Executed());
        EXPECT_FALSE(rF2.Killed());
        EXPECT_FALSE(rF2.Led());
        EXPECT_EQ(rF2.Status(), 160);

        EXPECT_TRUE(rF1.Executed());
        EXPECT_TRUE(rF1.Led());
        EXPECT_EQ(rF1.Status(), 48);
    });
}

TEST(CoalescerTest, UnconditionalExecuteWorksOnKilledContextAndReusedSlot)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::Coalescer<int> coalescer;
        coop::Coordinator gate(ctx);
        coop::Coordinator entered(ctx);

        auto fn = [&](coop::Context* c, auto& batch)
        {
            if (batch.Front()->Data() == -1)
            {
                entered.Release(c, false);
                gate.Acquire(c);
                gate.Release(c, false);
            }
            for (auto* s : batch)
            {
                s->SetStatus(s->Data() + 1000);
            }
        };

        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            (void)coalescer.Execute(c, -1, fn);
        }));
        entered.Acquire(ctx);
        entered.Release(ctx, false);

        // Spawn a child that kills itself first (simulating sacred RAII teardown cleanup on an
        // already-killed context) and then executes through the Coalescer both as follower and as
        // leader reusing the same stack Slot.
        //
        bool cleanupSucceeded = false;
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* c)
        {
            c->KillSelf(coop::KillCause::Kill);
            ASSERT_TRUE(c->IsKilled());

            // Kill-aware ExecuteKill rejects immediately at entry when already killed.
            //
            auto rejected = coalescer.ExecuteKill(c, 7, fn);
            EXPECT_TRUE(rejected.Killed());
            EXPECT_FALSE(rejected.Executed());

            // Unconditional Execute still runs cleanly as a follower and later as a leader on the
            // same reused Slot.
            //
            coop::Coalescer<int>::Slot reusableSlot(42);
            auto asFollower = coalescer.Execute(c, reusableSlot, fn);
            EXPECT_TRUE(asFollower.Executed());
            EXPECT_EQ(asFollower.Status(), 1042);

            reusableSlot.Data() = 58;
            auto asLeader = coalescer.Execute(c, reusableSlot, fn);
            EXPECT_TRUE(asLeader.Executed());
            EXPECT_TRUE(asLeader.Led());
            EXPECT_EQ(asLeader.Status(), 1058);
            cleanupSucceeded = true;
        }));

        while (coalescer.Pending() < 1)
        {
            ctx->Yield(true);
        }
        gate.Release(ctx, false);
        ctx->JoinChildren();

        EXPECT_TRUE(cleanupSucceeded);
        EXPECT_FALSE(coalescer.IsBusy());
    });
}

TEST(CoalescerTest, AdversarialMultiWaveContentionWithRandomKills)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        struct WaveReq
        {
            uint64_t value;
            uint64_t batchSeq{0};
        };

        coop::Coalescer<WaveReq*> coalescer;
        uint64_t committedSum = 0;
        uint64_t batchSeq = 0;

        auto applyBatch = [&](coop::Context* leaderCtx, auto& batch)
        {
            uint64_t const seq = ++batchSeq;
            leaderCtx->SchedulingCheckpoint();
            leaderCtx->Yield(true);
            leaderCtx->SchedulingCheckpoint();

            for (auto* slot : batch)
            {
                committedSum += slot->Data()->value;
                slot->Data()->batchSeq = seq;
                slot->SetStatus(static_cast<int>(batch.Size()));
            }
        };

        constexpr size_t kWorkers = 20;
        constexpr size_t kRounds = 8;

        for (size_t round = 0; round < kRounds; ++round)
        {
            std::array<coop::Context::Handle, kWorkers> handles{};
            std::array<coop::CoalesceResult, kWorkers> results{};
            std::array<uint64_t, kWorkers> observedValue{};

            for (size_t i = 0; i < kWorkers; ++i)
            {
                uint64_t const val = (i + 1) + round * 100;
                bool const useKillAware = (i % 2 == 1);
                ASSERT_TRUE(ctx->GetCooperator()->Spawn([&, i, val, useKillAware](coop::Context* c)
                {
                    // Request lies directly on the worker's stack frame so ASan catches any stale
                    // access after a killed worker unwinds.
                    //
                    WaveReq localReq{.value = val};
                    c->SchedulingCheckpoint();
                    if (useKillAware)
                    {
                        results[i] = coalescer.ExecuteKill(c, &localReq, applyBatch);
                    }
                    else
                    {
                        results[i] = coalescer.Execute(c, &localReq, applyBatch);
                    }
                    if (results[i].Executed())
                    {
                        EXPECT_GT(localReq.batchSeq, 0u);
                        observedValue[i] = localReq.value;
                    }
                }, &handles[i]));
            }

            // Interleave yields and kill a shifting subset of kill-aware workers at varied points
            // (some still Pending, some holding the baton, some already Adopted).
            //
            for (size_t step = 0; step < (round % 4); ++step)
            {
                ctx->Yield(true);
            }
            for (size_t i = 1; i < kWorkers; i += 4)
            {
                size_t const target = (i + round * 2) % kWorkers;
                if (target % 2 == 1 && handles[target])
                {
                    handles[target].Kill();
                }
                ctx->SchedulingCheckpoint();
            }

            ctx->JoinChildren();
            EXPECT_FALSE(coalescer.IsBusy());
            EXPECT_EQ(coalescer.Pending(), 0u);

            for (size_t i = 0; i < kWorkers; ++i)
            {
                if (i % 2 == 0)
                {
                    EXPECT_TRUE(results[i].Executed());
                    EXPECT_GT(results[i].Status(), 0);
                }
                else if (results[i].Executed())
                {
                    EXPECT_FALSE(results[i].Killed());
                    EXPECT_GT(results[i].Status(), 0);
                }
                else
                {
                    EXPECT_TRUE(results[i].Killed());
                    EXPECT_EQ(results[i].Status(), -ECANCELED);
                }
            }
        }

        EXPECT_GT(committedSum, 0u);
        EXPECT_GT(batchSeq, 0u);
    });
}
