#include <array>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <sys/uio.h>
#include <unistd.h>
#include <vector>

#include <benchmark/benchmark.h>

#include "coop/coalescer.h"
#include "coop/context.h"
#include "coop/cooperator.h"
#include "coop/cooperator_configuration.h"
#include "coop/coordinator.h"
#include "coop/io/descriptor.h"
#include "coop/io/read.h"
#include "coop/io/write.h"
#include "coop/io/writev.h"
#include "coop/self.h"
#include "coop/thread.h"

namespace
{

struct CoalescerBenchArgs
{
    benchmark::State*                                      m_state;
    std::function<void(coop::Context*, benchmark::State&)>* m_fn;
};

static void RunInBenchCooperator(
    benchmark::State& state,
    std::function<void(coop::Context*, benchmark::State&)> fn,
    coop::CooperatorConfiguration const& config = coop::s_defaultCooperatorConfiguration)
{
    coop::Cooperator cooperator(config);
    coop::Thread thread(&cooperator);

    CoalescerBenchArgs args{&state, &fn};
    cooperator.Submit([](coop::Context* ctx, void* arg)
    {
        auto* a = static_cast<CoalescerBenchArgs*>(arg);
        (*a->m_fn)(ctx, *a->m_state);
        ctx->GetCooperator()->Shutdown();
    }, &args);
}

} // end anonymous namespace

// ---------------------------------------------------------------------------
// Uncontended single-context fast path
// ---------------------------------------------------------------------------

// Measures the uncontended single-caller fast path of Coalescer::Execute (zero Coordinator
// acquisitions, stack-resident 1-slot BatchView).
//
static void BM_Coalescer_Uncontended(benchmark::State& state)
{
    RunInBenchCooperator(state, [](coop::Context* ctx, benchmark::State& state)
    {
        coop::Coalescer<uint64_t> coalescer;
        uint64_t accumulator = 0;

        for (auto _ : state)
        {
            auto res = coalescer.Execute(ctx, uint64_t{1}, [&](coop::Context*, auto& batch)
            {
                for (auto* slot : batch)
                {
                    accumulator += slot->Data();
                }
            });
            benchmark::DoNotOptimize(res);
        }
        benchmark::DoNotOptimize(accumulator);
        state.SetItemsProcessed(state.iterations());
    });
}
BENCHMARK(BM_Coalescer_Uncontended);

// ---------------------------------------------------------------------------
// Flat combining vs serial Coordinator under M contending contexts
// ---------------------------------------------------------------------------

// M persistent worker contexts continuously apply an update across a yield-bounded critical
// section using Coalescer flat combining. One leader services the entire accumulated cohort per
// turn while followers park once and wake in bulk.
//
static void BM_Coalescer_FlatCombine(benchmark::State& state)
{
    size_t const numWorkers = static_cast<size_t>(state.range(0));

    RunInBenchCooperator(state, [numWorkers](coop::Context* ctx, benchmark::State& state)
    {
        coop::Coalescer<uint64_t> coalescer;
        uint64_t sharedState = 0;
        uint64_t completedOps = 0;
        uint64_t batches = 0;
        bool running = false;
        bool stop = false;

        coop::Coordinator done(ctx);
        size_t activeWorkers = numWorkers - 1;

        auto combineFn = [&](coop::Context* leaderCtx, auto& batch)
        {
            ++batches;
            leaderCtx->Yield(true);
            for (auto* slot : batch)
            {
                sharedState += slot->Data();
            }
        };

        for (size_t w = 0; w < numWorkers - 1; ++w)
        {
            ctx->GetCooperator()->Spawn([&](coop::Context* worker)
            {
                coop::Coalescer<uint64_t>::Slot slot(1);
                while (!running)
                {
                    worker->Yield(true);
                }
                while (!stop)
                {
                    (void)coalescer.Execute(worker, slot, combineFn);
                    ++completedOps;
                }
                if (--activeWorkers == 0)
                {
                    done.Release(worker, false);
                }
            });
        }

        ctx->Yield(true);
        running = true;

        coop::Coalescer<uint64_t>::Slot driverSlot(1);
        for (auto _ : state)
        {
            auto res = coalescer.Execute(ctx, driverSlot, combineFn);
            benchmark::DoNotOptimize(res);
            ++completedOps;
        }

        stop = true;
        if (numWorkers > 1)
        {
            done.Acquire(ctx);
            done.Release(ctx, false);
        }
        ctx->JoinChildren();

        benchmark::DoNotOptimize(sharedState);
        state.SetItemsProcessed(static_cast<int64_t>(completedOps));
        if (batches > 0)
        {
            state.counters["avg_batch"] =
                static_cast<double>(completedOps) / static_cast<double>(batches);
        }
    });
}
BENCHMARK(BM_Coalescer_FlatCombine)->Arg(1)->Arg(4)->Arg(16)->Arg(64);

