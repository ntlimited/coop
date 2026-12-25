#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include "coop/cooperator.h"
#include "coop/coordinate_with.h"
#include "coop/coordinator.h"
#include "coop/self.h"
#include "coop/stall_detector.h"
#include "coop/thread.h"
#include "coop/time/now.h"
#include "coop/time/sleep.h"
#include "coop/io/descriptor.h"
#include "coop/io/handle.h"
#include "coop/io/recv.h"
#include "coop/io/send.h"
#include "coop/perf/counters.h"
#include "coop/perf/flight_recorder.h"
#include "coop/perf/patch.h"
#include "coop/work/grid.h"

#include "test_helpers.h"

#if COOP_PERF_MODE == 1

TEST(PerfTest, AlwaysOnCounters)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        auto& perf = ctx->GetCooperator()->GetPerfCounters();

        // Our context was spawned via EnterContext (from Submit path), which increments
        // ContextSpawn but not ContextResume. Verify spawn was counted.
        //
        EXPECT_GT(perf.Get(coop::perf::Counter::ContextSpawn), 0u);

        // Yield to generate ContextResume and scheduler loop activity.
        //
        ctx->Yield();
        ctx->Yield();

        EXPECT_GT(perf.Get(coop::perf::Counter::ContextResume), 0u);
        EXPECT_GT(perf.Get(coop::perf::Counter::PollCycle), 0u);
        EXPECT_GT(perf.Get(coop::perf::Counter::SchedulerLoop), 0u);
        EXPECT_GT(perf.Get(coop::perf::Counter::ContextYield), 0u);
    });
}

#elif COOP_PERF_MODE == 2

TEST(PerfTest, DynamicPatchToggle)
{
    // Before enabling, probe count should be discoverable but counters should be zero.
    //
    EXPECT_GT(coop::perf::ProbeCount(), 0u);
    EXPECT_FALSE(coop::perf::IsEnabled());

    test::RunInCooperator([](coop::Context* ctx)
    {
        auto& perf = ctx->GetCooperator()->GetPerfCounters();

        // Probes are disabled — counters should be zero despite scheduler activity.
        //
        EXPECT_EQ(perf.Get(coop::perf::Counter::ContextResume), 0u);

        // Enable probes at runtime.
        //
        coop::perf::Enable();
        EXPECT_TRUE(coop::perf::IsEnabled());

        // Yield to generate some counter activity.
        //
        ctx->Yield();
        ctx->Yield();
        ctx->Yield();

        EXPECT_GT(perf.Get(coop::perf::Counter::ContextResume), 0u);
        EXPECT_GT(perf.Get(coop::perf::Counter::ContextYield), 0u);
        EXPECT_GT(perf.Get(coop::perf::Counter::PollCycle), 0u);
        EXPECT_GT(perf.Get(coop::perf::Counter::SchedulerLoop), 0u);

        // Disable probes and verify counters stop incrementing.
        //
        uint64_t resumesBefore = perf.Get(coop::perf::Counter::ContextResume);
        coop::perf::Disable();

        ctx->Yield();
        ctx->Yield();

        EXPECT_EQ(perf.Get(coop::perf::Counter::ContextResume), resumesBefore);
    });
}

TEST(PerfTest, FamilySelectiveEnable)
{
    // Enable only Scheduler family — IO counters should remain zero.
    //
    coop::perf::Disable();
    EXPECT_FALSE(coop::perf::IsEnabled());

    test::RunInCooperator([](coop::Context* ctx)
    {
        auto& perf = ctx->GetCooperator()->GetPerfCounters();
        perf.Reset();

        // Enable only Scheduler family.
        //
        coop::perf::Enable(coop::perf::Family::Scheduler);
        EXPECT_TRUE(coop::perf::IsEnabled());
        EXPECT_TRUE(coop::perf::HasFamily(
            coop::perf::EnabledFamilies(), coop::perf::Family::Scheduler));
        EXPECT_FALSE(coop::perf::HasFamily(
            coop::perf::EnabledFamilies(), coop::perf::Family::IO));

        ctx->Yield();
        ctx->Yield();

        // Scheduler counters should fire.
        //
        EXPECT_GT(perf.Get(coop::perf::Counter::ContextResume), 0u);
        EXPECT_GT(perf.Get(coop::perf::Counter::ContextYield), 0u);

        // IO counters should not fire (PollCycle is IO family).
        //
        EXPECT_EQ(perf.Get(coop::perf::Counter::PollCycle), 0u);
        EXPECT_EQ(perf.Get(coop::perf::Counter::PollSubmit), 0u);

        // Now additionally enable IO.
        //
        coop::perf::Enable(coop::perf::Family::IO);
        EXPECT_TRUE(coop::perf::HasFamily(
            coop::perf::EnabledFamilies(), coop::perf::Family::IO));

        ctx->Yield();

        EXPECT_GT(perf.Get(coop::perf::Counter::PollCycle), 0u);

        // Disable just Scheduler — IO should continue.
        //
        uint64_t pollBefore = perf.Get(coop::perf::Counter::PollCycle);
        uint64_t resumeBefore = perf.Get(coop::perf::Counter::ContextResume);
        coop::perf::Disable(coop::perf::Family::Scheduler);

        ctx->Yield();

        EXPECT_EQ(perf.Get(coop::perf::Counter::ContextResume), resumeBefore);
        EXPECT_GT(perf.Get(coop::perf::Counter::PollCycle), pollBefore);

        coop::perf::Disable();
    });
}

