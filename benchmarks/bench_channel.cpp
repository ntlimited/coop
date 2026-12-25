#include <benchmark/benchmark.h>

#include <atomic>
#include <functional>
#include <semaphore>
#include <thread>
#include <vector>

#include "coop/chan/channel.h"
#include "coop/chan/guarded_passage.h"
#include "coop/chan/passage.h"
#include "coop/context.h"
#include "coop/cooperator.h"
#include "coop/coordinator.h"
#include "coop/dispatch.h"
#include "coop/self.h"
#include "coop/thread.h"

// ---------------------------------------------------------------------------
// Helper: run a benchmark body inside a cooperator
// ---------------------------------------------------------------------------

static void RunBenchmark(benchmark::State& state,
    std::function<void(coop::Context*, benchmark::State&)> fn)
{
    coop::Cooperator cooperator;
    coop::Thread t(&cooperator);

    struct Args
    {
        benchmark::State* state;
        std::function<void(coop::Context*, benchmark::State&)>* fn;
    } args { &state, &fn };

    cooperator.Submit([](coop::Context* ctx, void* arg)
    {
        auto* a = static_cast<Args*>(arg);
        (*a->fn)(ctx, *a->state);
        ctx->GetCooperator()->Shutdown();
    }, &args);
}

// ---------------------------------------------------------------------------
// BM_Channel_Uncontended — TrySend + TryRecv in the same context
// ---------------------------------------------------------------------------
//
// No blocking, no coordinator acquisition on the hot path (channel never becomes
// full or empty from the scheduler's perspective). Measures the ring buffer
// mechanics: m_size check, head/tail update, and the conditional coordinator
// management that doesn't fire.
//
static void BM_Channel_Uncontended(benchmark::State& state)
{
    RunBenchmark(state, [](coop::Context* ctx, benchmark::State& state)
    {
        constexpr int CAP = 64;
        int buf[CAP];
        coop::chan::Channel<int> ch(ctx, buf, CAP);

        for (auto _ : state)
        {
            ch.TrySend(1);
            int v;
            ch.TryRecv(v);
            benchmark::DoNotOptimize(v);
        }
    });
}
BENCHMARK(BM_Channel_Uncontended);

// ---------------------------------------------------------------------------
// BM_Channel_PingPong — blocking send/recv between two contexts
// ---------------------------------------------------------------------------
//
// Capacity-1 channel so every Send blocks until the receiver consumes, and
// every Recv blocks until the sender produces. Each iteration = 2 context
// switches. Directly comparable to BM_PingPong_Raw in bench_coordinator.cpp —
// the gap is the channel layer's overhead on the blocking path.
//
static void BM_Channel_PingPong(benchmark::State& state)
{
    RunBenchmark(state, [](coop::Context* ctx, benchmark::State& state)
    {
        int buf[1];
        coop::chan::Channel<int> ch(ctx, buf, 1);

        bool done = false;

        ctx->GetCooperator()->Spawn([&](coop::Context*)
        {
            int v;
            while (!done)
            {
                if (!ch.Recv(v)) break;
                benchmark::DoNotOptimize(v);
            }
        });

        for (auto _ : state)
        {
            ch.Send(1);
        }

        done = true;
        ch.Shutdown();
    });
}
BENCHMARK(BM_Channel_PingPong);

// ---------------------------------------------------------------------------
// BM_Channel_Throughput — items/sec vs buffer depth
// ---------------------------------------------------------------------------
//
// One producer and one consumer, both running for the duration of the
// benchmark. Measures how buffer depth trades off against context-switch
// frequency: a depth-1 channel switches on every item; deeper buffers allow
// the producer to fill ahead and amortize switch cost across a batch.
//
// SetItemsProcessed lets Google Benchmark report items/sec directly so runs
// with different iteration counts remain comparable.
//
static void BM_Channel_Throughput(benchmark::State& state)
{
    RunBenchmark(state, [](coop::Context* ctx, benchmark::State& state)
    {
        const int cap = static_cast<int>(state.range(0));
        std::vector<int> buf(cap);
        coop::chan::Channel<int> ch(ctx, buf.data(), cap);

        // Fixed batch per outer iteration — large enough that the benchmark
        // loop overhead is negligible compared to the transfer work.
        //
        constexpr int BATCH = 4096;
        int64_t totalItems = 0;

        ctx->GetCooperator()->Spawn([&](coop::Context*)
        {
            while (true)
            {
                for (int i = 0; i < BATCH; i++)
                {
                    if (!ch.Send(i)) return;
                }
            }
        });

        for (auto _ : state)
        {
            for (int i = 0; i < BATCH; i++)
            {
                int v;
                ch.Recv(v);
                benchmark::DoNotOptimize(v);
            }
            totalItems += BATCH;
        }

        ch.Shutdown();
        state.SetItemsProcessed(totalItems);
    });
}
BENCHMARK(BM_Channel_Throughput)->Arg(1)->Arg(2)->Arg(4)->Arg(8)->Arg(16)->Arg(64);

