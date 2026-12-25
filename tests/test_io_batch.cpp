#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

#include <gtest/gtest.h>

#include "coop/context.h"
#include "coop/coordinate_with.h"
#include "coop/cooperator.h"
#include "coop/self.h"
#include "coop/signal.h"
#include "coop/thread.h"

#include "coop/io/batch.h"
#include "coop/io/buffer_arena.h"
#include "coop/io/descriptor.h"
#include "coop/io/fixed_buffer.h"
#include "coop/io/read.h"
#include "coop/io/rw_flags.h"
#include "coop/io/uring.h"
#include "coop/io/write.h"

#include "test_helpers.h"

namespace
{

struct TempFile
{
    int fd{-1};

    explicit TempFile(size_t initialBytes = 0)
    {
        char tmpl[] = "/tmp/coop_test_io_batch_XXXXXX";
        fd = ::mkostemp(tmpl, O_CLOEXEC);
        assert(fd >= 0);
        ::unlink(tmpl);
        if (initialBytes > 0)
        {
            int const rc = ::ftruncate(fd, static_cast<off_t>(initialBytes));
            assert(rc == 0);
            (void)rc;
        }
    }

    ~TempFile()
    {
        if (fd >= 0)
        {
            ::close(fd);
        }
    }

    int Release()
    {
        int const out = fd;
        fd = -1;
        return out;
    }
};

struct RawPipe
{
    int fds[2]{ -1, -1 };

    RawPipe()
    {
        int const rc = ::pipe2(fds, O_CLOEXEC);
        assert(rc == 0);
        (void)rc;
    }

    ~RawPipe()
    {
        if (fds[0] >= 0) ::close(fds[0]);
        if (fds[1] >= 0) ::close(fds[1]);
    }
};

void FillPattern(uint8_t* dst, size_t len, uint32_t blockId, uint32_t wave = 0)
{
    for (size_t i = 0; i < len; ++i)
    {
        dst[i] = static_cast<uint8_t>((blockId * 131u + wave * 17u + i * 31u) & 0xFFu);
    }
}

void ExpectPattern(uint8_t const* src, size_t len, uint32_t blockId, uint32_t wave = 0)
{
    for (size_t i = 0; i < len; ++i)
    {
        uint8_t const expected =
            static_cast<uint8_t>((blockId * 131u + wave * 17u + i * 31u) & 0xFFu);
        ASSERT_EQ(src[i], expected) << "blockId=" << blockId << " wave=" << wave << " byte=" << i;
    }
}

void RunWithConfig(
    coop::CooperatorConfiguration const& config,
    std::function<void(coop::Context*)> fn)
{
    coop::Cooperator cooperator(config);
    {
        coop::Thread t(&cooperator);

        cooperator.Submit([](coop::Context* ctx, void* arg)
        {
            auto* body = static_cast<std::function<void(coop::Context*)>*>(arg);
            (*body)(ctx);
            ctx->GetCooperator()->Shutdown();
        }, &fn);
    }
    EXPECT_EQ(cooperator.GetUring()->PendingOps(), 0);
}

int SteadyStatePendingOps()
{
    // Yield once so the cooperator's submission-drainer fiber re-arms its eventfd read before
    // sampling the ring's steady-state background PendingOps count.
    //
    coop::Yield();
    return coop::GetUring()->PendingOps();
}

} // end anonymous namespace

TEST(IoBatchTest, EmptyBatchAndCapacityBounds)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        auto* uring = coop::GetUring();
        int const baselinePending = SteadyStatePendingOps();
        TempFile tmp(4096);
        coop::io::Descriptor desc(tmp.Release(), uring);

        coop::io::StaticBatch<4> emptyBatch(ctx);
        EXPECT_TRUE(emptyBatch.Empty());
        EXPECT_FALSE(emptyBatch.Full());
        EXPECT_EQ(emptyBatch.Count(), 0u);
        EXPECT_EQ(emptyBatch.Capacity(), 4u);
        EXPECT_EQ(emptyBatch.Wait(), 0);
        EXPECT_EQ(emptyBatch.WaitKill(), 0);

        alignas(64) uint8_t buf[5][64]{};
        coop::io::StaticBatch<4> bounded(ctx);
        for (size_t i = 0; i < 4; ++i)
        {
            FillPattern(buf[i], sizeof(buf[i]), static_cast<uint32_t>(i));
            EXPECT_TRUE(bounded.AddWrite(desc, buf[i], sizeof(buf[i]),
                                         static_cast<off_t>(i * 128)));
        }
        EXPECT_TRUE(bounded.Full());
        EXPECT_EQ(bounded.Count(), 4u);

        // Exceeding capacity fails cleanly without submitting an extra SQE.
        //
        EXPECT_FALSE(bounded.AddWrite(desc, buf[4], sizeof(buf[4]), 512));
        EXPECT_EQ(bounded.Count(), 4u);
        EXPECT_EQ(bounded.Wait(), 0);
        for (size_t i = 0; i < 4; ++i)
        {
            EXPECT_EQ(bounded.Result(i), 64);
        }
        EXPECT_EQ(bounded.PendingCqes(), 0);
        EXPECT_EQ(uring->PendingOps(), baselinePending);
    });
}