// Baseline counterpart: M persistent worker contexts serialize the same yield-bounded update
// one-by-one through an ordinary Coordinator mutex facsimile.
//
static void BM_Coalescer_SerialCoordinator(benchmark::State& state)
{
    size_t const numWorkers = static_cast<size_t>(state.range(0));

    RunInBenchCooperator(state, [numWorkers](coop::Context* ctx, benchmark::State& state)
    {
        coop::Coordinator mutex;
        uint64_t sharedState = 0;
        uint64_t completedOps = 0;
        bool running = false;
        bool stop = false;

        coop::Coordinator done(ctx);
        size_t activeWorkers = numWorkers - 1;

        for (size_t w = 0; w < numWorkers - 1; ++w)
        {
            ctx->GetCooperator()->Spawn([&](coop::Context* worker)
            {
                while (!running)
                {
                    worker->Yield(true);
                }
                while (!stop)
                {
                    mutex.Acquire(worker);
                    worker->Yield(true);
                    ++sharedState;
                    mutex.Release(worker, false);
                    ++completedOps;
                }
                if (--activeWorkers == 0)
                {
                    done.Release(worker, false);
                }
            });
        }

        ctx->Yield(true);
        running = true;

        for (auto _ : state)
        {
            mutex.Acquire(ctx);
            ctx->Yield(true);
            ++sharedState;
            mutex.Release(ctx, false);
            ++completedOps;
        }

        stop = true;
        if (numWorkers > 1)
        {
            done.Acquire(ctx);
            done.Release(ctx, false);
        }
        ctx->JoinChildren();

        benchmark::DoNotOptimize(sharedState);
        state.SetItemsProcessed(static_cast<int64_t>(completedOps));
    });
}
BENCHMARK(BM_Coalescer_SerialCoordinator)->Arg(1)->Arg(4)->Arg(16)->Arg(64);

// ---------------------------------------------------------------------------
// Group-commit io_uring Writev vs serial Coordinator io_uring Write
// ---------------------------------------------------------------------------

// M concurrent writers append 64-byte log records over io_uring through Coalescer::Execute,
// collapsing each waiting cohort into a single scatter-gather io::Writev SQE.
//
static void BM_Coalescer_GroupCommitWritev(benchmark::State& state)
{
    size_t const numWriters = static_cast<size_t>(state.range(0));

    RunInBenchCooperator(state, [numWriters](coop::Context* ctx, benchmark::State& state)
    {
        int pipeFds[2]{-1, -1};
        int const pipeRc = ::pipe2(pipeFds, O_NONBLOCK | O_CLOEXEC);
        assert(pipeRc == 0);
        (void)pipeRc;

        coop::io::Descriptor readerDesc(pipeFds[0]);
        coop::io::Descriptor writerDesc(pipeFds[1]);

        bool stopDrainer = false;
        coop::Coordinator drainerDone(ctx);
        ctx->GetCooperator()->Spawn([&](coop::Context* drainer)
        {
            std::vector<char> sink(16384, 0);
            while (!stopDrainer)
            {
                int r = coop::io::Read(readerDesc, sink.data(), sink.size());
                if (r <= 0)
                {
                    break;
                }
            }
            drainerDone.Release(drainer, false);
        });

        struct RecordSpan
        {
            char const* data;
            size_t      len;
        };

        coop::Coalescer<RecordSpan> coalescer;
        std::vector<iovec> iovScratch(128);
        uint64_t completedOps = 0;
        uint64_t writevCalls = 0;
        bool running = false;
        bool stopWriters = false;

        coop::Coordinator writersDone(ctx);
        size_t activePeers = numWriters - 1;

        auto groupWriteFn = [&](coop::Context*, auto& batch) -> int
        {
            ++writevCalls;
            size_t idx = 0;
            for (auto* slot : batch)
            {
                iovScratch[idx++] = iovec{
                    .iov_base = const_cast<char*>(slot->Data().data),
                    .iov_len = slot->Data().len,
                };
            }
            return coop::io::WritevAll(writerDesc, iovScratch.data(), static_cast<int>(idx));
        };

        alignas(64) char record[64];
        std::memset(record, 'R', sizeof(record));

        for (size_t w = 0; w < numWriters - 1; ++w)
        {
            ctx->GetCooperator()->Spawn([&](coop::Context* worker)
            {
                coop::Coalescer<RecordSpan>::Slot slot(RecordSpan{record, sizeof(record)});
                while (!running)
                {
                    worker->Yield(true);
                }
                while (!stopWriters)
                {
                    (void)coalescer.Execute(worker, slot, groupWriteFn);
                    ++completedOps;
                }
                if (--activePeers == 0)
                {
                    writersDone.Release(worker, false);
                }
            });
        }

        ctx->Yield(true);
        running = true;

        coop::Coalescer<RecordSpan>::Slot driverSlot(RecordSpan{record, sizeof(record)});
        for (auto _ : state)
        {
            auto res = coalescer.Execute(ctx, driverSlot, groupWriteFn);
            benchmark::DoNotOptimize(res);
            ++completedOps;
        }

        stopWriters = true;
        if (numWriters > 1)
        {
            writersDone.Acquire(ctx);
            writersDone.Release(ctx, false);
        }

        stopDrainer = true;
        writerDesc.Close();
        drainerDone.Acquire(ctx);
        drainerDone.Release(ctx, false);
        ctx->JoinChildren();

        state.SetItemsProcessed(static_cast<int64_t>(completedOps));
        if (writevCalls > 0)
        {
            state.counters["avg_batch"] =
                static_cast<double>(completedOps) / static_cast<double>(writevCalls);
        }
    });
}
BENCHMARK(BM_Coalescer_GroupCommitWritev)->Arg(1)->Arg(4)->Arg(16)->Arg(64)->UseRealTime();