// ---------------------------------------------------------------------------
// BM_Channel_Throughput_NProducers — throughput vs buffer depth with N producers
// ---------------------------------------------------------------------------
//
// With one producer and one consumer the throughput benchmark above is flat:
// schedule=true on every coordinator release means the consumer and producer
// alternate item-by-item regardless of buffer size. Buffer depth only helps
// when multiple producers can race ahead filling the channel concurrently
// while the consumer drains.
//
// This benchmark fixes buffer depth at 64 and sweeps producer count to show
// where multi-producer contention begins to benefit from a shared buffer.
//
static void BM_Channel_Throughput_NProducers(benchmark::State& state)
{
    RunBenchmark(state, [](coop::Context* ctx, benchmark::State& state)
    {
        const int nProducers = static_cast<int>(state.range(0));
        constexpr int CAP = 64;
        int buf[CAP];
        coop::chan::Channel<int> ch(ctx, buf, CAP);

        constexpr int BATCH = 4096;
        int64_t totalItems = 0;

        for (int p = 0; p < nProducers; p++)
        {
            ctx->GetCooperator()->Spawn([&](coop::Context*)
            {
                while (true)
                {
                    for (int i = 0; i < BATCH; i++)
                    {
                        if (!ch.Send(i)) return;
                    }
                }
            });
        }

        for (auto _ : state)
        {
            for (int i = 0; i < BATCH; i++)
            {
                int v;
                ch.Recv(v);
                benchmark::DoNotOptimize(v);
            }
            totalItems += BATCH;
        }

        ch.Shutdown();
        state.SetItemsProcessed(totalItems);
    });
}
BENCHMARK(BM_Channel_Throughput_NProducers)->Arg(1)->Arg(2)->Arg(4)->Arg(8);

// ---------------------------------------------------------------------------
// BM_Channel_SendAll_Drain — batch throughput vs buffer depth
// ---------------------------------------------------------------------------
//
// One producer calls SendAll(batch, BATCH), one consumer calls Drain(buf, BATCH).
// Unlike BM_Channel_Throughput which switches per-item, SendAll defers m_recv
// wakeup until the batch is complete (schedule=false on intermediate releases),
// and Drain defers m_send wakeup (schedule=false too). The result is that
// deeper buffers allow larger fills between switches, producing a real curve
// rather than the flat line seen with individual Send/Recv calls.
//
static void BM_Channel_SendAll_Drain(benchmark::State& state)
{
    RunBenchmark(state, [](coop::Context* ctx, benchmark::State& state)
    {
        const int cap = static_cast<int>(state.range(0));
        std::vector<int> buf(cap);
        coop::chan::Channel<int> ch(ctx, buf.data(), cap);

        constexpr int BATCH = 4096;
        std::vector<int> sendBuf(BATCH);
        std::vector<int> recvBuf(BATCH);
        int64_t totalItems = 0;

        ctx->GetCooperator()->Spawn([&](coop::Context*)
        {
            while (true)
            {
                if (!ch.SendAll(sendBuf.data(), BATCH)) return;
            }
        });

        for (auto _ : state)
        {
            size_t drained = 0;
            while (drained < BATCH)
            {
                size_t n = ch.Drain(recvBuf.data() + drained, BATCH - drained);
                benchmark::DoNotOptimize(n);
                if (n == 0)
                {
                    int v;
                    ch.Recv(v);
                    recvBuf[drained++] = v;
                }
                else
                {
                    drained += n;
                }
            }
            totalItems += BATCH;
        }

        ch.Shutdown();
        state.SetItemsProcessed(totalItems);
    });
}
BENCHMARK(BM_Channel_SendAll_Drain)->Arg(1)->Arg(2)->Arg(4)->Arg(8)->Arg(16)->Arg(64);

// ---------------------------------------------------------------------------
// Pipeline benchmarks — multi-stage channel chains
// ---------------------------------------------------------------------------
//
// Each stage spawns a context that loops on Drain+transform+SendAll. The outer
// context is the producer/consumer. Stages increment each value by 1 (keeps
// the transform cost negligible so results reflect channel overhead).
//
// Shutdown propagates from the first channel outward: when a stage's input is
// shut down it shuts down its output, eventually reaching the consumer.
//

// Run one stage for the duration of the benchmark.
//
static void RunPipelineStage(coop::chan::Channel<int>& in, coop::chan::Channel<int>& out, int batchSize)
{
    std::vector<int> buf(batchSize);

    while (true)
    {
        size_t n = in.Drain(buf.data(), batchSize);
        if (n == 0)
        {
            int v;
            if (!in.Recv(v)) break;
            buf[0] = v + 1;
            n = 1;
        }
        else
        {
            for (size_t i = 0; i < n; i++) buf[i]++;
        }

        if (!out.SendAll(buf.data(), n)) break;
    }

    out.Shutdown();
}