TEST(IoBatchTest, Scatter16WayWriteFsyncAndRead)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        int const baselinePending = SteadyStatePendingOps();
        constexpr size_t kSlots = 16;
        constexpr size_t kBlockSize = 4096;

        TempFile tmp(kSlots * kBlockSize);
        coop::io::Descriptor desc(tmp.Release());

        std::vector<uint8_t> writeStorage(kSlots * kBlockSize);
        std::vector<uint8_t> readStorage(kSlots * kBlockSize, 0);

        // Write blocks at scrambled page positions so offset plumbing is verified per slot.
        //
        coop::io::StaticBatch<kSlots + 1> writeBatch(ctx);
        for (size_t i = 0; i < kSlots; ++i)
        {
            size_t const pageIdx = (i * 7 + 3) % kSlots;
            uint8_t* src = writeStorage.data() + i * kBlockSize;
            FillPattern(src, kBlockSize, static_cast<uint32_t>(pageIdx));
            ASSERT_TRUE(writeBatch.AddWrite(
                desc, src, kBlockSize, static_cast<off_t>(pageIdx * kBlockSize)));
        }
        EXPECT_EQ(writeBatch.Wait(), 0);
        for (size_t i = 0; i < kSlots; ++i)
        {
            EXPECT_EQ(writeBatch.Result(i), static_cast<int>(kBlockSize));
        }

        // Durability leg via AddFsync.
        //
        writeBatch.Reset();
        ASSERT_TRUE(writeBatch.AddFsync(desc));
        EXPECT_EQ(writeBatch.Wait(), 0);
        EXPECT_EQ(writeBatch.Result(0), 0);

        // Read all 16 pages back in a different permutation.
        //
        coop::io::StaticBatch<kSlots> readBatch(ctx);
        for (size_t i = 0; i < kSlots; ++i)
        {
            size_t const pageIdx = (kSlots - 1) - i;
            uint8_t* dst = readStorage.data() + i * kBlockSize;
            ASSERT_TRUE(readBatch.AddRead(
                desc, dst, kBlockSize, static_cast<off_t>(pageIdx * kBlockSize)));
        }
        EXPECT_EQ(readBatch.Wait(), 0);
        for (size_t i = 0; i < kSlots; ++i)
        {
            size_t const pageIdx = (kSlots - 1) - i;
            ASSERT_EQ(readBatch.Result(i), static_cast<int>(kBlockSize));
            ExpectPattern(
                readStorage.data() + i * kBlockSize, kBlockSize, static_cast<uint32_t>(pageIdx));
        }
        EXPECT_EQ(readBatch.PendingCqes(), 0);
        EXPECT_EQ(coop::GetUring()->PendingOps(), baselinePending);
    });
}

