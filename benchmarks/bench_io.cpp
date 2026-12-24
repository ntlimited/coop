#include <cassert>
#include <deque>
#include <functional>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

#include <benchmark/benchmark.h>

#include "coop/context.h"
#include "coop/cooperator.h"
#include "coop/coordinator.h"
#include "coop/self.h"
#include "coop/thread.h"

#include "coop/io/descriptor.h"
#include "coop/io/handle.h"
#include "coop/io/recv.h"
#include "coop/io/send.h"
#include "coop/io/uring.h"

// ---------------------------------------------------------------------------
// Helper: run a benchmark body inside a cooperator
// ---------------------------------------------------------------------------

struct BenchmarkArgs
{
    benchmark::State* state;
    std::function<void(coop::Context*, benchmark::State&)>* fn;
};

static void RunBenchmark(benchmark::State& state,
    std::function<void(coop::Context*, benchmark::State&)> fn,
    coop::CooperatorConfiguration const& config = coop::s_defaultCooperatorConfiguration)
{
    coop::Cooperator cooperator(config);
    coop::Thread t(&cooperator);

    BenchmarkArgs args;
    args.state = &state;
    args.fn = &fn;

    cooperator.Submit([](coop::Context* ctx, void* arg)
    {
        auto* a = static_cast<BenchmarkArgs*>(arg);
        (*a->fn)(ctx, *a->state);
        ctx->GetCooperator()->Shutdown();
    }, &args);
}

// Create a unix socketpair and return the raw fds. Descriptor constructors take ownership.
//
static void MakeSocketPair(int fds[2])
{
    int ret = socketpair(AF_UNIX, SOCK_STREAM, 0, fds);
    assert(ret == 0);
    (void)ret;
}

// Factory for conditionally-registered Descriptors. C++17 mandatory copy elision guarantees the
// Descriptor is materialized directly at the caller's stack destination — no move/copy needed, and
// the `this` pointer inside the constructor is already the final address (so Push(this) is safe).
//
template<bool UseRegistered>
static coop::io::Descriptor MakeDescriptor(int fd)
{
    if constexpr (UseRegistered)
        return coop::io::Descriptor(coop::io::registered, fd);
    else
        return coop::io::Descriptor(fd);
}

static constexpr int MSG_SIZE = 64;

// ---------------------------------------------------------------------------
// 1. Single-context round-trip
// ---------------------------------------------------------------------------
//
// One context, one socketpair. Each iteration: Send on one end, Recv on the other. Measures raw
// uring IO overhead per syscall pair.
//

template<bool Reg>
static void BM_IO_RoundTrip_Impl(benchmark::State& state)
{
    RunBenchmark(state, [](coop::Context*, benchmark::State& state)
    {
        int fds[2];
        MakeSocketPair(fds);

        auto a = MakeDescriptor<Reg>(fds[0]);
        auto b = MakeDescriptor<Reg>(fds[1]);

        char msg[MSG_SIZE] = {};
        char buf[MSG_SIZE] = {};

        for (auto _ : state)
        {
            coop::io::Send(a, msg, MSG_SIZE);
            coop::io::Recv(b, buf, MSG_SIZE);
        }
    });
}

static void BM_IO_RoundTrip(benchmark::State& s) { BM_IO_RoundTrip_Impl<false>(s); }
BENCHMARK(BM_IO_RoundTrip);

static void BM_IO_RoundTrip_Registered(benchmark::State& s) { BM_IO_RoundTrip_Impl<true>(s); }
BENCHMARK(BM_IO_RoundTrip_Registered);

// SQPOLL variants: kernel thread polls the SQ, eliminating the io_uring_enter() syscall on
// submission. Trades a dedicated kernel thread for lower per-op latency.
//