// ---------------------------------------------------------------------------
// BM_Channel_Pipeline_NStages — throughput vs stage count
// ---------------------------------------------------------------------------
//
// Fixed channel depth (16). Sweep stage count from 1 to 8. Each additional
// stage adds one context switch per batch boundary, so items/sec drops
// roughly linearly with stage count. The slope is the per-stage cost.
//
static void BM_Channel_Pipeline_NStages(benchmark::State& state)
{
    RunBenchmark(state, [](coop::Context* ctx, benchmark::State& state)
    {
        const int nStages = static_cast<int>(state.range(0));
        constexpr int DEPTH = 16;
        constexpr int BATCH = 1024;

        std::vector<std::vector<int>> bufs(nStages + 1, std::vector<int>(DEPTH));
        std::vector<std::unique_ptr<coop::chan::Channel<int>>> chs;
        for (int i = 0; i <= nStages; i++)
            chs.push_back(std::make_unique<coop::chan::Channel<int>>(ctx, bufs[i].data(), DEPTH));

        for (int s = 0; s < nStages; s++)
        {
            ctx->GetCooperator()->Spawn([&chs, s](coop::Context*)
            {
                RunPipelineStage(*chs[s], *chs[s + 1], DEPTH);
            });
        }

        ctx->GetCooperator()->Spawn([&chs](coop::Context*)
        {
            std::vector<int> buf(BATCH);
            for (int i = 0; i < BATCH; i++) buf[i] = i;
            while (chs[0]->SendAll(buf.data(), BATCH)) {}
        });

        int64_t totalItems = 0;
        std::vector<int> drain(BATCH);

        for (auto _ : state)
        {
            size_t got = 0;
            while (got < (size_t)BATCH)
            {
                size_t n = chs.back()->Drain(drain.data() + got, BATCH - got);
                if (n == 0)
                {
                    int v;
                    chs.back()->Recv(v);
                    got++;
                }
                else
                {
                    got += n;
                }
                benchmark::DoNotOptimize(got);
            }
            totalItems += BATCH;
        }

        chs[0]->Shutdown();
        { int v; while (chs.back()->Recv(v)) {} }

        state.SetItemsProcessed(totalItems);
    });
}
BENCHMARK(BM_Channel_Pipeline_NStages)->Arg(1)->Arg(2)->Arg(4)->Arg(8);

// ---------------------------------------------------------------------------
// BM_Channel_Pipeline_Depth — throughput vs buffer depth (fixed 4 stages)
// ---------------------------------------------------------------------------
//
// Fixed 4 stages. Sweep channel depth from 1 to 64. Deeper buffers allow
// each stage to fill and drain larger batches before switching, amortizing
// the per-switch cost across more items. Unlike the single-producer throughput
// benchmark (which is flat because one producer can't race ahead), a pipeline
// should show increasing throughput with depth — stages overlap their work.
//
static void BM_Channel_Pipeline_Depth(benchmark::State& state)
{
    RunBenchmark(state, [](coop::Context* ctx, benchmark::State& state)
    {
        constexpr int N_STAGES = 4;
        const int depth = static_cast<int>(state.range(0));
        const int batch = std::max(depth * 4, 256);

        std::vector<std::vector<int>> bufs(N_STAGES + 1, std::vector<int>(depth));
        std::vector<std::unique_ptr<coop::chan::Channel<int>>> chs;
        for (int i = 0; i <= N_STAGES; i++)
            chs.push_back(std::make_unique<coop::chan::Channel<int>>(ctx, bufs[i].data(), depth));

        for (int s = 0; s < N_STAGES; s++)
        {
            ctx->GetCooperator()->Spawn([&chs, s, depth](coop::Context*)
            {
                RunPipelineStage(*chs[s], *chs[s + 1], depth);
            });
        }

        ctx->GetCooperator()->Spawn([&chs, batch](coop::Context*)
        {
            std::vector<int> buf(batch);
            for (int i = 0; i < batch; i++) buf[i] = i;
            while (chs[0]->SendAll(buf.data(), batch)) {}
        });

        int64_t totalItems = 0;
        std::vector<int> drain(batch);

        for (auto _ : state)
        {
            size_t got = 0;
            while (got < (size_t)batch)
            {
                size_t n = chs.back()->Drain(drain.data() + got, batch - got);
                if (n == 0)
                {
                    int v;
                    chs.back()->Recv(v);
                    got++;
                }
                else
                {
                    got += n;
                }
                benchmark::DoNotOptimize(got);
            }
            totalItems += batch;
        }

        chs[0]->Shutdown();
        { int v; while (chs.back()->Recv(v)) {} }

        state.SetItemsProcessed(totalItems);
    });
}
BENCHMARK(BM_Channel_Pipeline_Depth)->Arg(1)->Arg(2)->Arg(4)->Arg(8)->Arg(16)->Arg(64);