TEST(IoBatchTest, Scatter64WayWriteAndReadAcrossSqWrap)
{
    // Exercise a 64-way StaticBatch against a smaller 16-entry SQ ring so GetSqe() flushes
    // intermediate SQEs while the single Batch Coordinator tracks all 64 completions together.
    //
    coop::CooperatorConfiguration config = coop::s_defaultCooperatorConfiguration;
    config.uring.entries = 16;

    RunWithConfig(config, [](coop::Context* ctx)
    {
        int const baselinePending = SteadyStatePendingOps();
        constexpr size_t kSlots = 64;
        constexpr size_t kBlockSize = 1024;

        TempFile tmp(kSlots * kBlockSize);
        coop::io::Descriptor desc(tmp.Release());

        std::vector<uint8_t> writeStorage(kSlots * kBlockSize);
        std::vector<uint8_t> readStorage(kSlots * kBlockSize, 0);

        coop::io::StaticBatch<kSlots> batch(ctx);
        for (size_t i = 0; i < kSlots; ++i)
        {
            size_t const pageIdx = (i * 13 + 5) % kSlots;
            uint8_t* src = writeStorage.data() + i * kBlockSize;
            FillPattern(src, kBlockSize, static_cast<uint32_t>(pageIdx));
            ASSERT_TRUE(batch.AddWrite(
                desc, src, kBlockSize, static_cast<off_t>(pageIdx * kBlockSize)));
        }
        EXPECT_EQ(batch.Wait(), 0);
        for (size_t i = 0; i < kSlots; ++i)
        {
            EXPECT_EQ(batch.Result(i), static_cast<int>(kBlockSize));
        }

        batch.Reset();
        for (size_t i = 0; i < kSlots; ++i)
        {
            uint8_t* dst = readStorage.data() + i * kBlockSize;
            ASSERT_TRUE(batch.AddRead(
                desc, dst, kBlockSize, static_cast<off_t>(i * kBlockSize)));
        }
        EXPECT_EQ(batch.Wait(), 0);
        for (size_t i = 0; i < kSlots; ++i)
        {
            ASSERT_EQ(batch.Result(i), static_cast<int>(kBlockSize));
            ExpectPattern(
                readStorage.data() + i * kBlockSize, kBlockSize, static_cast<uint32_t>(i));
        }
        EXPECT_EQ(batch.PendingCqes(), 0);
        EXPECT_EQ(coop::GetUring()->PendingOps(), baselinePending);
    });
}

TEST(IoBatchTest, ResetMultiWaveReuse)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        int const baselinePending = SteadyStatePendingOps();
        constexpr size_t kMaxSlots = 16;
        constexpr size_t kBlockSize = 512;

        TempFile tmp(kMaxSlots * kBlockSize);
        coop::io::Descriptor desc(tmp.Release());

        std::vector<uint8_t> writeBuf(kMaxSlots * kBlockSize);
        std::vector<uint8_t> readBuf(kMaxSlots * kBlockSize);

        coop::io::StaticBatch<kMaxSlots> batch(ctx);
        constexpr size_t kWaveCounts[] = { 1, 5, 16, 3, 12, 16, 8, 4 };

        for (uint32_t wave = 0; wave < std::size(kWaveCounts); ++wave)
        {
            size_t const n = kWaveCounts[wave];
            batch.Reset();
            EXPECT_TRUE(batch.Empty());

            for (size_t i = 0; i < n; ++i)
            {
                uint8_t* src = writeBuf.data() + i * kBlockSize;
                FillPattern(src, kBlockSize, static_cast<uint32_t>(i), wave);
                ASSERT_TRUE(batch.AddWrite(
                    desc, src, kBlockSize, static_cast<off_t>(i * kBlockSize)));
            }
            ASSERT_EQ(batch.Count(), n);
            ASSERT_EQ(batch.Wait(), 0);

            batch.Reset();
            std::memset(readBuf.data(), 0, n * kBlockSize);
            for (size_t i = 0; i < n; ++i)
            {
                uint8_t* dst = readBuf.data() + i * kBlockSize;
                ASSERT_TRUE(batch.AddRead(
                    desc, dst, kBlockSize, static_cast<off_t>(i * kBlockSize)));
            }
            ASSERT_EQ(batch.WaitKill(), 0);

            for (size_t i = 0; i < n; ++i)
            {
                ASSERT_EQ(batch.Result(i), static_cast<int>(kBlockSize));
                ExpectPattern(
                    readBuf.data() + i * kBlockSize, kBlockSize, static_cast<uint32_t>(i), wave);
            }
        }
        EXPECT_EQ(batch.PendingCqes(), 0);
        EXPECT_EQ(coop::GetUring()->PendingOps(), baselinePending);
    });
}