TEST(PerfTest, SetFamilies)
{
    coop::perf::Disable();

    test::RunInCooperator([](coop::Context* ctx)
    {
        auto& perf = ctx->GetCooperator()->GetPerfCounters();
        perf.Reset();

        // SetFamilies atomically replaces the enabled mask.
        //
        coop::perf::SetFamilies(
            coop::perf::Family::Scheduler | coop::perf::Family::IO);
        EXPECT_TRUE(coop::perf::HasFamily(
            coop::perf::EnabledFamilies(), coop::perf::Family::Scheduler));
        EXPECT_TRUE(coop::perf::HasFamily(
            coop::perf::EnabledFamilies(), coop::perf::Family::IO));

        ctx->Yield();

        EXPECT_GT(perf.Get(coop::perf::Counter::ContextResume), 0u);
        EXPECT_GT(perf.Get(coop::perf::Counter::PollCycle), 0u);

        // Switch to IO-only.
        //
        uint64_t resumeBefore = perf.Get(coop::perf::Counter::ContextResume);
        coop::perf::SetFamilies(coop::perf::Family::IO);

        ctx->Yield();

        EXPECT_EQ(perf.Get(coop::perf::Counter::ContextResume), resumeBefore);
        EXPECT_FALSE(coop::perf::HasFamily(
            coop::perf::EnabledFamilies(), coop::perf::Family::Scheduler));

        coop::perf::Disable();
    });
}

#else

TEST(PerfTest, DisabledMode)
{
    // In disabled mode, PerfCounters is an empty struct. Just verify it compiles.
    //
    test::RunInCooperator([](coop::Context* ctx)
    {
        auto& perf = ctx->GetCooperator()->GetPerfCounters();
        (void)perf;
        SUCCEED();
    });
}

#endif

// ---- Counter family infrastructure tests (mode-independent) ----

TEST(PerfTest, CounterFamilyMapping)
{
    using C = coop::perf::Counter;
    using F = coop::perf::Family;

    // Spot-check representative counters from each family.
    //
    EXPECT_EQ(coop::perf::CounterFamily(C::SchedulerLoop), F::Scheduler);
    EXPECT_EQ(coop::perf::CounterFamily(C::ContextResume), F::Scheduler);
    EXPECT_EQ(coop::perf::CounterFamily(C::IoSubmit), F::IO);
    EXPECT_EQ(coop::perf::CounterFamily(C::PollCqe), F::IO);
    EXPECT_EQ(coop::perf::CounterFamily(C::EpochAdvance), F::Epoch);
    EXPECT_EQ(coop::perf::CounterFamily(C::DrainReclaimed), F::Epoch);
}

TEST(PerfTest, FamilyNames)
{
    using F = coop::perf::Family;
    EXPECT_STREQ(coop::perf::FamilyName(F::Scheduler), "scheduler");
    EXPECT_STREQ(coop::perf::FamilyName(F::IO), "io");
    EXPECT_STREQ(coop::perf::FamilyName(F::Epoch), "epoch");
}

TEST(PerfTest, CounterNames)
{
    using C = coop::perf::Counter;
    // Verify new counter names are non-null and match expected strings.
    //
    EXPECT_STREQ(coop::perf::CounterName(C::EpochAdvance), "epoch_advance");
    EXPECT_STREQ(coop::perf::CounterName(C::DrainReclaimed), "drain_reclaimed");
}

TEST(PerfTest, FamilyBitmaskOps)
{
    using F = coop::perf::Family;

    F combo = F::Scheduler | F::IO;
    EXPECT_TRUE(coop::perf::HasFamily(combo, F::Scheduler));
    EXPECT_TRUE(coop::perf::HasFamily(combo, F::IO));

    EXPECT_TRUE(coop::perf::HasFamily(F::All, F::Scheduler));
    EXPECT_TRUE(coop::perf::HasFamily(F::All, F::Epoch));
}

TEST(PerfTest, AllCountersHaveFamily)
{
    // Every counter should be assigned to a specific family (not All).
    //
    for (uint32_t i = 0; i < static_cast<uint32_t>(coop::perf::Counter::COUNT); i++)
    {
        auto c = static_cast<coop::perf::Counter>(i);
        coop::perf::Family f = coop::perf::CounterFamily(c);
        EXPECT_NE(f, coop::perf::Family::All)
            << "Counter " << coop::perf::CounterName(c) << " has no family assignment";
    }
}

// ---- Multi-cooperator tests (mode-independent) ----

TEST(PerfTest, CooperatorName)
{
    coop::CooperatorConfiguration config;
    config.SetName("test-cooperator");
    coop::Cooperator cooperator(config);
    EXPECT_STREQ(cooperator.GetName(), "test-cooperator");
}

TEST(PerfTest, CooperatorNameDefault)
{
    coop::Cooperator cooperator;
    EXPECT_STREQ(cooperator.GetName(), "");
}