// ---------------------------------------------------------------------------
// Passage benchmarks — cross-thread channel vs intra-cooperator Channel
// ---------------------------------------------------------------------------
//
// BM_Passage_Throughput: one external thread sends into a Passage<int,N>; one cooperator
// context receives from Chan(). Directly comparable to BM_Channel_Throughput which uses
// two cooperator contexts on the same thread. The gap between them is the cost of the
// cross-thread wake path (Submit/eventfd/io_uring) plus producer-side atomic CAS.
//
// BM_Passage_NProducers: N external threads send concurrently into a single Passage.
// Measures how the MPSC producer hot path scales with producer count.
//

static void BM_Passage_Throughput(benchmark::State& state)
{
    RunBenchmark(state, [](coop::Context* ctx, benchmark::State& state)
    {
        const int cap = static_cast<int>(state.range(0));
        (void)cap;  // Passage ring N is fixed at 256 — cap param drives BATCH below

        constexpr size_t RING = 256;
        const int BATCH = static_cast<int>(state.range(0));

        coop::chan::Passage<int, RING> passage(ctx, ctx->GetCooperator());

        std::atomic<bool> stop{false};

        std::thread sender([&]
        {
            while (!stop.load(std::memory_order_relaxed))
            {
                for (int i = 0; i < BATCH; i++)
                {
                    if (stop.load(std::memory_order_relaxed)) return;
                    // Spin on full ring. Also check stop: Shutdown() makes Send() return
                    // false permanently, so without the stop check this would spin forever.
                    while (!passage.Send(i) && !stop.load(std::memory_order_relaxed)) {}
                }
            }
        });

        int64_t totalItems = 0;
        for (auto _ : state)
        {
            for (int i = 0; i < BATCH; i++)
            {
                int v;
                passage.Recv(v);
                benchmark::DoNotOptimize(v);
            }
            totalItems += BATCH;
        }

        // Signal sender to stop, shut down so any spin on full ring unblocks, then join.
        // Join is fast — sender exits its current inner loop iteration then checks stop.
        //
        stop.store(true, std::memory_order_release);
        passage.Shutdown();
        sender.join();

        state.SetItemsProcessed(totalItems);
    });
}
BENCHMARK(BM_Passage_Throughput)->Arg(64)->Arg(256)->Arg(1024)->Arg(4096);

// ---------------------------------------------------------------------------
// BM_SpscPassage_Throughput — single producer specialized ring
// ---------------------------------------------------------------------------

static void BM_SpscPassage_Throughput(benchmark::State& state)
{
    RunBenchmark(state, [](coop::Context* ctx, benchmark::State& state)
    {
        const int cap = static_cast<int>(state.range(0));
        (void)cap;

        constexpr size_t RING = 256;
        const int BATCH = static_cast<int>(state.range(0));

        coop::chan::SpscPassage<int, RING> passage(ctx, ctx->GetCooperator());

        std::atomic<bool> stop{false};

        std::thread sender([&]
        {
            while (!stop.load(std::memory_order_relaxed))
            {
                for (int i = 0; i < BATCH; i++)
                {
                    if (stop.load(std::memory_order_relaxed)) return;
                    while (!passage.Send(i) && !stop.load(std::memory_order_relaxed)) {}
                }
            }
        });

        int64_t totalItems = 0;
        for (auto _ : state)
        {
            for (int i = 0; i < BATCH; i++)
            {
                int v;
                passage.Recv(v);
                benchmark::DoNotOptimize(v);
            }
            totalItems += BATCH;
        }

        stop.store(true, std::memory_order_release);
        passage.Shutdown();
        sender.join();

        state.SetItemsProcessed(totalItems);
    });
}
BENCHMARK(BM_SpscPassage_Throughput)->Arg(64)->Arg(256)->Arg(1024)->Arg(4096);

// ---------------------------------------------------------------------------
// BM_Passage_NProducers — throughput vs producer count (fixed BATCH)
// ---------------------------------------------------------------------------

static void BM_Passage_NProducers(benchmark::State& state)
{
    RunBenchmark(state, [](coop::Context* ctx, benchmark::State& state)
    {
        const int nProducers = static_cast<int>(state.range(0));
        constexpr int BATCH = 1024;
        constexpr size_t RING = 512;

        coop::chan::Passage<int, RING> passage(ctx, ctx->GetCooperator());

        std::atomic<bool> stop{false};
        std::vector<std::thread> senders(nProducers);

        for (int p = 0; p < nProducers; p++)
        {
            senders[p] = std::thread([&]
            {
                while (!stop.load(std::memory_order_relaxed))
                {
                    for (int i = 0; i < BATCH; i++)
                    {
                        if (stop.load(std::memory_order_relaxed)) return;
                        while (!passage.Send(i) && !stop.load(std::memory_order_relaxed)) {}
                    }
                }
            });
        }

        int64_t totalItems = 0;
        for (auto _ : state)
        {
            for (int i = 0; i < BATCH; i++)
            {
                int v;
                passage.Recv(v);
                benchmark::DoNotOptimize(v);
            }
            totalItems += BATCH;
        }

        stop.store(true, std::memory_order_release);
        passage.Shutdown();
        for (auto& t : senders) t.join();

        state.SetItemsProcessed(totalItems);
    });
}
BENCHMARK(BM_Passage_NProducers)->Arg(1)->Arg(2)->Arg(4)->Arg(8);