TEST(IoBatchTest, FixedBufferReadAndWrite)
{
    constexpr size_t kSlots = 16;
    constexpr size_t kBlockSize = 4096;
    constexpr size_t kArenaBytes = 2 * kSlots * kBlockSize;

    coop::CooperatorConfiguration config = coop::s_defaultCooperatorConfiguration;
    config.uring.registeredBufferBytes = kArenaBytes;

    RunWithConfig(config, [](coop::Context* ctx)
    {
        auto* uring = coop::GetUring();
        int const baselinePending = SteadyStatePendingOps();
        auto* arena = uring->GetBufferArena();
        if (!arena || !arena->Available())
        {
            GTEST_SKIP() << "Registered buffer arena unavailable (RLIMIT_MEMLOCK)";
        }

        char* writeRegion = arena->Acquire(kSlots * kBlockSize);
        char* readRegion = arena->Acquire(kSlots * kBlockSize);
        ASSERT_NE(writeRegion, nullptr);
        ASSERT_NE(readRegion, nullptr);
        std::memset(readRegion, 0, kSlots * kBlockSize);

        TempFile tmp(kSlots * kBlockSize);
        coop::io::Descriptor desc(tmp.Release(), uring);

        coop::io::StaticBatch<kSlots> batch(ctx);
        for (size_t i = 0; i < kSlots; ++i)
        {
            auto* slotPtr = reinterpret_cast<uint8_t*>(writeRegion + i * kBlockSize);
            FillPattern(slotPtr, kBlockSize, static_cast<uint32_t>(i), 99);
            coop::io::FixedBuffer fb{ slotPtr, arena->Index() };
            ASSERT_TRUE(batch.AddWriteFixed(
                desc, fb, kBlockSize, static_cast<off_t>(i * kBlockSize),
                coop::io::kRwfDontCache));
        }
        EXPECT_EQ(batch.Wait(), 0);
        for (size_t i = 0; i < kSlots; ++i)
        {
            EXPECT_EQ(batch.Result(i), static_cast<int>(kBlockSize));
        }

        batch.Reset();
        for (size_t i = 0; i < kSlots; ++i)
        {
            auto* slotPtr = reinterpret_cast<uint8_t*>(readRegion + i * kBlockSize);
            coop::io::FixedBuffer fb{ slotPtr, arena->Index() };
            ASSERT_TRUE(batch.AddReadFixed(
                desc, fb, kBlockSize, static_cast<off_t>(i * kBlockSize),
                coop::io::kRwfDontCache));
        }
        EXPECT_EQ(batch.Wait(), 0);
        for (size_t i = 0; i < kSlots; ++i)
        {
            ASSERT_EQ(batch.Result(i), static_cast<int>(kBlockSize));
            ExpectPattern(
                reinterpret_cast<uint8_t const*>(readRegion + i * kBlockSize),
                kBlockSize,
                static_cast<uint32_t>(i),
                99);
        }

        arena->Release(readRegion, kSlots * kBlockSize);
        arena->Release(writeRegion, kSlots * kBlockSize);
        EXPECT_EQ(batch.PendingCqes(), 0);
        EXPECT_EQ(uring->PendingOps(), baselinePending);
    });
}

TEST(IoBatchTest, RegisteredDescriptorInBatch)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        int const baselinePending = SteadyStatePendingOps();
        constexpr size_t kSlots = 16;
        constexpr size_t kBlockSize = 1024;

        TempFile tmp(kSlots * kBlockSize);
        coop::io::Descriptor regDesc(coop::io::registered, tmp.Release());
        ASSERT_GE(regDesc.m_registeredIndex, 0);

        std::vector<uint8_t> writeBuf(kSlots * kBlockSize);
        std::vector<uint8_t> readBuf(kSlots * kBlockSize, 0);

        coop::io::StaticBatch<kSlots> batch(ctx);
        for (size_t i = 0; i < kSlots; ++i)
        {
            uint8_t* src = writeBuf.data() + i * kBlockSize;
            FillPattern(src, kBlockSize, static_cast<uint32_t>(i), 7);
            ASSERT_TRUE(batch.AddWrite(
                regDesc, src, kBlockSize, static_cast<off_t>(i * kBlockSize)));
        }
        EXPECT_EQ(batch.Wait(), 0);

        batch.Reset();
        for (size_t i = 0; i < kSlots; ++i)
        {
            uint8_t* dst = readBuf.data() + i * kBlockSize;
            ASSERT_TRUE(batch.AddRead(
                regDesc, dst, kBlockSize, static_cast<off_t>(i * kBlockSize)));
        }
        EXPECT_EQ(batch.Wait(), 0);

        for (size_t i = 0; i < kSlots; ++i)
        {
            ASSERT_EQ(batch.Result(i), static_cast<int>(kBlockSize));
            ExpectPattern(
                readBuf.data() + i * kBlockSize, kBlockSize, static_cast<uint32_t>(i), 7);
        }
        EXPECT_EQ(batch.PendingCqes(), 0);
        EXPECT_EQ(coop::GetUring()->PendingOps(), baselinePending);
    });
}