TEST(PerfTest, VisitRegistryMultipleCooperators)
{
    constexpr int N = 3;
    const char* names[] = {"worker-0", "worker-1", "worker-2"};

    coop::CooperatorConfiguration configs[N];
    for (int i = 0; i < N; i++) configs[i].SetName(names[i]);
    coop::Cooperator cooperators[N] = {
        coop::Cooperator(configs[0]),
        coop::Cooperator(configs[1]),
        coop::Cooperator(configs[2]),
    };

    std::vector<std::unique_ptr<coop::Thread>> threads;
    std::atomic<int> running{0};

    for (int i = 0; i < N; i++)
    {
        threads.emplace_back(std::make_unique<coop::Thread>(&cooperators[i]));
        cooperators[i].Submit([](coop::Context* ctx, void* arg)
        {
            auto* running = static_cast<std::atomic<int>*>(arg);
            running->fetch_add(1, std::memory_order_relaxed);
            while (!ctx->IsKilled())
            {
                ctx->Yield(true);
            }
        }, &running);
    }

    while (running.load(std::memory_order_relaxed) < N)
    {
        std::this_thread::yield();
    }

    // VisitRegistry should see all N cooperators
    //
    int count = 0;
    bool foundNames[N] = {};
    coop::Cooperator::VisitRegistry([&](coop::Cooperator* co) -> bool
    {
        for (int i = 0; i < N; i++)
        {
            if (co == &cooperators[i])
            {
                foundNames[i] = true;
            }
        }
        count++;
        return true;
    });

    EXPECT_GE(count, N);
    for (int i = 0; i < N; i++)
    {
        EXPECT_TRUE(foundNames[i]) << "cooperator " << names[i] << " not found in registry";
    }

    coop::Cooperator::ShutdownAll();
    threads.clear();
    coop::Cooperator::ResetGlobalShutdown();
}

// ---- FlightRecorder tests ----

namespace
{

struct FlightRecorderScopeGuard
{
    FlightRecorderScopeGuard()
    {
        coop::perf::FlightRecorder::DisableAutoTrigger();
        coop::perf::FlightRecorder::Disarm();
        coop::perf::FlightRecorder::Reset();
    }

    ~FlightRecorderScopeGuard()
    {
        coop::perf::FlightRecorder::DisableAutoTrigger();
        coop::perf::FlightRecorder::Disarm();
        coop::perf::FlightRecorder::Reset();
    }
};

bool HasEventKind(const std::vector<coop::perf::FlightEvent>& events,
                  coop::perf::FlightEventKind kind)
{
    for (const auto& ev : events)
    {
        if (ev.kind == kind)
        {
            return true;
        }
    }
    return false;
}

} // end anonymous namespace

TEST(FlightRecorderTest, EventLayoutAndKindNames)
{
    using coop::perf::FlightEvent;
    using coop::perf::FlightEventKind;
    using coop::perf::FlightEventKindName;

    static_assert(sizeof(FlightEvent) == 32);
    static_assert(alignof(FlightEvent) <= 32);
    EXPECT_EQ(sizeof(FlightEvent), 32u);
    EXPECT_LE(alignof(FlightEvent), 32u);

    EXPECT_STREQ(FlightEventKindName(FlightEventKind::ContextResume), "ctx_resume");
    EXPECT_STREQ(FlightEventKindName(FlightEventKind::ContextYield), "ctx_yield");
    EXPECT_STREQ(FlightEventKindName(FlightEventKind::ContextBlock), "ctx_block");
    EXPECT_STREQ(FlightEventKindName(FlightEventKind::ContextUnblock), "ctx_unblock");
    EXPECT_STREQ(FlightEventKindName(FlightEventKind::ContextKill), "ctx_kill");
    EXPECT_STREQ(FlightEventKindName(FlightEventKind::UringSubmit), "uring_submit");
    EXPECT_STREQ(FlightEventKindName(FlightEventKind::UringCqe), "uring_cqe");
    EXPECT_STREQ(FlightEventKindName(FlightEventKind::SubmissionDrain), "submission_drain");
    EXPECT_STREQ(FlightEventKindName(FlightEventKind::GridSteal), "grid_steal");
    EXPECT_STREQ(FlightEventKindName(FlightEventKind::StallDetected), "stall_detected");
    EXPECT_STREQ(FlightEventKindName(FlightEventKind::UserMarker), "user_marker");
}