template<bool Reg>
static void BM_IO_RoundTrip_SQPoll_Impl(benchmark::State& state)
{
    coop::CooperatorConfiguration config = {
        .uring = {
            .entries = 64,
            .registeredSlots = 64,
            .taskName = "Uring",
            .sqpoll = true,
            .iopoll = false,
            .coopTaskrun = false,
            .deferTaskrun = false,
        },
    };

    RunBenchmark(state, [](coop::Context*, benchmark::State& state)
    {
        int fds[2];
        MakeSocketPair(fds);

        auto a = MakeDescriptor<Reg>(fds[0]);
        auto b = MakeDescriptor<Reg>(fds[1]);

        char msg[MSG_SIZE] = {};
        char buf[MSG_SIZE] = {};

        for (auto _ : state)
        {
            coop::io::Send(a, msg, MSG_SIZE);
            coop::io::Recv(b, buf, MSG_SIZE);
        }
    }, config);
}

static void BM_IO_RoundTrip_SQPoll(benchmark::State& s)
    { BM_IO_RoundTrip_SQPoll_Impl<false>(s); }
BENCHMARK(BM_IO_RoundTrip_SQPoll);

static void BM_IO_RoundTrip_SQPoll_Registered(benchmark::State& s)
    { BM_IO_RoundTrip_SQPoll_Impl<true>(s); }
BENCHMARK(BM_IO_RoundTrip_SQPoll_Registered);

// ---------------------------------------------------------------------------
// 2. Two-context ping-pong
// ---------------------------------------------------------------------------
//
// Ponger child: loops Recv -> Send. Parent benchmark loop: Send -> Recv. Each iteration = 1 full
// round-trip through two contexts + two IO operations in each. Measures IO with context switching.
//

template<bool Reg>
static void BM_IO_PingPong_Impl(benchmark::State& state)
{
    RunBenchmark(state, [](coop::Context* ctx, benchmark::State& state)
    {
        int fds[2];
        MakeSocketPair(fds);

        auto a = MakeDescriptor<Reg>(fds[0]);

        bool done = false;
        bool pongerExited = false;

        ctx->GetCooperator()->Spawn([&done, &pongerExited, fd = fds[1]](coop::Context*)
        {
            auto b = MakeDescriptor<Reg>(fd);

            char buf[MSG_SIZE] = {};
            while (!done)
            {
                int r = coop::io::Recv(b, buf, MSG_SIZE);
                if (done || r <= 0) break;
                coop::io::Send(b, buf, r);
            }

            pongerExited = true;
        });

        char msg[MSG_SIZE] = {};
        char buf[MSG_SIZE] = {};

        for (auto _ : state)
        {
            coop::io::Send(a, msg, MSG_SIZE);
            coop::io::Recv(a, buf, MSG_SIZE);
        }

        // Drain the ponger: unblock its Recv and wait for it to exit
        //
        done = true;
        coop::io::Send(a, msg, MSG_SIZE);
        while (!pongerExited) ctx->Yield(true);
    });
}

static void BM_IO_PingPong(benchmark::State& s) { BM_IO_PingPong_Impl<false>(s); }
BENCHMARK(BM_IO_PingPong);

static void BM_IO_PingPong_Registered(benchmark::State& s) { BM_IO_PingPong_Impl<true>(s); }
BENCHMARK(BM_IO_PingPong_Registered);

// ---------------------------------------------------------------------------
// 3. Scaled ping-pong
// ---------------------------------------------------------------------------
//
// Same two-context pattern but with N concurrent ponger contexts, each on its own socketpair.
// Parent drives all N pairs round-robin per iteration. Captures overhead of more
// descriptors/contexts in the system.
//