// ---------------------------------------------------------------------------
// BM_Passage_CrossCooperator — cooperator-to-cooperator Passage throughput
// ---------------------------------------------------------------------------

static void BM_Passage_CrossCooperator(benchmark::State& state)
{
    RunBenchmark(state, [](coop::Context* ctx, benchmark::State& state)
    {
        constexpr size_t RING = 256;
        int const batch = static_cast<int>(state.range(0));

        coop::chan::Passage<int, RING> passage(ctx, ctx->GetCooperator());
        std::atomic<bool> stop{false};

        coop::Cooperator senderCoop;
        coop::Thread senderThread(&senderCoop);
        senderCoop.Submit([&](coop::Context* sCtx)
        {
            while (!stop.load(std::memory_order_relaxed))
            {
                for (int i = 0; i < batch; ++i)
                {
                    if (stop.load(std::memory_order_relaxed)) return;
                    while (!passage.Send(i) && !stop.load(std::memory_order_relaxed))
                    {
                        sCtx->Yield(true);
                    }
                }
            }
        });

        int64_t totalItems = 0;
        for (auto _ : state)
        {
            for (int i = 0; i < batch; ++i)
            {
                int v;
                passage.Recv(v);
                benchmark::DoNotOptimize(v);
            }
            totalItems += batch;
        }

        stop.store(true, std::memory_order_release);
        passage.Shutdown();
        senderCoop.Shutdown();

        state.SetItemsProcessed(totalItems);
    });
}
BENCHMARK(BM_Passage_CrossCooperator)->Arg(64)->Arg(256)->Arg(1024);

// ---------------------------------------------------------------------------
// Dispatch benchmarks — stackless targeted cross-cooperator execution
// ---------------------------------------------------------------------------

static void BM_Dispatch_SameCooperator(benchmark::State& state)
{
    RunBenchmark(state, [](coop::Context* ctx, benchmark::State& state)
    {
        auto* co = ctx->GetCooperator();
        uint64_t acc = 0;
        for (auto _ : state)
        {
            auto res = coop::Dispatch(ctx, co, [&]() noexcept
            {
                return ++acc;
            });
            benchmark::DoNotOptimize(res);
        }
    });
}
BENCHMARK(BM_Dispatch_SameCooperator);

static void BM_Dispatch_CrossCooperator_Warm(benchmark::State& state)
{
    coop::Cooperator target;
    coop::Thread targetThread(&target);
    std::atomic<bool> stopWarm{false};
    target.Submit([&](coop::Context* wCtx)
    {
        while (!stopWarm.load(std::memory_order_relaxed) && !wCtx->IsKilled())
        {
            wCtx->Yield(true);
        }
    });

    RunBenchmark(state, [&](coop::Context* ctx, benchmark::State& state)
    {
        uint64_t acc = 0;
        for (auto _ : state)
        {
            auto res = coop::Dispatch(ctx, &target, [&]() noexcept
            {
                return ++acc;
            });
            benchmark::DoNotOptimize(res);
        }
    });

    stopWarm.store(true, std::memory_order_release);
    target.Shutdown();
}
BENCHMARK(BM_Dispatch_CrossCooperator_Warm);

static void BM_DispatchAll_Fanout_Warm(benchmark::State& state)
{
    int const partitions = static_cast<int>(state.range(0));
    struct Peer
    {
        coop::Cooperator co;
        coop::Thread thread;
        Peer() : co(), thread(&co) {}
        ~Peer() { co.Shutdown(); }
    };

    std::atomic<bool> stopWarm{false};
    std::vector<std::unique_ptr<Peer>> peers;
    peers.reserve(partitions);
    for (int i = 0; i < partitions; ++i)
    {
        peers.push_back(std::make_unique<Peer>());
        peers.back()->co.Submit([&](coop::Context* wCtx)
        {
            while (!stopWarm.load(std::memory_order_relaxed) && !wCtx->IsKilled())
            {
                wCtx->Yield(true);
            }
        });
    }

    RunBenchmark(state, [&](coop::Context* ctx, benchmark::State& state)
    {
        std::vector<coop::Cooperator*> targets(partitions);
        for (int i = 0; i < partitions; ++i)
        {
            targets[i] = &peers[i]->co;
        }
        std::vector<uint64_t> counters(partitions, 0);

        for (auto _ : state)
        {
            bool ok = coop::DispatchAll(ctx, targets, [&](size_t idx) noexcept
            {
                counters[idx]++;
            });
            benchmark::DoNotOptimize(ok);
        }
        state.SetItemsProcessed(state.iterations() * partitions);
    });

    stopWarm.store(true, std::memory_order_release);
    peers.clear();
}
BENCHMARK(BM_DispatchAll_Fanout_Warm)->Arg(2)->Arg(4)->Arg(8);

