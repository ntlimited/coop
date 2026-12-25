#include <array>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <unistd.h>
#include <vector>

#include <benchmark/benchmark.h>

#include "coop/context.h"
#include "coop/cooperator.h"
#include "coop/coordinator.h"
#include "coop/self.h"
#include "coop/thread.h"

#include "coop/io/batch.h"
#include "coop/io/descriptor.h"
#include "coop/io/handle.h"
#include "coop/io/read.h"

namespace
{

struct BenchmarkArgs
{
    benchmark::State* state;
    std::function<void(coop::Context*, benchmark::State&)>* fn;
};

void RunBenchmark(
    benchmark::State& state,
    std::function<void(coop::Context*, benchmark::State&)> fn,
    coop::CooperatorConfiguration const& config = coop::s_defaultCooperatorConfiguration)
{
    coop::Cooperator cooperator(config);
    coop::Thread t(&cooperator);

    BenchmarkArgs args{ &state, &fn };
    cooperator.Submit([](coop::Context* ctx, void* arg)
    {
        auto* a = static_cast<BenchmarkArgs*>(arg);
        (*a->fn)(ctx, *a->state);
        ctx->GetCooperator()->Shutdown();
    }, &args);
}

constexpr size_t kMaxBatchK = 32;
constexpr size_t kPageBytes = 4096;
constexpr size_t kFilePages = 256;

int CreateBenchFile()
{
    char tmpl[] = "/tmp/coop_bench_io_batch_XXXXXX";
    int const fd = ::mkostemp(tmpl, O_CLOEXEC);
    assert(fd >= 0);
    ::unlink(tmpl);

    std::vector<uint8_t> image(kFilePages * kPageBytes, 0xA5);
    ssize_t const written = ::pwrite(fd, image.data(), image.size(), 0);
    assert(written == static_cast<ssize_t>(image.size()));
    (void)written;
    return fd;
}

} // end anonymous namespace

// ---------------------------------------------------------------------------
// Scatter positional read comparison:
//   1. BM_IO_SequentialReads_Pread   — K serial blocking io::Read calls
//   2. BM_IO_SequentialHandles_Pread — K concurrent manual io::Handle + Coordinator objects
//   3. BM_IO_StaticBatch_Pread       — K scatter reads via one io::StaticBatch<32>
// ---------------------------------------------------------------------------

static void BM_IO_SequentialReads_Pread(benchmark::State& state)
{
    size_t const k = static_cast<size_t>(state.range(0));
    RunBenchmark(state, [k](coop::Context*, benchmark::State& state)
    {
        coop::io::Descriptor desc(coop::io::registered, CreateBenchFile());
        std::vector<uint8_t> buffers(k * kPageBytes);
        uint64_t iter = 0;

        for (auto _ : state)
        {
            for (size_t i = 0; i < k; ++i)
            {
                size_t const page = ((iter * 17u) + i * 7u) % kFilePages;
                int const res = coop::io::Read(
                    desc, buffers.data() + i * kPageBytes, kPageBytes, page * kPageBytes);
                benchmark::DoNotOptimize(res);
            }
            ++iter;
        }
        state.SetItemsProcessed(static_cast<int64_t>(state.iterations() * k));
        state.SetBytesProcessed(static_cast<int64_t>(state.iterations() * k * kPageBytes));
    });
}
BENCHMARK(BM_IO_SequentialReads_Pread)->Arg(1)->Arg(8)->Arg(32)->UseRealTime();

static void BM_IO_SequentialHandles_Pread(benchmark::State& state)
{
    size_t const k = static_cast<size_t>(state.range(0));
    RunBenchmark(state, [k](coop::Context* ctx, benchmark::State& state)
    {
        coop::io::Descriptor desc(coop::io::registered, CreateBenchFile());
        std::vector<uint8_t> buffers(k * kPageBytes);
        uint64_t iter = 0;

        for (auto _ : state)
        {
            std::array<coop::Coordinator, kMaxBatchK> coords;
            alignas(coop::io::Handle) uint8_t handleStorage[kMaxBatchK][sizeof(coop::io::Handle)];
            for (size_t i = 0; i < k; ++i)
            {
                auto* h = new (handleStorage[i]) coop::io::Handle(ctx, desc, &coords[i]);
                size_t const page = ((iter * 17u) + i * 7u) % kFilePages;
                bool const ok = coop::io::Read(
                    *h, buffers.data() + i * kPageBytes, kPageBytes, page * kPageBytes);
                assert(ok);
                (void)ok;
            }
            for (size_t i = 0; i < k; ++i)
            {
                auto* h = std::launder(reinterpret_cast<coop::io::Handle*>(handleStorage[i]));
                int const res = h->Wait();
                benchmark::DoNotOptimize(res);
                h->~Handle();
            }
            ++iter;
        }
        state.SetItemsProcessed(static_cast<int64_t>(state.iterations() * k));
        state.SetBytesProcessed(static_cast<int64_t>(state.iterations() * k * kPageBytes));
    });
}
BENCHMARK(BM_IO_SequentialHandles_Pread)->Arg(1)->Arg(8)->Arg(32)->UseRealTime();

static void BM_IO_StaticBatch_Pread(benchmark::State& state)
{
    size_t const k = static_cast<size_t>(state.range(0));
    RunBenchmark(state, [k](coop::Context* ctx, benchmark::State& state)
    {
        coop::io::Descriptor desc(coop::io::registered, CreateBenchFile());
        std::vector<uint8_t> buffers(k * kPageBytes);
        coop::io::StaticBatch<kMaxBatchK> batch(ctx);
        uint64_t iter = 0;

        for (auto _ : state)
        {
            batch.Reset();
            for (size_t i = 0; i < k; ++i)
            {
                size_t const page = ((iter * 17u) + i * 7u) % kFilePages;
                bool const ok = batch.AddRead(
                    desc,
                    buffers.data() + i * kPageBytes,
                    kPageBytes,
                    static_cast<off_t>(page * kPageBytes));
                assert(ok);
                (void)ok;
            }
            int const errs = batch.Wait();
            benchmark::DoNotOptimize(errs);
            ++iter;
        }
        state.SetItemsProcessed(static_cast<int64_t>(state.iterations() * k));
        state.SetBytesProcessed(static_cast<int64_t>(state.iterations() * k * kPageBytes));
    });
}
BENCHMARK(BM_IO_StaticBatch_Pread)->Arg(1)->Arg(8)->Arg(32)->UseRealTime();