TEST(FlightRecorderTest, RingSeqlockWrapAroundAndTearRejection)
{
    coop::perf::FlightRing ring;
    EXPECT_FALSE(ring.IsAllocated());

    constexpr uint64_t kTotalWrites = 2600; // > 2.5x 1024-entry ring capacity
    for (uint64_t i = 0; i < kTotalWrites; ++i)
    {
        coop::perf::FlightEvent ev{};
        ev.tsc = 1000 + i * 10;
        ev.contextId = static_cast<uintptr_t>(0x10000 + i);
        ev.arg0 = i;
        ev.arg1 = static_cast<uint32_t>(i ^ 0xA5A5U);
        ev.cooperatorId = 3;
        ev.kind = coop::perf::FlightEventKind::UserMarker;
        ev.flags = 0;
        ring.Record(ev);
    }

    EXPECT_TRUE(ring.IsAllocated());
    EXPECT_EQ(ring.TotalRecorded(), kTotalWrites);

    std::vector<coop::perf::FlightEvent> snap;
    const size_t count = ring.AppendSnapshot(snap);
    ASSERT_EQ(count, coop::perf::FlightRing::kCapacity);
    ASSERT_EQ(snap.size(), coop::perf::FlightRing::kCapacity);

    const uint64_t expectedStart = kTotalWrites - coop::perf::FlightRing::kCapacity;
    for (size_t i = 0; i < snap.size(); ++i)
    {
        const uint64_t expectedIdx = expectedStart + i;
        EXPECT_EQ(snap[i].arg0, expectedIdx);
        EXPECT_EQ(snap[i].tsc, 1000 + expectedIdx * 10);
        EXPECT_EQ(snap[i].arg1, static_cast<uint32_t>(expectedIdx ^ 0xA5A5U));
        EXPECT_EQ(snap[i].cooperatorId, 3u);
    }

    // Deterministically pause a new write mid-overwrite and verify both the in-progress ticket
    // and the lapped ticket occupying the same slot are rejected cleanly (never torn).
    //
    const uint64_t lappedTicket = kTotalWrites - coop::perf::FlightRing::kCapacity;
    coop::perf::FlightEvent beforeOverwrite{};
    ASSERT_TRUE(ring.TryReadTicket(lappedTicket, beforeOverwrite));
    EXPECT_EQ(beforeOverwrite.arg0, lappedTicket);

    coop::perf::FlightEvent incoming{};
    incoming.tsc = 9999999;
    incoming.contextId = 0xDEADBEEF;
    incoming.arg0 = 0xFEEDFACECAFEBEEFULL;
    incoming.arg1 = 77;
    incoming.cooperatorId = 3;
    incoming.kind = coop::perf::FlightEventKind::UserMarker;

    const uint64_t newTicket = ring.BeginRecord();
    EXPECT_EQ(newTicket, kTotalWrites);
    ring.StoreRecordWords(newTicket, incoming, 2); // half-written slot

    coop::perf::FlightEvent probe{};
    EXPECT_FALSE(ring.TryReadTicket(lappedTicket, probe));
    EXPECT_FALSE(ring.TryReadTicket(newTicket, probe));

    ring.StoreRecordWords(newTicket, incoming, 4);
    ring.EndRecord(newTicket);

    EXPECT_FALSE(ring.TryReadTicket(lappedTicket, probe));
    ASSERT_TRUE(ring.TryReadTicket(newTicket, probe));
    EXPECT_EQ(probe.arg0, 0xFEEDFACECAFEBEEFULL);
    EXPECT_EQ(probe.arg1, 77u);

    // Session Reset excludes prior records without disturbing subsequent writes.
    //
    ring.Reset();
    EXPECT_EQ(ring.TotalRecorded(), 0u);
    std::vector<coop::perf::FlightEvent> emptySnap;
    EXPECT_EQ(ring.AppendSnapshot(emptySnap), 0u);
}

#if COOP_PERF_MODE > 0

TEST(FlightRecorderTest, ArmDisarmAndRuntimeEdges)
{
    FlightRecorderScopeGuard guard;
    EXPECT_FALSE(coop::perf::FlightRecorder::IsArmed());

    test::RunInCooperator([](coop::Context* ctx)
    {
        // Disarmed: neither scheduler yields nor user markers should record anything.
        //
        COOP_FLIGHT_RECORD(coop::perf::FlightEventKind::UserMarker, 111, 1);
        ctx->Yield(true);
        ctx->Yield(true);
        EXPECT_EQ(coop::perf::FlightRecorder::TotalRecorded(), 0u);
        EXPECT_TRUE(coop::perf::FlightRecorder::Snapshot().empty());

        // Arm at runtime and exercise scheduler, io_uring, kill, and user marker edges.
        //
        coop::perf::FlightRecorder::Arm();
        EXPECT_TRUE(coop::perf::FlightRecorder::IsArmed());

        COOP_FLIGHT_RECORD(coop::perf::FlightEventKind::UserMarker, 0xCAFEBABEULL, 42);
        ctx->Yield(true);

        // Drive io_uring submit + block + CQE + unblock via a short sleep.
        //
        coop::time::Sleep(ctx, std::chrono::milliseconds(2));

        // Spawn and explicitly kill a parked child context.
        //
        coop::Context::Handle childHandle;
        ctx->GetCooperator()->Spawn([](coop::Context* child)
        {
            coop::Coordinator park;
            park.TryAcquire(child);
            coop::CoordinateWithKill(child, &park);
        }, &childHandle);
        ctx->Yield(true);
        childHandle.Kill(coop::KillCause::Drain);
        ctx->Yield(true);

        auto snap = coop::perf::FlightRecorder::DisarmAndSnapshot();
        EXPECT_FALSE(coop::perf::FlightRecorder::IsArmed());

        const uint64_t recordedAtDisarm = coop::perf::FlightRecorder::TotalRecorded();
        COOP_FLIGHT_RECORD(coop::perf::FlightEventKind::UserMarker, 0x9999ULL, 9);
        ctx->Yield(true);
        EXPECT_EQ(coop::perf::FlightRecorder::TotalRecorded(), recordedAtDisarm);

        ASSERT_FALSE(snap.empty());
        EXPECT_TRUE(HasEventKind(snap, coop::perf::FlightEventKind::UserMarker));
        EXPECT_TRUE(HasEventKind(snap, coop::perf::FlightEventKind::ContextResume));
        EXPECT_TRUE(HasEventKind(snap, coop::perf::FlightEventKind::ContextYield));
        EXPECT_TRUE(HasEventKind(snap, coop::perf::FlightEventKind::ContextBlock));
        EXPECT_TRUE(HasEventKind(snap, coop::perf::FlightEventKind::ContextUnblock));
        EXPECT_TRUE(HasEventKind(snap, coop::perf::FlightEventKind::UringSubmit));
        EXPECT_TRUE(HasEventKind(snap, coop::perf::FlightEventKind::UringCqe));
        EXPECT_TRUE(HasEventKind(snap, coop::perf::FlightEventKind::ContextKill));

        bool foundUserMarker = false;
        bool foundDrainKill = false;
        for (size_t i = 0; i < snap.size(); ++i)
        {
            if (i > 0)
            {
                EXPECT_LE(snap[i - 1].tsc, snap[i].tsc);
            }
            if (snap[i].kind == coop::perf::FlightEventKind::UserMarker &&
                snap[i].arg0 == 0xCAFEBABEULL && snap[i].arg1 == 42u)
            {
                foundUserMarker = true;
            }
            if (snap[i].kind == coop::perf::FlightEventKind::ContextKill &&
                snap[i].arg0 == static_cast<uint64_t>(coop::KillCause::Drain))
            {
                foundDrainKill = true;
            }
        }
        EXPECT_TRUE(foundUserMarker);
        EXPECT_TRUE(foundDrainKill);
    });
}