// ---------------------------------------------------------------------------
// Multi-producer cross-thread lock-free MPSC submission & Dispatch contention
// ---------------------------------------------------------------------------

static void BM_PostNotification_MpscContention(benchmark::State& state)
{
    int const nProducers = static_cast<int>(state.range(0));
    constexpr int kBatchPerProducer = 256;

    coop::Cooperator target;
    coop::Thread targetThread(&target);
    std::atomic<bool> stopWarm{false};
    target.Submit([&](coop::Context* wCtx)
    {
        while (!stopWarm.load(std::memory_order_relaxed) && !wCtx->IsKilled())
        {
            wCtx->Yield(true);
        }
    });

    struct Slot : coop::SubmissionEntry
    {
        std::atomic<int>* remaining{nullptr};
        std::binary_semaphore* batchDone{nullptr};

        void Init(std::atomic<int>* rem, std::binary_semaphore* sem) noexcept
        {
            remaining = rem;
            batchDone = sem;
            m_inline = true;
            m_invoke = [](coop::SubmissionEntry* e, coop::Context*)
            {
                auto* s = static_cast<Slot*>(e);
                if (s->remaining->fetch_sub(1, std::memory_order_acq_rel) == 1)
                {
                    s->batchDone->release();
                }
            };
            m_destroy = [](coop::SubmissionEntry*) {};
        }
    };

    int const totalPerRound = nProducers * kBatchPerProducer;
    std::vector<Slot> slots(totalPerRound);
    std::atomic<int> remaining{0};
    std::binary_semaphore batchDone(0);
    for (auto& slot : slots)
    {
        slot.Init(&remaining, &batchDone);
    }

    std::atomic<uint64_t> roundEpoch{0};
    std::atomic<int> producersReady{0};
    std::atomic<bool> stopProducers{false};
    std::vector<std::thread> producers;
    producers.reserve(nProducers);
    for (int p = 0; p < nProducers; ++p)
    {
        producers.emplace_back([&, p]
        {
            uint64_t seen = 0;
            producersReady.fetch_add(1, std::memory_order_acq_rel);
            for (;;)
            {
                uint64_t cur = roundEpoch.load(std::memory_order_acquire);
                while (cur == seen)
                {
                    if (stopProducers.load(std::memory_order_acquire))
                    {
                        return;
                    }
                    coop::detail::WakePause();
                    cur = roundEpoch.load(std::memory_order_acquire);
                }
                seen = cur;
                if (stopProducers.load(std::memory_order_acquire))
                {
                    return;
                }
                int const base = p * kBatchPerProducer;
                for (int i = 0; i < kBatchPerProducer; ++i)
                {
                    target.PostNotification(&slots[base + i]);
                }
            }
        });
    }

    while (producersReady.load(std::memory_order_acquire) != nProducers)
    {
        std::this_thread::yield();
    }

    int64_t totalNotifications = 0;
    for (auto _ : state)
    {
        remaining.store(totalPerRound, std::memory_order_relaxed);
        roundEpoch.fetch_add(1, std::memory_order_release);
        batchDone.acquire();
        totalNotifications += totalPerRound;
    }

    stopProducers.store(true, std::memory_order_release);
    roundEpoch.fetch_add(1, std::memory_order_release);
    for (auto& producer : producers)
    {
        producer.join();
    }
    stopWarm.store(true, std::memory_order_release);
    target.Shutdown();
    state.SetItemsProcessed(totalNotifications);
}
BENCHMARK(BM_PostNotification_MpscContention)->Arg(1)->Arg(2)->Arg(4)->Arg(8)->UseRealTime();