template<bool Reg>
static void BM_IO_PingPong_Scale_Impl(benchmark::State& state)
{
    const int N = state.range(0);

    RunBenchmark(state, [N](coop::Context* ctx, benchmark::State& state)
    {
        // deque for the writer side: stable element addresses (no relocation on grow), so
        // Descriptors can safely Push(this) into the uring's embedded list at construction time.
        //
        std::deque<coop::io::Descriptor> writers;

        // Raw fds for the reader side; ponger contexts create their own Descriptors
        //
        std::vector<int> readerFds(N);

        for (int i = 0; i < N; i++)
        {
            int fds[2];
            MakeSocketPair(fds);
            if constexpr (Reg)
                writers.emplace_back(coop::io::registered, fds[0]);
            else
                writers.emplace_back(fds[0]);
            readerFds[i] = fds[1];
        }

        bool done = false;
        int exited = 0;

        for (int i = 0; i < N; i++)
        {
            int fd = readerFds[i];
            ctx->GetCooperator()->Spawn([&done, &exited, fd](coop::Context*)
            {
                auto b = MakeDescriptor<Reg>(fd);

                char buf[MSG_SIZE] = {};
                while (!done)
                {
                    int r = coop::io::Recv(b, buf, MSG_SIZE);
                    if (done || r <= 0) break;
                    coop::io::Send(b, buf, r);
                }

                ++exited;
            });
        }

        char msg[MSG_SIZE] = {};
        char buf[MSG_SIZE] = {};

        for (auto _ : state)
        {
            for (int i = 0; i < N; i++)
            {
                coop::io::Send(writers[i], msg, MSG_SIZE);
                coop::io::Recv(writers[i], buf, MSG_SIZE);
            }
        }

        // Drain all pongers
        //
        done = true;
        for (int i = 0; i < N; i++)
            coop::io::Send(writers[i], msg, MSG_SIZE);
        while (exited < N) ctx->Yield(true);
    });
}

static void BM_IO_PingPong_Scale(benchmark::State& s)
{
    BM_IO_PingPong_Scale_Impl<false>(s);
}
BENCHMARK(BM_IO_PingPong_Scale)
    ->Arg(1)->Arg(2)->Arg(4)->Arg(8)->Arg(16)->Arg(32)->Arg(64)->Arg(128)->Arg(256);

static void BM_IO_PingPong_Scale_Registered(benchmark::State& s)
{
    BM_IO_PingPong_Scale_Impl<true>(s);
}
BENCHMARK(BM_IO_PingPong_Scale_Registered)
    ->Arg(1)->Arg(2)->Arg(4)->Arg(8)->Arg(16)->Arg(32)->Arg(64)->Arg(128)->Arg(256);

// ---------------------------------------------------------------------------
// 4. Async burst send
// ---------------------------------------------------------------------------
//
// One context submits N async sends across N socketpairs, then waits for all completions.
// With deferred submission: all N SQEs are batched into a single io_uring_submit() call
// (triggered by Poll() after the first Wait blocks). The remaining N-1 Waits find their
// coordinators already released and return immediately via the TryAcquire fast path.
//
// This measures the per-op overhead when SQE submission is amortized. Compared to N
// sequential blocking sends (N submit syscalls), the burst pattern eliminates (N-1) submit
// calls — each worth ~200-500ns.
//
static void BM_IO_AsyncBurstSend(benchmark::State& state)
{
    const int N = state.range(0);

    RunBenchmark(state, [N](coop::Context* ctx, benchmark::State& state)
    {
        std::deque<coop::io::Descriptor> writers;
        std::vector<int> readerFds(N);

        for (int i = 0; i < N; i++)
        {
            int fds[2];
            MakeSocketPair(fds);
            writers.emplace_back(fds[0]);
            readerFds[i] = fds[1];
        }

        char msg[MSG_SIZE] = {};
        char buf[MSG_SIZE] = {};

        // Aligned storage for Handles (non-movable)
        //
        struct alignas(coop::io::Handle) HandleSlot
        {
            char data[sizeof(coop::io::Handle)];
        };

        std::vector<HandleSlot> handleSlots(N);

        for (auto _ : state)
        {
            // Fresh coordinators each iteration
            //
            std::vector<coop::Coordinator> coords(N);

            // Phase 1: submit N async sends (SQEs fill, no submit)
            //
            for (int i = 0; i < N; i++)
            {
                auto* h = new (&handleSlots[i]) coop::io::Handle(
                    ctx, writers[i], &coords[i]);
                coop::io::Send(*h, msg, MSG_SIZE);
            }

            // Phase 2: wait for all completions. First Wait blocks, Poll submits
            // all N SQEs in one batch. Remaining Waits are non-blocking.
            //
            for (int i = 0; i < N; i++)
            {
                auto* h = reinterpret_cast<coop::io::Handle*>(&handleSlots[i]);
                h->Wait();
            }

            // Phase 3: destroy handles (all complete, destructors are no-ops)
            //
            for (int i = N - 1; i >= 0; i--)
            {
                reinterpret_cast<coop::io::Handle*>(&handleSlots[i])->~Handle();
            }

            // Drain received data (raw recv — not measured)
            //
            for (int i = 0; i < N; i++)
            {
                recv(readerFds[i], buf, MSG_SIZE, MSG_DONTWAIT);
            }
        }
    });
}
BENCHMARK(BM_IO_AsyncBurstSend)
    ->Arg(1)->Arg(2)->Arg(4)->Arg(8)->Arg(16)->Arg(32);