TEST(IoBatchTest, PartialFailureErrorCounting)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        TempFile tmp(4096);
        coop::io::Descriptor goodDesc(tmp.Release());
        coop::io::Descriptor badDesc(coop::io::borrowed, -1);

        uint8_t writeData[256];
        FillPattern(writeData, sizeof(writeData), 42);
        ASSERT_EQ(coop::io::Write(goodDesc, writeData, sizeof(writeData), 0), 256);

        uint8_t outGood0[256]{};
        uint8_t outBad[256]{};
        uint8_t outGood1[256]{};

        coop::io::StaticBatch<3> batch(ctx);
        ASSERT_TRUE(batch.AddRead(goodDesc, outGood0, sizeof(outGood0), 0));
        ASSERT_TRUE(batch.AddRead(badDesc, outBad, sizeof(outBad), 0));
        ASSERT_TRUE(batch.AddRead(goodDesc, outGood1, sizeof(outGood1), 0));

        EXPECT_EQ(batch.Wait(), 1);
        EXPECT_EQ(batch.Result(0), 256);
        EXPECT_LT(batch.Result(1), 0);
        EXPECT_EQ(batch.Result(2), 256);
        ExpectPattern(outGood0, sizeof(outGood0), 42);
        ExpectPattern(outGood1, sizeof(outGood1), 42);
    });
}

TEST(IoBatchTest, WaitKillCancelsAndDrainsSlowPipeReads)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        int const baselinePending = SteadyStatePendingOps();
        constexpr size_t kPipes = 8;
        RawPipe pipes[kPipes];

        // Prime two pipes so their reads can complete immediately while the remaining six park
        // inside the kernel awaiting cancellation.
        //
        ASSERT_EQ(::write(pipes[0].fds[1], "ABCD", 4), 4);
        ASSERT_EQ(::write(pipes[3].fds[1], "WXYZ", 4), 4);

        coop::Signal armed(ctx);
        coop::Signal finished(ctx);
        coop::Context::Handle workerHandle;

        int waitErrors = -1;
        std::array<int, kPipes> slotResults{};
        std::array<std::array<char, 16>, kPipes> callerBuffers{};
        for (auto& b : callerBuffers)
        {
            b.fill('\x5A');
        }

        bool const spawned = coop::Spawn([&](coop::Context* worker)
        {
            coop::io::Descriptor readDescs[kPipes] = {
                { coop::io::borrowed, pipes[0].fds[0] },
                { coop::io::borrowed, pipes[1].fds[0] },
                { coop::io::borrowed, pipes[2].fds[0] },
                { coop::io::borrowed, pipes[3].fds[0] },
                { coop::io::borrowed, pipes[4].fds[0] },
                { coop::io::borrowed, pipes[5].fds[0] },
                { coop::io::borrowed, pipes[6].fds[0] },
                { coop::io::borrowed, pipes[7].fds[0] },
            };

            coop::io::StaticBatch<kPipes> batch(worker);
            for (size_t i = 0; i < kPipes; ++i)
            {
                ASSERT_TRUE(batch.AddRead(
                    readDescs[i], callerBuffers[i].data(), 4, 0));
            }

            armed.Notify(worker, false);
            waitErrors = batch.WaitKill();
            for (size_t i = 0; i < kPipes; ++i)
            {
                slotResults[i] = batch.Result(i);
            }
            finished.Notify(worker, false);
        }, &workerHandle);
        ASSERT_TRUE(spawned);

        armed.Wait(ctx);
        workerHandle.Kill();
        finished.Wait(ctx);

        EXPECT_EQ(coop::GetUring()->PendingOps(), baselinePending);
        EXPECT_GE(waitErrors, 6);

        // Write into the previously empty pipes AFTER WaitKill() has returned to prove no
        // lingering kernel read can DMA into callerBuffers.
        //
        for (size_t i = 0; i < kPipes; ++i)
        {
            if (i == 0 || i == 3)
            {
                if (slotResults[i] == 4)
                {
                    char const* expected = (i == 0) ? "ABCD" : "WXYZ";
                    EXPECT_EQ(std::memcmp(callerBuffers[i].data(), expected, 4), 0);
                }
                else
                {
                    EXPECT_EQ(slotResults[i], -ECANCELED);
                }
            }
            else
            {
                EXPECT_EQ(slotResults[i], -ECANCELED);
                ASSERT_EQ(::write(pipes[i].fds[1], "LATE", 4), 4);
                for (size_t b = 0; b < 4; ++b)
                {
                    EXPECT_EQ(callerBuffers[i][b], '\x5A');
                }
            }
        }
    });
}