static void BM_Dispatch_MpscContention(benchmark::State& state)
{
    int const nProducers = static_cast<int>(state.range(0));
    constexpr int kDispatchesPerProducer = 64;

    coop::Cooperator target;
    coop::Thread targetThread(&target);
    std::atomic<bool> stopWarm{false};
    target.Submit([&](coop::Context* wCtx)
    {
        while (!stopWarm.load(std::memory_order_relaxed) && !wCtx->IsKilled())
        {
            wCtx->Yield(true);
        }
    });

    std::atomic<uint64_t> roundEpoch{0};
    std::atomic<int> producersReady{0};
    std::atomic<int> producersFinishedRound{0};
    std::binary_semaphore roundDone(0);
    std::atomic<bool> stopProducers{false};
    uint64_t targetCounter = 0;

    std::vector<std::thread> producers;
    producers.reserve(nProducers);
    for (int p = 0; p < nProducers; ++p)
    {
        producers.emplace_back([&]
        {
            uint64_t seen = 0;
            producersReady.fetch_add(1, std::memory_order_acq_rel);
            for (;;)
            {
                uint64_t cur = roundEpoch.load(std::memory_order_acquire);
                while (cur == seen)
                {
                    if (stopProducers.load(std::memory_order_acquire))
                    {
                        return;
                    }
                    coop::detail::WakePause();
                    cur = roundEpoch.load(std::memory_order_acquire);
                }
                seen = cur;
                if (stopProducers.load(std::memory_order_acquire))
                {
                    return;
                }
                for (int i = 0; i < kDispatchesPerProducer; ++i)
                {
                    auto res = coop::Dispatch(&target, [&]() noexcept
                    {
                        return ++targetCounter;
                    });
                    benchmark::DoNotOptimize(res);
                }
                if (producersFinishedRound.fetch_sub(1, std::memory_order_acq_rel) == 1)
                {
                    roundDone.release();
                }
            }
        });
    }

    while (producersReady.load(std::memory_order_acquire) != nProducers)
    {
        std::this_thread::yield();
    }

    int const totalPerRound = nProducers * kDispatchesPerProducer;
    int64_t totalDispatches = 0;
    for (auto _ : state)
    {
        producersFinishedRound.store(nProducers, std::memory_order_relaxed);
        roundEpoch.fetch_add(1, std::memory_order_release);
        roundDone.acquire();
        totalDispatches += totalPerRound;
    }

    stopProducers.store(true, std::memory_order_release);
    roundEpoch.fetch_add(1, std::memory_order_release);
    for (auto& producer : producers)
    {
        producer.join();
    }
    stopWarm.store(true, std::memory_order_release);
    target.Shutdown();
    state.SetItemsProcessed(totalDispatches);
}
BENCHMARK(BM_Dispatch_MpscContention)->Arg(1)->Arg(2)->Arg(4)->Arg(8)->UseRealTime();

// ---------------------------------------------------------------------------
// GuardedPassage benchmarks — zero-indirection SPSC park/wake & N:1 fan-in
// ---------------------------------------------------------------------------

static void BM_GuardedPassage_PingPong(benchmark::State& state)
{
    RunBenchmark(state, [](coop::Context* ctx, benchmark::State& state)
    {
        coop::chan::FixedGuardedPassage<int, 1> ping;
        coop::chan::FixedGuardedPassage<int, 1> pong;

        auto pingRecv = std::make_unique<coop::chan::RecvSide<int>>(ping);
        auto pingSend = std::make_unique<coop::chan::SendSide<int>>(ping);
        auto pongRecv = std::make_unique<coop::chan::RecvSide<int>>(pong);
        auto pongSend = std::make_unique<coop::chan::SendSide<int>>(pong);

        {
            coop::Cooperator peerCoop;
            coop::Thread peerThread(&peerCoop);
            peerCoop.Submit(
                [pRecv = std::move(pingRecv), pSend = std::move(pongSend)](
                    coop::Context* pCtx) mutable
                {
                    {
                        auto localRecv = std::move(pRecv);
                        auto localSend = std::move(pSend);
                        int v = 0;
                        while (localRecv->Pop(pCtx, v))
                        {
                            if (!localSend->Push(pCtx, v + 1))
                            {
                                break;
                            }
                        }
                    }
                    pCtx->GetCooperator()->Shutdown();
                });

            int reply = 0;
            for (auto _ : state)
            {
                pingSend->Push(ctx, 1);
                pongRecv->Pop(ctx, reply);
                benchmark::DoNotOptimize(reply);
            }

            // Tear down local endpoints so peer wakes from Pop/Push and exits cleanly.
            pingSend.reset();
            pongRecv.reset();
        }
    });
}
BENCHMARK(BM_GuardedPassage_PingPong);