// ---------------------------------------------------------------------------
// 5. Sequential blocking send (baseline for comparison with burst)
// ---------------------------------------------------------------------------
//
// Same N socketpairs, but sends are sequential and blocking — each one fills an SQE,
// blocks, Poll submits that single SQE, CQE arrives, context resumes. N total submit
// syscalls. Compare per-op cost against AsyncBurstSend.
//
static void BM_IO_SequentialSend(benchmark::State& state)
{
    const int N = state.range(0);

    RunBenchmark(state, [N](coop::Context* ctx, benchmark::State& state)
    {
        std::deque<coop::io::Descriptor> writers;
        std::vector<int> readerFds(N);

        for (int i = 0; i < N; i++)
        {
            int fds[2];
            MakeSocketPair(fds);
            writers.emplace_back(fds[0]);
            readerFds[i] = fds[1];
        }

        char msg[MSG_SIZE] = {};
        char buf[MSG_SIZE] = {};

        for (auto _ : state)
        {
            for (int i = 0; i < N; i++)
            {
                coop::io::Send(writers[i], msg, MSG_SIZE);
            }

            for (int i = 0; i < N; i++)
            {
                recv(readerFds[i], buf, MSG_SIZE, MSG_DONTWAIT);
            }
        }
    });
}
BENCHMARK(BM_IO_SequentialSend)
    ->Arg(1)->Arg(2)->Arg(4)->Arg(8)->Arg(16)->Arg(32);

// ---------------------------------------------------------------------------
// 6. Single-flow round-trip alongside N parked idle receives
// ---------------------------------------------------------------------------
//
// Models one active connection servicing inline-completable Send + Recv while N idle keep-alive
// connections sit parked on the same ring. Without runnable peers, DeferSubmit() keeps the active
// flow on Wait()'s inline Poll() fast path regardless of parked PendingOps depth.
//
static void BM_IO_RoundTrip_IdleParked(benchmark::State& state)
{
    const int N = state.range(0);

    coop::CooperatorConfiguration config = coop::s_defaultCooperatorConfiguration;
    config.uring.entries = 256;
    config.uring.registeredSlots = 256;

    RunBenchmark(state, [N](coop::Context* ctx, benchmark::State& state)
    {
        auto* ring = coop::GetUring();

        std::vector<int> idlePeerFds(N, -1);
        std::deque<coop::io::Descriptor> idleReaders;
        std::vector<coop::Coordinator> idleCoords(N);
        std::vector<char> idleBufs(N > 0 ? N : 1, 0);

        struct alignas(coop::io::Handle) HandleSlot
        {
            char data[sizeof(coop::io::Handle)];
        };
        std::vector<HandleSlot> idleHandles(N);

        for (int i = 0; i < N; i++)
        {
            int fds[2];
            MakeSocketPair(fds);
            idleReaders.emplace_back(fds[0], ring);
            idlePeerFds[i] = fds[1];

            auto* h = new (&idleHandles[i]) coop::io::Handle(
                ctx, idleReaders.back(), &idleCoords[i]);
            bool ok = coop::io::Recv(*h, &idleBufs[i], 1);
            assert(ok);
            (void)ok;
        }

        // Flush the parked idle SQEs to the kernel and let the submission drainer park before
        // timing the lone active flow.
        //
        ring->Poll();
        ctx->Yield(true);

        int activeFds[2];
        MakeSocketPair(activeFds);
        coop::io::Descriptor a(activeFds[0], ring);
        coop::io::Descriptor b(activeFds[1], ring);

        char msg[MSG_SIZE] = {};
        char buf[MSG_SIZE] = {};

        for (auto _ : state)
        {
            coop::io::Send(a, msg, MSG_SIZE);
            coop::io::Recv(b, buf, MSG_SIZE);
        }

        for (int i = N - 1; i >= 0; i--)
        {
            reinterpret_cast<coop::io::Handle*>(&idleHandles[i])->~Handle();
            ::close(idlePeerFds[i]);
        }
    }, config);
}
BENCHMARK(BM_IO_RoundTrip_IdleParked)
    ->Arg(0)->Arg(4)->Arg(16)->Arg(64);