TEST(IoBatchTest, DestructorDrainsInFlightOpsOnKilledContext)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        int const baselinePending = SteadyStatePendingOps();
        constexpr size_t kPipes = 8;
        RawPipe pipes[kPipes];

        coop::Signal submitted(ctx);
        coop::Signal parkForever(ctx);
        coop::Signal exited(ctx);
        coop::Context::Handle workerHandle;

        bool const spawned = coop::Spawn([&](coop::Context* worker)
        {
            {
                coop::io::Descriptor readDescs[kPipes] = {
                    { coop::io::borrowed, pipes[0].fds[0] },
                    { coop::io::borrowed, pipes[1].fds[0] },
                    { coop::io::borrowed, pipes[2].fds[0] },
                    { coop::io::borrowed, pipes[3].fds[0] },
                    { coop::io::borrowed, pipes[4].fds[0] },
                    { coop::io::borrowed, pipes[5].fds[0] },
                    { coop::io::borrowed, pipes[6].fds[0] },
                    { coop::io::borrowed, pipes[7].fds[0] },
                };

                char stackBuffers[kPipes][16]{};
                coop::io::StaticBatch<kPipes> batch(worker);
                for (size_t i = 0; i < kPipes; ++i)
                {
                    ASSERT_TRUE(batch.AddRead(readDescs[i], stackBuffers[i], 8, 0));
                }

                // Flush SQEs into the kernel, then park on a kill-aware wait WITHOUT calling
                // batch.Wait(). When killed, ~StaticBatch() -> ~Batch() must cancel and drain
                // all 8 operations unconditionally on the killed context before stackBuffers
                // goes out of scope.
                //
                coop::GetUring()->Submit();
                submitted.Notify(worker, false);
                auto res = coop::CoordinateWithKill(worker, &parkForever);
                EXPECT_TRUE(res.Killed());
            }
            exited.Notify(worker, false);
        }, &workerHandle);
        ASSERT_TRUE(spawned);

        submitted.Wait(ctx);
        workerHandle.Kill();
        exited.Wait(ctx);

        EXPECT_EQ(coop::GetUring()->PendingOps(), baselinePending);

        // If any kernel read remained armed on the pipes, writing 4 bytes here would be
        // consumed by that phantom reader instead of staying readable in the pipe buffer.
        //
        for (size_t i = 0; i < kPipes; ++i)
        {
            ASSERT_EQ(::write(pipes[i].fds[1], "SAFE", 4), 4);
            char verify[4]{};
            ASSERT_EQ(::read(pipes[i].fds[0], verify, 4), 4);
            EXPECT_EQ(std::memcmp(verify, "SAFE", 4), 0);
        }
    });
}