// Serial Coordinator counterpart: M concurrent writers serialize 64-byte pipe writes one-by-one
// through an ordinary Coordinator.
//
static void BM_Coalescer_SerialWrite(benchmark::State& state)
{
    size_t const numWriters = static_cast<size_t>(state.range(0));

    RunInBenchCooperator(state, [numWriters](coop::Context* ctx, benchmark::State& state)
    {
        int pipeFds[2]{-1, -1};
        int const pipeRc = ::pipe2(pipeFds, O_NONBLOCK | O_CLOEXEC);
        assert(pipeRc == 0);
        (void)pipeRc;

        coop::io::Descriptor readerDesc(pipeFds[0]);
        coop::io::Descriptor writerDesc(pipeFds[1]);

        bool stopDrainer = false;
        coop::Coordinator drainerDone(ctx);
        ctx->GetCooperator()->Spawn([&](coop::Context* drainer)
        {
            std::vector<char> sink(16384, 0);
            while (!stopDrainer)
            {
                int r = coop::io::Read(readerDesc, sink.data(), sink.size());
                if (r <= 0)
                {
                    break;
                }
            }
            drainerDone.Release(drainer, false);
        });

        coop::Coordinator mutex;
        uint64_t completedOps = 0;
        bool running = false;
        bool stopWriters = false;

        coop::Coordinator writersDone(ctx);
        size_t activePeers = numWriters - 1;

        alignas(64) char record[64];
        std::memset(record, 'R', sizeof(record));

        for (size_t w = 0; w < numWriters - 1; ++w)
        {
            ctx->GetCooperator()->Spawn([&](coop::Context* worker)
            {
                while (!running)
                {
                    worker->Yield(true);
                }
                while (!stopWriters)
                {
                    mutex.Acquire(worker);
                    int rc = coop::io::Write(writerDesc, record, sizeof(record));
                    benchmark::DoNotOptimize(rc);
                    mutex.Release(worker, false);
                    ++completedOps;
                }
                if (--activePeers == 0)
                {
                    writersDone.Release(worker, false);
                }
            });
        }

        ctx->Yield(true);
        running = true;

        for (auto _ : state)
        {
            mutex.Acquire(ctx);
            int rc = coop::io::Write(writerDesc, record, sizeof(record));
            benchmark::DoNotOptimize(rc);
            mutex.Release(ctx, false);
            ++completedOps;
        }

        stopWriters = true;
        if (numWriters > 1)
        {
            writersDone.Acquire(ctx);
            writersDone.Release(ctx, false);
        }

        stopDrainer = true;
        writerDesc.Close();
        drainerDone.Acquire(ctx);
        drainerDone.Release(ctx, false);
        ctx->JoinChildren();

        state.SetItemsProcessed(static_cast<int64_t>(completedOps));
    });
}
BENCHMARK(BM_Coalescer_SerialWrite)->Arg(1)->Arg(4)->Arg(16)->Arg(64)->UseRealTime();