// ---------------------------------------------------------------------------
// 7. Concurrent fastpath ping-pong fan-out (low PendingOps <= 8 regime)
// ---------------------------------------------------------------------------
//
// N concurrent ping-pong pairs using SendFastpath / RecvFastpath. Each SendFastpath succeeds via
// its nonblocking direct syscall, and the immediately following RecvFastpath hits EAGAIN before
// falling back to io_uring. MarkFastPathArmed() defers those post-EAGAIN SQEs even at N <= 8 so
// all active connections in the wave flush together at the batch-boundary Poll().
//
static void BM_IO_Fastpath_Fanout(benchmark::State& state)
{
    const int N = state.range(0);

    RunBenchmark(state, [N](coop::Context* ctx, benchmark::State& state)
    {
        std::deque<coop::io::Descriptor> clients;
        std::vector<int> serverFds(N);

        for (int i = 0; i < N; i++)
        {
            int fds[2];
            MakeSocketPair(fds);
            clients.emplace_back(fds[0]);
            serverFds[i] = fds[1];
        }

        bool done = false;
        int serversExited = 0;
        int clientsExited = 0;

        for (int i = 0; i < N; i++)
        {
            int fd = serverFds[i];
            ctx->GetCooperator()->Spawn([&done, &serversExited, fd](coop::Context*)
            {
                coop::io::Descriptor server(fd);
                char buf[MSG_SIZE] = {};
                while (!done)
                {
                    int r = coop::io::RecvFastpath(server, buf, MSG_SIZE);
                    if (done || r <= 0) break;
                    coop::io::SendFastpath(server, buf, r);
                }
                ++serversExited;
            });
        }

        for (int i = 1; i < N; i++)
        {
            auto* client = &clients[i];
            ctx->GetCooperator()->Spawn([&done, &clientsExited, client](coop::Context*)
            {
                char msg[MSG_SIZE] = {};
                char buf[MSG_SIZE] = {};
                while (!done)
                {
                    coop::io::SendFastpath(*client, msg, MSG_SIZE);
                    int r = coop::io::RecvFastpath(*client, buf, MSG_SIZE);
                    if (r <= 0) break;
                }
                ++clientsExited;
            });
        }

        char msg[MSG_SIZE] = {};
        char buf[MSG_SIZE] = {};

        for (auto _ : state)
        {
            coop::io::SendFastpath(clients[0], msg, MSG_SIZE);
            coop::io::RecvFastpath(clients[0], buf, MSG_SIZE);
        }

        state.SetItemsProcessed(state.iterations() * N);

        done = true;
        while (clientsExited < N - 1)
        {
            ctx->Yield(true);
        }
        for (int i = 0; i < N; i++)
        {
            coop::io::Send(clients[i], msg, MSG_SIZE);
        }
        while (serversExited < N)
        {
            ctx->Yield(true);
        }
    });
}
BENCHMARK(BM_IO_Fastpath_Fanout)
    ->Arg(2)->Arg(4)->Arg(8);