TEST(IoBatchTest, DontCacheReadWriteAndBatchAcrossDiskAndMemfd)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        bool const supported = coop::io::DontCacheSupported();
        int const filtered = coop::io::FilterSupportedRwFlags(coop::io::kRwfDontCache);
        if (supported)
        {
            EXPECT_EQ(filtered, coop::io::kRwfDontCache);
        }
        else
        {
            EXPECT_EQ(filtered, 0);
        }
        // Unrelated flags pass through untouched.
        //
        EXPECT_EQ(coop::io::FilterSupportedRwFlags(0), 0);

        // 1. Disk-backed temp file: verify Pwrite/Pread, WriteFlags/ReadFlags, and StaticBatch
        //    with kRwfDontCache regardless of host kernel version.
        //
        constexpr size_t kBlockSize = 4096;
        constexpr size_t kBlocks = 8;
        TempFile diskFile(kBlocks * kBlockSize);
        coop::io::Descriptor diskDesc(diskFile.Release());

        std::vector<uint8_t> src(kBlockSize);
        std::vector<uint8_t> dst(kBlockSize, 0);
        FillPattern(src.data(), kBlockSize, 101);

        ASSERT_EQ(coop::io::Pwrite(diskDesc, src.data(), kBlockSize, 0,
                                   coop::io::kRwfDontCache),
                  static_cast<int>(kBlockSize));
        ASSERT_EQ(coop::io::Pread(diskDesc, dst.data(), kBlockSize, 0,
                                  coop::io::kRwfDontCache),
                  static_cast<int>(kBlockSize));
        ExpectPattern(dst.data(), kBlockSize, 101);

        FillPattern(src.data(), kBlockSize, 202);
        std::memset(dst.data(), 0, kBlockSize);
        ASSERT_EQ(coop::io::WriteFlags(diskDesc, src.data(), kBlockSize, kBlockSize,
                                       coop::io::kRwfDontCache),
                  static_cast<int>(kBlockSize));
        ASSERT_EQ(coop::io::ReadFlags(diskDesc, dst.data(), kBlockSize, kBlockSize,
                                      coop::io::kRwfDontCache),
                  static_cast<int>(kBlockSize));
        ExpectPattern(dst.data(), kBlockSize, 202);

        std::vector<uint8_t> batchWrite(kBlocks * kBlockSize);
        std::vector<uint8_t> batchRead(kBlocks * kBlockSize, 0);
        coop::io::StaticBatch<kBlocks> batch(ctx);
        for (size_t i = 0; i < kBlocks; ++i)
        {
            uint8_t* w = batchWrite.data() + i * kBlockSize;
            FillPattern(w, kBlockSize, static_cast<uint32_t>(300 + i));
            ASSERT_TRUE(batch.AddWrite(diskDesc, w, kBlockSize,
                                       static_cast<off_t>(i * kBlockSize),
                                       coop::io::kRwfDontCache));
        }
        ASSERT_EQ(batch.Wait(), 0);

        batch.Reset();
        for (size_t i = 0; i < kBlocks; ++i)
        {
            uint8_t* r = batchRead.data() + i * kBlockSize;
            ASSERT_TRUE(batch.AddRead(diskDesc, r, kBlockSize,
                                      static_cast<off_t>(i * kBlockSize),
                                      coop::io::kRwfDontCache));
        }
        ASSERT_EQ(batch.Wait(), 0);
        for (size_t i = 0; i < kBlocks; ++i)
        {
            ASSERT_EQ(batch.Result(i), static_cast<int>(kBlockSize));
            ExpectPattern(
                batchRead.data() + i * kBlockSize, kBlockSize, static_cast<uint32_t>(300 + i));
        }

        // 2. Memory-backed memfd (tmpfs/shmem lacks FOP_DONTCACHE even on Linux 6.14+): verify
        //    per-descriptor filtering strips kRwfDontCache cleanly so both single ops and Batch
        //    succeed without -EOPNOTSUPP.
        //
        int const memFd = ::memfd_create("coop_dontcache_test", MFD_CLOEXEC);
        if (memFd >= 0)
        {
            ASSERT_EQ(::ftruncate(memFd, static_cast<off_t>(2 * kBlockSize)), 0);
            coop::io::Descriptor memDesc(memFd);
            EXPECT_EQ(coop::io::FilterSupportedRwFlags(memDesc, coop::io::kRwfDontCache), 0);

            FillPattern(src.data(), kBlockSize, 404);
            std::memset(dst.data(), 0, kBlockSize);
            ASSERT_EQ(coop::io::Pwrite(memDesc, src.data(), kBlockSize, 0,
                                       coop::io::kRwfDontCache),
                      static_cast<int>(kBlockSize));
            ASSERT_EQ(coop::io::Pread(memDesc, dst.data(), kBlockSize, 0,
                                      coop::io::kRwfDontCache),
                      static_cast<int>(kBlockSize));
            ExpectPattern(dst.data(), kBlockSize, 404);

            batch.Reset();
            ASSERT_TRUE(batch.AddWrite(memDesc, src.data(), kBlockSize, kBlockSize,
                                       coop::io::kRwfDontCache));
            ASSERT_EQ(batch.Wait(), 0);
            ASSERT_EQ(batch.Result(0), static_cast<int>(kBlockSize));
        }
    });
}