static void BM_GuardedPassage_Streaming(benchmark::State& state)
{
    RunBenchmark(state, [](coop::Context* ctx, benchmark::State& state)
    {
        constexpr size_t RING = 256;
        int const batch = static_cast<int>(state.range(0));

        coop::chan::FixedGuardedPassage<int, RING> passage;
        auto recv = std::make_unique<coop::chan::RecvSide<int>>(passage);
        auto send = std::make_unique<coop::chan::SendSide<int>>(passage);
        std::atomic<bool> stop{false};
        int64_t totalItems = 0;

        {
            coop::Cooperator senderCoop;
            coop::Thread senderThread(&senderCoop);
            senderCoop.Submit([&stop, batch, s = std::move(send)](coop::Context* sCtx) mutable
            {
                {
                    auto localSend = std::move(s);
                    while (!stop.load(std::memory_order_relaxed))
                    {
                        for (int i = 0; i < batch; ++i)
                        {
                            if (stop.load(std::memory_order_relaxed))
                            {
                                break;
                            }
                            if (!localSend->Push(sCtx, i))
                            {
                                break;
                            }
                        }
                    }
                }
                sCtx->GetCooperator()->Shutdown();
            });

            for (auto _ : state)
            {
                for (int i = 0; i < batch; ++i)
                {
                    int v = 0;
                    recv->Pop(ctx, v);
                    benchmark::DoNotOptimize(v);
                }
                totalItems += batch;
            }

            stop.store(true, std::memory_order_release);
            // Destroying RecvSide transitions to RecvShutdown and wakes sender if parked in Push.
            recv.reset();
        }

        state.SetItemsProcessed(totalItems);
    });
}
BENCHMARK(BM_GuardedPassage_Streaming)->Arg(64)->Arg(256)->Arg(1024);

static void BM_GuardedPassage_FanIn(benchmark::State& state)
{
    RunBenchmark(state, [](coop::Context* ctx, benchmark::State& state)
    {
        size_t const kSenders = static_cast<size_t>(state.range(0));
        constexpr size_t RING = 256;
        constexpr int BATCH_PER_ITER = 1024;

        std::vector<std::unique_ptr<coop::chan::FixedGuardedPassage<int, RING>>> passages;
        std::vector<coop::chan::RecvSide<int>> recvs;
        std::vector<coop::chan::SendSide<int>> sends;
        passages.reserve(kSenders);
        recvs.reserve(kSenders);
        sends.reserve(kSenders);

        for (size_t i = 0; i < kSenders; ++i)
        {
            passages.push_back(
                std::make_unique<coop::chan::FixedGuardedPassage<int, RING>>());
            recvs.emplace_back(*passages.back());
            sends.emplace_back(*passages.back());
        }

        std::atomic<bool> stop{false};
        int64_t totalItems = 0;

        {
            struct SenderPeer
            {
                coop::Cooperator coop;
                coop::Thread thread;
                SenderPeer() : coop(), thread(&coop) {}
            };

            std::vector<std::unique_ptr<SenderPeer>> peers;
            peers.reserve(kSenders);
            for (size_t i = 0; i < kSenders; ++i)
            {
                peers.push_back(std::make_unique<SenderPeer>());
                peers.back()->coop.Submit(
                    [&stop, send = std::move(sends[i])](coop::Context* sCtx) mutable
                    {
                        {
                            auto localSend = std::move(send);
                            int seq = 0;
                            while (!stop.load(std::memory_order_relaxed))
                            {
                                if (!localSend.Push(sCtx, seq++))
                                {
                                    break;
                                }
                            }
                        }
                        sCtx->GetCooperator()->Shutdown();
                    });
            }

            coop::Coordinator sharedDoorbell(ctx);
            for (size_t i = 0; i < kSenders; ++i)
            {
                recvs[i].BindWake(ctx->GetCooperator(), &sharedDoorbell);
            }

            size_t cursor = 0;

            for (auto _ : state)
            {
                int drained = 0;
                while (drained < BATCH_PER_ITER)
                {
                    bool poppedAny = false;
                    for (size_t step = 0; step < kSenders && drained < BATCH_PER_ITER; ++step)
                    {
                        size_t const idx = (cursor + step) % kSenders;
                        int v = 0;
                        while (drained < BATCH_PER_ITER && recvs[idx].TryPop(v))
                        {
                            benchmark::DoNotOptimize(v);
                            ++drained;
                            poppedAny = true;
                        }
                    }
                    cursor = (cursor + 1) % kSenders;

                    if (poppedAny || drained >= BATCH_PER_ITER)
                    {
                        continue;
                    }

                    bool wakeAborted = false;
                    for (size_t i = 0; i < kSenders; ++i)
                    {
                        if (recvs[i].ArmWake())
                        {
                            wakeAborted = true;
                            for (size_t j = 0; j < i; ++j)
                            {
                                recvs[j].DisarmWake();
                            }
                            break;
                        }
                    }

                    if (!wakeAborted)
                    {
                        coop::CoordinateWith(ctx, &sharedDoorbell);
                        for (size_t i = 0; i < kSenders; ++i)
                        {
                            recvs[i].DisarmWake();
                        }
                    }
                }
                totalItems += BATCH_PER_ITER;
            }

            stop.store(true, std::memory_order_release);
            for (size_t i = 0; i < kSenders; ++i)
            {
                recvs[i].UnbindWake();
            }
            // Destroy RecvSides before joining sender threads so any parked Push wakes immediately.
            recvs.clear();
        }

        state.SetItemsProcessed(totalItems);
    });
}
BENCHMARK(BM_GuardedPassage_FanIn)->Arg(1)->Arg(2)->Arg(4)->Arg(8);