TEST(FlightRecorderTest, MultiCooperatorSnapshotOrderingAndGridSteal)
{
    FlightRecorderScopeGuard guard;
    coop::perf::FlightRecorder::Arm();

    constexpr int kWorkers = 3;
    coop::work::Grid grid;
    grid.Init(kWorkers);

    coop::Cooperator cooperators[kWorkers];
    std::vector<std::unique_ptr<coop::Thread>> threads;
    std::atomic<int> ready{0};
    for (int i = 0; i < kWorkers; ++i)
    {
        grid.Join(&cooperators[i]);
        threads.emplace_back(std::make_unique<coop::Thread>(&cooperators[i]));
        cooperators[i].Submit([&](coop::Context* ctx)
        {
            while (ctx->GetCooperator()->m_participation == nullptr)
            {
                ctx->Yield(true);
            }
            ready.fetch_add(1, std::memory_order_release);
        });
    }

    auto readyDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (ready.load(std::memory_order_acquire) < kWorkers &&
           std::chrono::steady_clock::now() < readyDeadline)
    {
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    ASSERT_EQ(ready.load(std::memory_order_acquire), kWorkers);

    constexpr int kTasks = 48;
    std::atomic<int> completed{0};
    cooperators[0].Submit([&](coop::Context*)
    {
        for (int i = 0; i < kTasks; ++i)
        {
            coop::Shed([&, i]()
            {
                COOP_FLIGHT_RECORD(coop::perf::FlightEventKind::UserMarker,
                                   static_cast<uint64_t>(i), 1u);
                const int64_t t0 = coop::time::MonotonicMicros();
                while (coop::time::MonotonicMicros() - t0 < 150)
                {
                    std::this_thread::yield();
                }
                completed.fetch_add(1, std::memory_order_release);
            });
        }
    });

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (completed.load(std::memory_order_acquire) < kTasks &&
           std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(completed.load(std::memory_order_acquire), kTasks);

    auto snap = coop::perf::FlightRecorder::DisarmAndSnapshot();

    for (int i = 0; i < kWorkers; ++i)
    {
        cooperators[i].Shutdown();
    }
    threads.clear();

    ASSERT_FALSE(snap.empty());
    EXPECT_TRUE(HasEventKind(snap, coop::perf::FlightEventKind::SubmissionDrain));

    std::set<uint16_t> seenCooperators;
    size_t markerCount = 0;
    for (size_t i = 0; i < snap.size(); ++i)
    {
        if (i > 0)
        {
            EXPECT_LE(snap[i - 1].tsc, snap[i].tsc);
        }
        seenCooperators.insert(snap[i].cooperatorId);
        if (snap[i].kind == coop::perf::FlightEventKind::UserMarker)
        {
            ++markerCount;
        }
    }
    EXPECT_GE(seenCooperators.size(), 2u);
    EXPECT_EQ(markerCount, static_cast<size_t>(kTasks));
    if (seenCooperators.size() >= 2u)
    {
        EXPECT_TRUE(HasEventKind(snap, coop::perf::FlightEventKind::GridSteal));
    }
}

#if COOP_PERF_MODE == 2

TEST(PerfTest, RefusesUnsafeCrossThreadAndMultiCooperatorTextPatching)
{
    coop::perf::Disable();
    ASSERT_FALSE(coop::perf::IsEnabled());

    // Case 1: 1 active cooperator running on another thread; external caller must be refused.
    //
    {
        coop::Cooperator co;
        coop::Thread worker(&co);
        std::atomic<bool> started{false};
        std::atomic<bool> stop{false};

        co.Submit([&](coop::Context* ctx)
        {
            started.store(true, std::memory_order_release);
            while (!stop.load(std::memory_order_acquire) && !ctx->IsKilled())
            {
                ctx->Yield(true);
            }
        });

        while (!started.load(std::memory_order_acquire))
        {
            std::this_thread::yield();
        }

        coop::perf::Enable();
        EXPECT_FALSE(coop::perf::IsEnabled());

        stop.store(true, std::memory_order_release);
        co.Shutdown();
    }

    // Case 2: 2 active cooperators running concurrently; patching from inside cooperator 0 must
    // also be refused while sibling cooperator 1 executes shared text pages.
    //
    {
        coop::Cooperator co0;
        coop::Cooperator co1;
        coop::Thread t0(&co0);
        coop::Thread t1(&co1);
        std::atomic<int> ready{0};
        std::atomic<bool> stop{false};

        co0.Submit([&](coop::Context* ctx)
        {
            ready.fetch_add(1, std::memory_order_release);
            while (!stop.load(std::memory_order_acquire) && !ctx->IsKilled())
            {
                ctx->Yield(true);
            }
        });
        co1.Submit([&](coop::Context* ctx)
        {
            ready.fetch_add(1, std::memory_order_release);
            while (!stop.load(std::memory_order_acquire) && !ctx->IsKilled())
            {
                ctx->Yield(true);
            }
        });

        while (ready.load(std::memory_order_acquire) < 2)
        {
            std::this_thread::yield();
        }

        bool enabledInsideMulti = true;
        co0.SubmitSync([&](coop::Context*)
        {
            coop::perf::Enable();
            enabledInsideMulti = coop::perf::IsEnabled();
        });
        EXPECT_FALSE(enabledInsideMulti);
        EXPECT_FALSE(coop::perf::IsEnabled());

        stop.store(true, std::memory_order_release);
        co0.Shutdown();
        co1.Shutdown();
    }

    // Case 3: Once all cooperators have joined (0 active), pre-launch / post-join patching works.
    //
    coop::perf::Enable(coop::perf::Family::Scheduler);
    EXPECT_TRUE(coop::perf::IsEnabled());
    coop::perf::Disable();
    EXPECT_FALSE(coop::perf::IsEnabled());
}

#endif // COOP_PERF_MODE == 2

TEST(FlightRecorderTest, LiveConcurrentArmDisarmAcrossMultipleCooperators)
{
    FlightRecorderScopeGuard guard;

    constexpr int kWorkers = 3;
    coop::Cooperator cooperators[kWorkers];
    std::vector<std::unique_ptr<coop::Thread>> threads;
    std::atomic<int> running{0};
    std::atomic<bool> stop{false};

    for (int i = 0; i < kWorkers; ++i)
    {
        threads.emplace_back(std::make_unique<coop::Thread>(&cooperators[i]));
        cooperators[i].Submit([&](coop::Context* ctx)
        {
            running.fetch_add(1, std::memory_order_release);
            uint64_t iter = 0;
            while (!stop.load(std::memory_order_relaxed) && !ctx->IsKilled())
            {
                COOP_FLIGHT_RECORD(coop::perf::FlightEventKind::UserMarker, iter++, 0);
                ctx->Yield(true);
            }
        });
    }

    while (running.load(std::memory_order_acquire) < kWorkers)
    {
        std::this_thread::yield();
    }

    std::thread toggler([&]()
    {
        for (int i = 0; i < 64; ++i)
        {
            coop::perf::FlightRecorder::Arm();
            std::this_thread::yield();
            coop::perf::FlightRecorder::Disarm();
        }
    });

    toggler.join();
    stop.store(true, std::memory_order_release);
    for (int i = 0; i < kWorkers; ++i)
    {
        cooperators[i].Shutdown();
    }
    threads.clear();

    EXPECT_FALSE(coop::perf::FlightRecorder::IsArmed());
}

TEST(FlightRecorderTest, DeadlineAutoTriggerBurstCaptureAndSelfDisarm)
{
    FlightRecorderScopeGuard guard;

    std::atomic<int> callbackCalls{0};
    std::mutex cbMutex;
    std::vector<coop::perf::FlightEvent> callbackEvents;

    coop::perf::FlightTriggerConfig cfg;
    cfg.mode = coop::perf::FlightCaptureMode::BurstOnAnomaly;
    cfg.triggerOnDeadline = true;
    cfg.captureWindowUs = 15000; // 15ms burst window
    cfg.onSnapshot = [&](std::vector<coop::perf::FlightEvent>&& snap)
    {
        {
            std::lock_guard<std::mutex> lk(cbMutex);
            callbackEvents = std::move(snap);
        }
        callbackCalls.fetch_add(1, std::memory_order_release);
    };

    coop::perf::FlightRecorder::EnableAutoTrigger(cfg);
    EXPECT_TRUE(coop::perf::FlightRecorder::IsAutoTriggerEnabled());
    EXPECT_FALSE(coop::perf::FlightRecorder::IsArmed());

    test::RunInCooperator([](coop::Context* ctx)
    {
        // Pre-deadline marker should NOT be recorded because BurstOnAnomaly stays disarmed (0 cost).
        //
        COOP_FLIGHT_RECORD(coop::perf::FlightEventKind::UserMarker, 0xBEEF0000ULL, 0);
        EXPECT_FALSE(coop::perf::FlightRecorder::IsArmed());

        // Trigger a genuine KillCause::Deadline expiration.
        //
        coop::Coordinator held;
        held.TryAcquire(ctx);
        ctx->SetDeadline(ctx->GetCooperator()->NowUs() - 1);
        auto res = coop::CoordinateWithKill(ctx, &held);
        EXPECT_TRUE(res.Killed());
        EXPECT_EQ(ctx->WhyKilled(), coop::KillCause::Deadline);

        // Immediately after deadline kill, FlightRecorder must have live-armed for the burst.
        //
        EXPECT_TRUE(coop::perf::FlightRecorder::IsArmed());
        COOP_FLIGHT_RECORD(coop::perf::FlightEventKind::UserMarker, 0xDEAD1111ULL, 7);
        ctx->Yield(true);
    });

    // Wait for the 15ms burst window to finish and self-disarm back to JMPs / false.
    //
    auto waitUntil = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while ((callbackCalls.load(std::memory_order_acquire) < 1 ||
            coop::perf::FlightRecorder::IsArmed()) &&
           std::chrono::steady_clock::now() < waitUntil)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    EXPECT_FALSE(coop::perf::FlightRecorder::IsArmed());
    EXPECT_EQ(callbackCalls.load(std::memory_order_acquire), 1);
    EXPECT_EQ(coop::perf::FlightRecorder::AnomalyCount(), 1u);
    EXPECT_EQ(coop::perf::FlightRecorder::LastTriggerReason(),
              coop::perf::FlightTriggerReason::DeadlineExceeded);

    auto retained = coop::perf::FlightRecorder::LastAnomalySnapshot();
    ASSERT_FALSE(retained.empty());
    {
        std::lock_guard<std::mutex> lk(cbMutex);
        EXPECT_EQ(retained.size(), callbackEvents.size());
    }

    bool sawPreTriggerMarker = false;
    bool sawDeadlineKill = false;
    bool sawPostTriggerMarker = false;
    for (const auto& ev : retained)
    {
        if (ev.kind == coop::perf::FlightEventKind::UserMarker && ev.arg0 == 0xBEEF0000ULL)
        {
            sawPreTriggerMarker = true;
        }
        if (ev.kind == coop::perf::FlightEventKind::ContextKill &&
            ev.arg0 == static_cast<uint64_t>(coop::KillCause::Deadline))
        {
            sawDeadlineKill = true;
        }
        if (ev.kind == coop::perf::FlightEventKind::UserMarker && ev.arg0 == 0xDEAD1111ULL)
        {
            sawPostTriggerMarker = true;
        }
    }
    EXPECT_FALSE(sawPreTriggerMarker);
    EXPECT_TRUE(sawDeadlineKill);
    EXPECT_TRUE(sawPostTriggerMarker);
}

TEST(FlightRecorderTest, RollingRingFreezeCapturesPreAnomalyHistory)
{
    FlightRecorderScopeGuard guard;

    std::atomic<int> callbackCalls{0};
    coop::perf::FlightTriggerConfig cfg;
    cfg.mode = coop::perf::FlightCaptureMode::RollingRingFreeze;
    cfg.triggerOnDeadline = true;
    cfg.freezeDisarms = true;
    cfg.onSnapshot = [&](std::vector<coop::perf::FlightEvent>&&)
    {
        callbackCalls.fetch_add(1, std::memory_order_release);
    };

    coop::perf::FlightRecorder::EnableAutoTrigger(cfg);
    EXPECT_TRUE(coop::perf::FlightRecorder::IsArmed());

    test::RunInCooperator([](coop::Context* ctx)
    {
        // Emit causal pre-anomaly breadcrumbs before the deadline expires.
        //
        COOP_FLIGHT_RECORD(coop::perf::FlightEventKind::UserMarker, 0x1111ULL, 1);
        ctx->Yield(true);
        COOP_FLIGHT_RECORD(coop::perf::FlightEventKind::UserMarker, 0x2222ULL, 2);
        ctx->Yield(true);

        coop::Coordinator held;
        held.TryAcquire(ctx);
        ctx->SetDeadline(ctx->GetCooperator()->NowUs() - 1);
        auto res = coop::CoordinateWithKill(ctx, &held);
        EXPECT_TRUE(res.Killed());

        // freezeDisarms=true disarmed probes right after freezing the pre-anomaly ring.
        //
        EXPECT_FALSE(coop::perf::FlightRecorder::IsArmed());
        COOP_FLIGHT_RECORD(coop::perf::FlightEventKind::UserMarker, 0x3333ULL, 3);
    });

    EXPECT_EQ(callbackCalls.load(std::memory_order_acquire), 1);
    EXPECT_EQ(coop::perf::FlightRecorder::AnomalyCount(), 1u);

    const auto frozen = coop::perf::FlightRecorder::LastAnomalySnapshot();
    ASSERT_FALSE(frozen.empty());

    bool saw1 = false;
    bool saw2 = false;
    bool saw3 = false;
    bool sawDeadline = false;
    for (const auto& ev : frozen)
    {
        if (ev.kind == coop::perf::FlightEventKind::UserMarker && ev.arg0 == 0x1111ULL) saw1 = true;
        if (ev.kind == coop::perf::FlightEventKind::UserMarker && ev.arg0 == 0x2222ULL) saw2 = true;
        if (ev.kind == coop::perf::FlightEventKind::UserMarker && ev.arg0 == 0x3333ULL) saw3 = true;
        if (ev.kind == coop::perf::FlightEventKind::ContextKill &&
            ev.arg0 == static_cast<uint64_t>(coop::KillCause::Deadline))
        {
            sawDeadline = true;
        }
    }
    EXPECT_TRUE(saw1);
    EXPECT_TRUE(saw2);
    EXPECT_FALSE(saw3);
    EXPECT_TRUE(sawDeadline);
}

TEST(FlightRecorderTest, StallDetectorAutoTriggerIntegration)
{
    FlightRecorderScopeGuard guard;

    std::atomic<int> snapshots{0};
    coop::perf::FlightTriggerConfig cfg;
    cfg.mode = coop::perf::FlightCaptureMode::BurstOnAnomaly;
    cfg.triggerOnStall = true;
    cfg.captureWindowUs = 12000; // 12ms burst window
    cfg.cooldownUs = 500000;
    cfg.onSnapshot = [&](std::vector<coop::perf::FlightEvent>&&)
    {
        snapshots.fetch_add(1, std::memory_order_release);
    };

    coop::perf::FlightRecorder::EnableAutoTrigger(cfg);
    EXPECT_FALSE(coop::perf::FlightRecorder::IsArmed());

    coop::Cooperator co;
    const uint16_t expectedCoopId = co.FlightSlotId();
    coop::Thread thread(&co);

    std::atomic<int> stallHooks{0};
    coop::StallDetector detector(&co, std::chrono::milliseconds(25),
        [&](const coop::StallDetector::Report&)
        {
            stallHooks.fetch_add(1, std::memory_order_release);
        });

    uintptr_t stalledCtxId = 0;
    co.SubmitSync([&](coop::Context* ctx)
    {
        stalledCtxId = reinterpret_cast<uintptr_t>(ctx);
        ctx->SetName("flight-staller");

        const int64_t start = coop::time::MonotonicMicros();
        volatile uint64_t sink = 0;
        while (coop::time::MonotonicMicros() - start < 110000 &&
               stallHooks.load(std::memory_order_acquire) == 0)
        {
            for (int i = 0; i < 4096; ++i) sink += static_cast<uint64_t>(i);
        }

        // Emit post-stall activity once unstuck.
        //
        ctx->Yield(true);
        COOP_FLIGHT_RECORD(coop::perf::FlightEventKind::UserMarker, 0x57A11ULL, 1);
        ctx->GetCooperator()->Shutdown();
    });

    auto waitUntil = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while ((snapshots.load(std::memory_order_acquire) < 1 ||
            coop::perf::FlightRecorder::IsArmed()) &&
           std::chrono::steady_clock::now() < waitUntil)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    EXPECT_GE(stallHooks.load(std::memory_order_acquire), 1);
    EXPECT_FALSE(coop::perf::FlightRecorder::IsArmed());
    EXPECT_EQ(coop::perf::FlightRecorder::LastTriggerReason(),
              coop::perf::FlightTriggerReason::StallDetected);

    const auto snap = coop::perf::FlightRecorder::LastAnomalySnapshot();
    ASSERT_FALSE(snap.empty());

    bool foundStallEvent = false;
    for (const auto& ev : snap)
    {
        if (ev.kind == coop::perf::FlightEventKind::StallDetected)
        {
            foundStallEvent = true;
            EXPECT_EQ(ev.cooperatorId, expectedCoopId);
            EXPECT_GE(ev.arg0, 25000u);
            if (ev.contextId != 0)
            {
                EXPECT_EQ(ev.contextId, stalledCtxId);
            }
        }
    }
    EXPECT_TRUE(foundStallEvent);
}

TEST(FlightRecorderTest, EventBudgetedManualTriggerBurstSelfDisarms)
{
    FlightRecorderScopeGuard guard;

    std::atomic<int> snapshots{0};
    coop::perf::FlightTriggerConfig cfg;
    cfg.mode = coop::perf::FlightCaptureMode::BurstOnAnomaly;
    cfg.captureWindowUs = 0;      // purely event-count driven
    cfg.postTriggerEvents = 8;    // self-disarm after 8 post-trigger events
    cfg.onSnapshot = [&](std::vector<coop::perf::FlightEvent>&&)
    {
        snapshots.fetch_add(1, std::memory_order_release);
    };

    coop::perf::FlightRecorder::EnableAutoTrigger(cfg);
    EXPECT_FALSE(coop::perf::FlightRecorder::IsArmed());

    test::RunInCooperator([](coop::Context*)
    {
        coop::perf::FlightRecorder::TriggerNow(
            coop::perf::FlightTriggerReason::Manual, 0xABCDULL, 99u);
        EXPECT_TRUE(coop::perf::FlightRecorder::IsArmed());

        for (uint64_t i = 0; i < 8; ++i)
        {
            COOP_FLIGHT_RECORD(coop::perf::FlightEventKind::UserMarker, 1000 + i, 0);
        }

        // The 8th post-trigger event must synchronously complete the burst and self-disarm.
        //
        EXPECT_FALSE(coop::perf::FlightRecorder::IsArmed());
    });

    EXPECT_EQ(snapshots.load(std::memory_order_acquire), 1);
    EXPECT_EQ(coop::perf::FlightRecorder::LastTriggerReason(),
              coop::perf::FlightTriggerReason::Manual);
    const auto snap = coop::perf::FlightRecorder::LastAnomalySnapshot();
    EXPECT_EQ(snap.size(), 9u); // 1 trigger UserMarker + 8 post-trigger UserMarkers
}

#endif // COOP_PERF_MODE > 0
