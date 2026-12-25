#include <cerrno>
#include <chrono>
#include <cstring>
#include <liburing.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include <gtest/gtest.h>

#include "coop/context.h"
#include "coop/cooperator.h"
#include "coop/cooperator_configuration.h"
#include "coop/coordinator.h"
#include "coop/self.h"
#include "coop/signal.h"
#include "coop/thread.h"
#include "coop/time/sleep.h"

#include "coop/io/armed_handle.h"
#include "coop/io/buf_lease.h"
#include "coop/io/buffer_ring.h"
#include "coop/io/descriptor.h"
#include "coop/io/handle.h"
#include "coop/io/send.h"
#include "coop/io/uring.h"

#include "test_helpers.h"

namespace
{

struct SocketPair
{
    int fds[2];

    SocketPair()
    {
        int ret = socketpair(AF_UNIX, SOCK_STREAM, 0, fds);
        assert(ret == 0);
        std::ignore = ret;
    }

    ~SocketPair()
    {
        if (fds[0] >= 0) close(fds[0]);
        if (fds[1] >= 0) close(fds[1]);
    }
};

// A round-tripped stream drained through a single armed multishot recv. Each round writes a
// batch and drains exactly that many bytes, recycling each kernel-selected buffer back to the
// pool. A pool far smaller than the total bytes moved proves the recycle path: the same 16
// buffers serve every round, and the kernel never runs dry (enobufs stays 0). Exactly-once
// delivery is checked by reconstructing the full byte stream and comparing it to what was sent.
//
TEST(ArmedHandleTest, MultishotRecvDrainsStreamWithRecycle)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::io::BufferRing br(/*group=*/7, /*entries=*/16, /*bufSize=*/256);
        ASSERT_EQ(br.Register(*coop::GetUring()), 0);

        SocketPair sp;
        coop::io::Descriptor reader(sp.fds[0], coop::GetUring());

        coop::Coordinator coord;
        coop::io::ArmedHandle ah(ctx, reader, &br, &coord);
        ah.Arm();

        const char* kMsg = "0123456789ABCDEF";   // 16 bytes
        const int kMsgLen = 16;
        const int kRounds = 50;
        const int kPerRound = 4;

        std::string expected;
        std::string received;

        for (int r = 0; r < kRounds; r++)
        {
            for (int m = 0; m < kPerRound; m++)
            {
                ASSERT_EQ(::write(sp.fds[1], kMsg, kMsgLen), (ssize_t)kMsgLen);
                expected.append(kMsg, kMsgLen);
            }

            long roundBytes = (long)kPerRound * kMsgLen;
            long got = 0;
            while (got < roundBytes)
            {
                coop::io::ArmedHandle::Chunk c;
                int n = ah.Next(&c);
                ASSERT_GT(n, 0);                     // a data chunk
                received.append(c.data, n);
                got += n;
            }
        }

        EXPECT_EQ(received, expected);               // exactly-once, in order
        EXPECT_EQ(ah.Enobufs(), 0u);                 // recycle kept the pool full
        EXPECT_GE(ah.Delivered(), (uint64_t)kRounds);

        // ah is destroyed here while still armed -- exercises Cancel + Flash drain through the
        // destructor without stranding the held coordinator.
    });
}

// Peer close surfaces as a zero-length terminal chunk; the stream is then finished.
//
TEST(ArmedHandleTest, MultishotRecvReportsEof)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::io::BufferRing br(7, 16, 256);
        ASSERT_EQ(br.Register(*coop::GetUring()), 0);

        SocketPair sp;
        coop::io::Descriptor reader(sp.fds[0], coop::GetUring());

        coop::Coordinator coord;
        coop::io::ArmedHandle ah(ctx, reader, &br, &coord);
        ah.Arm();

        const char* kMsg = "ping";
        ASSERT_EQ(::write(sp.fds[1], kMsg, 4), (ssize_t)4);

        coop::io::ArmedHandle::Chunk c;
        int n = ah.Next(&c);
        ASSERT_EQ(n, 4);
        EXPECT_EQ(memcmp(c.data, kMsg, 4), 0);

        // Close the writer; the multishot delivers a zero-length completion.
        //
        close(sp.fds[1]);
        sp.fds[1] = -1;

        n = ah.Next(&c);
        EXPECT_EQ(n, 0);
        EXPECT_FALSE(ah.Armed());
    });
}

// Calibration (the RED case): with a pool smaller than the in-flight bytes and no recycling, the
// kernel exhausts the pool and the armed recv surfaces -ENOBUFS. This is the negative control
// that proves the enobufs==0 assertion above is real, not green-by-construction.
//
TEST(ArmedHandleTest, PoolExhaustionSurfacesEnobufs)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::io::BufferRing br(7, /*entries=*/4, /*bufSize=*/256);
        ASSERT_EQ(br.Register(*coop::GetUring()), 0);

        SocketPair sp;
        coop::io::Descriptor reader(sp.fds[0], coop::GetUring());

        coop::Coordinator coord;
        coop::io::ArmedHandle ah(ctx, reader, &br, &coord);
        ah.Arm();

        // 1600 bytes against a 4 * 256 = 1024-byte pool. Deliberately do NOT drain (no Next), so
        // no buffer is recycled and the pool must run dry.
        //
        std::string blob(200, 'x');
        for (int i = 0; i < 8; i++)
        {
            ASSERT_EQ(::write(sp.fds[1], blob.data(), blob.size()), (ssize_t)blob.size());
        }

        // Drive the cooperator's Poll without consuming: each yield lets the scheduler submit the
        // multishot and process completions until the pool is exhausted.
        //
        for (int i = 0; i < 20 && ah.Armed(); i++)
        {
            ctx->Yield();
        }

        EXPECT_GT(ah.Enobufs(), 0u);
        EXPECT_FALSE(ah.Armed());
    });
}

// A shared pool must retain its full capacity when a receiver exits with queued data,
// including when Next() has handed one buffer to its caller but has not recycled it yet.
//
TEST(ArmedHandleTest, SharedPoolSurvivesUnreadHandleDestruction)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::io::BufferRing br(7, /*entries=*/4, /*bufSize=*/256);
        ASSERT_EQ(br.Register(*coop::GetUring()), 0);
        const std::string blob(1600, 'x');

        for (bool consumeChunk : {false, true})
        {
            SCOPED_TRACE(consumeChunk ? "one chunk consumed" : "wholly unread");
            {
                SocketPair sp;
                coop::io::Descriptor reader(sp.fds[0], coop::GetUring());
                sp.fds[0] = -1; // Descriptor owns the read fd.
                coop::Coordinator coord;
                coop::io::ArmedHandle ah(ctx, reader, &br, &coord);
                ah.Arm();
                ASSERT_EQ(::write(sp.fds[1], blob.data(), blob.size()), (ssize_t)blob.size());

                // Leave the CQE queue unread until all four buffers are checked out and
                // the kernel has terminated the multishot with ENOBUFS.
                //
                auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
                while (ah.Armed() && std::chrono::steady_clock::now() < deadline)
                {
                    ctx->Yield(true);
                }
                ASSERT_FALSE(ah.Armed());
                ASSERT_GT(ah.Enobufs(), 0u);
                ASSERT_EQ(ah.Delivered(), br.Entries());

                if (consumeChunk)
                {
                    coop::io::ArmedHandle::Chunk c;
                    ASSERT_GT(ah.Next(&c), 0);
                }
            }

            // Reuse the same registered ring without recreating it. Queue a full pool
            // before consuming anything: recovering only one buffer cannot pass.
            //
            SocketPair sp;
            coop::io::Descriptor reader(sp.fds[0], coop::GetUring());
            sp.fds[0] = -1;
            coop::Coordinator coord;
            coop::io::ArmedHandle ah(ctx, reader, &br, &coord);
            ah.Arm();
            ASSERT_EQ(::write(sp.fds[1], blob.data(), blob.size()), (ssize_t)blob.size());

            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            while (ah.Armed() && std::chrono::steady_clock::now() < deadline)
            {
                ctx->Yield(true);
            }
            ASSERT_FALSE(ah.Armed());
            ASSERT_GT(ah.Enobufs(), 0u);
            ASSERT_EQ(ah.Delivered(), br.Entries());

            bool seen[4]{};
            coop::io::ArmedHandle::Chunk c;
            for (uint32_t i = 0; i < br.Entries(); ++i)
            {
                int n = ah.Next(&c);
                ASSERT_GT(n, 0);
                ASSERT_GE(c.bid, 0);
                ASSERT_LT(uint32_t(c.bid), br.Entries());
                EXPECT_FALSE(seen[c.bid]);
                seen[c.bid] = true;
                EXPECT_EQ(std::string(c.data, n), blob.substr(0, n));
            }
            EXPECT_EQ(ah.Next(&c), -ENOBUFS);
        }
    });
}

// Uring::Init registers a default buffer ring when the configuration asks for one and the kernel
// supports pbuf rings. Exercises the feature-probe wiring end to end: the configured ring is
// reachable via GetBufferRing() and an armed recv that names no explicit ring drains a stream
// through it. (On a kernel without pbuf-ring support GetBufferRing() would be null; this host has
// it, so we assert the registered path.)
//
TEST(ArmedHandleTest, InitRegistersDefaultBufferRing)
{
    coop::CooperatorConfiguration cfg;
    cfg.uring.bufferRingEntries = 16;
    cfg.uring.bufferRingBufSize = 256;
    cfg.uring.bufferRingGroup = 5;

    coop::Cooperator cooperator(cfg);
    coop::Thread thread(&cooperator);

    cooperator.SubmitSync([](coop::Context* ctx)
    {
        coop::io::BufferRing* br = coop::GetUring()->GetBufferRing();
        ASSERT_NE(br, nullptr);
        EXPECT_EQ(br->Group(), 5);
        EXPECT_EQ(br->Entries(), 16u);

        SocketPair sp;
        coop::io::Descriptor reader(sp.fds[0], coop::GetUring());

        coop::Coordinator coord;
        coop::io::ArmedHandle ah(ctx, reader, br, &coord);
        ah.Arm();

        const char* kMsg = "default-ring";
        const int kLen = 12;
        ASSERT_EQ(::write(sp.fds[1], kMsg, kLen), (ssize_t)kLen);

        coop::io::ArmedHandle::Chunk c;
        int n = ah.Next(&c);
        ASSERT_EQ(n, kLen);
        EXPECT_EQ(memcmp(c.data, kMsg, kLen), 0);
    });

    cooperator.Shutdown();
}

// Helper to synthesize a multishot recv CQE for deterministic testing of Linux 6.10+
// IORING_RECVSEND_BUNDLE and Linux 6.12+ IOU_PBUF_RING_INC on any host kernel version.
//
io_uring_cqe MakePbufCqe(int32_t res, uint16_t bid, bool more = true, bool bufMore = false)
{
    io_uring_cqe cqe{};
    cqe.res = res;
    cqe.flags = IORING_CQE_F_BUFFER | (uint32_t(bid) << IORING_CQE_BUFFER_SHIFT);
    if (more)
    {
        cqe.flags |= IORING_CQE_F_MORE;
    }
    if (bufMore)
    {
        cqe.flags |= IORING_CQE_F_BUF_MORE;
    }
    return cqe;
}

TEST(ArmedHandleTest, IncrementalRingPacksManySmallSlicesIntoFourSlotsWithoutEnobufs)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        // Part 1: live kernel socket traffic with incremental=true (uses native IOU_PBUF_RING_INC
        // on Linux 6.12+ and transparent classic fallback on older kernels).
        //
        {
            coop::io::BufferRing liveBr(17, /*entries=*/4, /*bufSize=*/4096, /*incremental=*/true);
            ASSERT_EQ(liveBr.Register(*coop::GetUring()), 0);

            SocketPair sp;
            coop::io::Descriptor reader(sp.fds[0], coop::GetUring());
            sp.fds[0] = -1;
            coop::Coordinator coord;
            coop::io::ArmedHandle ah(ctx, reader, &liveBr, &coord);
            ah.Arm();

            if (liveBr.IsIncremental())
            {
                // On 6.12+, 64 distinct 64B writes (4096B total) pack into the 4-slot 4096B ring
                // even before consuming a single chunk, whereas classic mode exhausts after 4 CQEs.
                //
                std::string expected;
                for (int i = 0; i < 64; ++i)
                {
                    std::string msg(64, char('A' + (i % 26)));
                    ASSERT_EQ(::write(sp.fds[1], msg.data(), msg.size()), (ssize_t)msg.size());
                    expected += msg;
                }
                std::string got;
                while (got.size() < expected.size())
                {
                    coop::io::ArmedHandle::Chunk c{};
                    int n = ah.Next(&c);
                    ASSERT_GT(n, 0);
                    got.append(c.data, n);
                }
                EXPECT_EQ(got, expected);
                EXPECT_EQ(ah.Enobufs(), 0u);
            }
            else
            {
                // Pre-6.12 fallback: stream 32 small messages in lockstep over the 4-slot ring.
                //
                for (int i = 0; i < 32; ++i)
                {
                    std::string msg(48, char('a' + (i % 26)));
                    ASSERT_EQ(::write(sp.fds[1], msg.data(), msg.size()), (ssize_t)msg.size());
                    coop::io::ArmedHandle::Chunk c{};
                    int n = ah.Next(&c);
                    ASSERT_EQ(n, 48);
                    EXPECT_EQ(std::string_view(c.data, n), msg);
                }
                EXPECT_EQ(ah.Enobufs(), 0u);
            }
        }

        // Part 2: deterministic 6.12 IOU_PBUF_RING_INC stream packing 120 variable-size 32B-100B
        // slices (~7.9 KiB total) into a 4-slot 4096B BufferRing before draining any Next(),
        // exercising sub-slot offsets, dynamic m_queue expansion, and wraparound across all 4 slots.
        //
        coop::io::BufferRing br(18, /*entries=*/4, /*bufSize=*/4096);
        ASSERT_EQ(br.Register(*coop::GetUring()), 0);
        br.SetIncrementalForTest(true);

        SocketPair sp;
        coop::io::Descriptor reader(sp.fds[0], coop::GetUring());
        sp.fds[0] = -1;
        coop::Coordinator coord;
        coop::io::ArmedHandle ah(ctx, reader, &br, &coord);
        ah.Arm();

        for (int round = 0; round < 3; ++round)
        {
            std::string expected;
            struct ExpectedSlice
            {
                uint16_t bid;
                uint32_t offset;
                uint32_t len;
            };
            std::vector<ExpectedSlice> meta;

            uint16_t curBid = uint16_t((round * 2) % 4);
            uint32_t curOff = 0;

            for (int i = 0; i < 120; ++i)
            {
                uint32_t len = 32 + uint32_t((i * 17 + round * 7) % 69); // 32B..100B
                if (curOff + len > br.BufSize())
                {
                    // shouldn't happen within 2 x 4096B slots for 120 * <=100B (~7900B <= 8192B),
                    // but handle boundary cleanly if reached.
                    curBid = uint16_t((curBid + 1) % 4);
                    curOff = 0;
                }

                // Look ahead to decide whether the next message also fits in curBid.
                //
                uint32_t nextLen = 32 + uint32_t(((i + 1) * 17 + round * 7) % 69);
                bool isLast = (i == 119);
                bool bufMore = !isLast && (curOff + len + nextLen <= br.BufSize());

                char* dst = br.Buffer(curBid) + curOff;
                for (uint32_t k = 0; k < len; ++k)
                {
                    char ch = char('0' + ((i + k + round) % 43));
                    dst[k] = ch;
                    expected.push_back(ch);
                }

                meta.push_back({curBid, curOff, len});
                io_uring_cqe cqe = MakePbufCqe(int32_t(len), curBid, /*more=*/true, bufMore);
                ah.OnCqe(&cqe);

                if (bufMore)
                {
                    curOff += len;
                }
                else
                {
                    curBid = uint16_t((curBid + 1) % 4);
                    curOff = 0;
                }
            }

            ASSERT_EQ(ah.QueuedCount(), 120u);
            std::string received;
            for (size_t i = 0; i < meta.size(); ++i)
            {
                coop::io::ArmedHandle::Chunk c{};
                int n = ah.Next(&c);
                ASSERT_EQ(n, int(meta[i].len));
                EXPECT_EQ(c.bid, int32_t(meta[i].bid));
                EXPECT_EQ(c.data, br.Buffer(meta[i].bid) + meta[i].offset);
                received.append(c.data, n);
            }
            EXPECT_EQ(received, expected);
            EXPECT_EQ(ah.Enobufs(), 0u);
        }

        // Recycle the final chunk of round 2 by detaching and dropping it, then verify all 4 slots
        // have 0 remaining references.
        //
        ah.DetachCurrent().Reset();
        for (uint32_t b = 0; b < 4; ++b)
        {
            EXPECT_EQ(br.SlotRefs(b), 0u);
        }
    });
}

TEST(ArmedHandleTest, IncrementalTeardownWhileKernelRetainsTailAndBufLeaseSurvives)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::io::BufferRing br(19, /*entries=*/4, /*bufSize=*/4096);
        ASSERT_EQ(br.Register(*coop::GetUring()), 0);
        br.SetIncrementalForTest(true);

        coop::io::BufLease survivingLease;
        {
            SocketPair sp1;
            coop::io::Descriptor reader1(sp1.fds[0], coop::GetUring());
            sp1.fds[0] = -1;
            coop::Coordinator coord1;
            coop::io::ArmedHandle ah1(ctx, reader1, &br, &coord1);
            ah1.Arm();

            // Connection 1 receives two 64B slices in bid=0, both with F_BUF_MORE=1 so the kernel
            // still owns [128, 4096) of bid=0 in the shared ring.
            //
            std::memset(br.Buffer(0), 'L', 64);
            std::memset(br.Buffer(0) + 64, 'Q', 64);
            io_uring_cqe cqe1 = MakePbufCqe(64, 0, /*more=*/true, /*bufMore=*/true);
            io_uring_cqe cqe2 = MakePbufCqe(64, 0, /*more=*/true, /*bufMore=*/true);
            ah1.OnCqe(&cqe1);
            ah1.OnCqe(&cqe2);

            // Detach slice 1 into survivingLease, and leave slice 2 unread in ah1's queue when ah1
            // tears down!
            //
            ASSERT_EQ(ah1.Next(&survivingLease), 64);
            EXPECT_EQ(br.SlotRefs(0), 2u);
            EXPECT_FALSE(br.SlotKernelDone(0));
        }

        // ah1 is destroyed: unread slice 2 was released, survivingLease still holds 1 ref, and the
        // kernel still holds [128, 4096) of bid=0.
        //
        EXPECT_EQ(br.SlotRefs(0), 1u);
        EXPECT_FALSE(br.SlotKernelDone(0));
        EXPECT_EQ(br.SlotOffset(0), 128u);
        EXPECT_EQ(survivingLease.View(), std::string(64, 'L'));

        // Connection 2 sharing the same BufferRing receives the remaining 3968B tail of bid=0 with
        // F_BUF_MORE=0, retiring bid=0 on the kernel side.
        //
        {
            SocketPair sp2;
            coop::io::Descriptor reader2(sp2.fds[0], coop::GetUring());
            sp2.fds[0] = -1;
            coop::Coordinator coord2;
            coop::io::ArmedHandle ah2(ctx, reader2, &br, &coord2);
            ah2.Arm();

            std::memset(br.Buffer(0) + 128, 'T', 3968);
            io_uring_cqe cqe3 = MakePbufCqe(3968, 0, /*more=*/true, /*bufMore=*/false);
            ah2.OnCqe(&cqe3);

            coop::io::BufLease tailLease;
            ASSERT_EQ(ah2.Next(&tailLease), 3968);
            EXPECT_EQ(tailLease.Data(), br.Buffer(0) + 128);
            EXPECT_TRUE(br.SlotKernelDone(0));
            EXPECT_EQ(br.SlotRefs(0), 2u);

            // Drop connection 2's tailLease first: bid=0 MUST stay pinned for survivingLease!
            //
            tailLease.Reset();
            EXPECT_EQ(br.SlotRefs(0), 1u);
            EXPECT_EQ(survivingLease.View(), std::string(64, 'L'));
        }

        // Dropping survivingLease completes the final ref and recycles bid=0 cleanly.
        //
        survivingLease.Reset();
        EXPECT_EQ(br.SlotRefs(0), 0u);
        EXPECT_EQ(br.SlotOffset(0), 0u);
    });
}

TEST(ArmedHandleTest, BufLeaseZeroCopyRetentionOutOfOrderAndSurvivingTeardown)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::io::BufferRing br(21, /*entries=*/8, /*bufSize=*/256);
        ASSERT_EQ(br.Register(*coop::GetUring()), 0);

        std::vector<coop::io::BufLease> held;
        std::vector<std::string> expectedHeld;

        {
            SocketPair sp;
            coop::io::Descriptor reader(sp.fds[0], coop::GetUring());
            sp.fds[0] = -1;
            coop::Coordinator coord;
            coop::io::ArmedHandle ah(ctx, reader, &br, &coord);
            ah.Arm();

            // Retain 5 zero-copy leases via alternating DetachCurrent() and Next(BufLease*) while
            // cycling traffic through the remaining 3 slots of the 8-slot pool without ENOBUFS.
            //
            for (int i = 0; i < 5; ++i)
            {
                std::string payload(128, char('A' + i));
                ASSERT_EQ(::write(sp.fds[1], payload.data(), payload.size()), 128);

                if (i % 2 == 0)
                {
                    coop::io::ArmedHandle::Chunk c{};
                    ASSERT_EQ(ah.Next(&c), 128);
                    coop::io::BufLease lease = ah.DetachCurrent();
                    ASSERT_TRUE(lease.Valid());
                    EXPECT_FALSE(ah.DetachCurrent().Valid()); // idempotent once detached
                    held.push_back(std::move(lease));
                }
                else
                {
                    coop::io::BufLease lease;
                    ASSERT_EQ(ah.Next(&lease), 128);
                    ASSERT_TRUE(lease.Valid());
                    held.push_back(std::move(lease));
                }
                expectedHeld.push_back(payload);
            }

            // Stream 15 more messages through the remaining 3 slots without dropping the 5 held
            // leases — proves held leases stay untouched while unleased chunks recycle normally.
            //
            for (int r = 0; r < 15; ++r)
            {
                std::string transient(100, char('a' + (r % 26)));
                ASSERT_EQ(::write(sp.fds[1], transient.data(), transient.size()), 100);
                coop::io::ArmedHandle::Chunk c{};
                ASSERT_EQ(ah.Next(&c), 100);
                EXPECT_EQ(std::string_view(c.data, 100), transient);
            }
            EXPECT_EQ(ah.Enobufs(), 0u);

            // Queue 2 unread messages (into the remaining free slots) and destroy ArmedHandle
            // while the 5 BufLeases are STILL alive!
            //
            std::string unread(200, 'Z');
            ASSERT_EQ(::write(sp.fds[1], unread.data(), unread.size()), 200);
            for (int y = 0; y < 5 && ah.QueuedCount() == 0; ++y)
            {
                ctx->Yield(true);
            }
        }

        // All 5 leases survived ~ArmedHandle() without corruption or premature recycling.
        //
        for (size_t i = 0; i < held.size(); ++i)
        {
            EXPECT_EQ(held[i].View(), expectedHeld[i]) << "lease " << i;
        }

        // Drop leases out-of-order: 3, 0, 4, 1, 2.
        //
        for (size_t idx : {size_t(3), size_t(0), size_t(4), size_t(1), size_t(2)})
        {
            held[idx].Reset();
        }

        for (uint32_t b = 0; b < br.Entries(); ++b)
        {
            EXPECT_EQ(br.SlotRefs(b), 0u);
        }

        // Verify all 8 slots in the shared BufferRing are available to a fresh ArmedHandle.
        //
        SocketPair sp2;
        coop::io::Descriptor reader2(sp2.fds[0], coop::GetUring());
        sp2.fds[0] = -1;
        coop::Coordinator coord2;
        coop::io::ArmedHandle ah2(ctx, reader2, &br, &coord2);
        ah2.Arm();

        bool seen[8]{};
        std::vector<coop::io::BufLease> fullCheck(8);
        for (int b = 0; b < 8; ++b)
        {
            std::string msg(64, char('0' + b));
            ASSERT_EQ(::write(sp2.fds[1], msg.data(), msg.size()), 64);
            ASSERT_EQ(ah2.Next(&fullCheck[b]), 64);
            ASSERT_GE(fullCheck[b].Bid(), 0);
            ASSERT_LT(fullCheck[b].Bid(), 8);
            EXPECT_FALSE(seen[fullCheck[b].Bid()]);
            seen[fullCheck[b].Bid()] = true;
            EXPECT_EQ(fullCheck[b].View(), msg);
        }
        EXPECT_EQ(ah2.Delivered(), 8u);
    });
}

TEST(ArmedHandleTest, BufLeaseSyncCqeReleaseRecyclesPoolOnSendCompletion)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        // A 2-slot BufferRing serving 12 sequential zero-copy forwards without ever re-arming
        // proves Handle::SetSyncCqe(&BufLease::SyncCqeRelease) recycles each leased slot on send
        // completion (keep 1 spare slot so the kernel's inline post-recv buffer peek sees headroom).
        //
        coop::io::BufferRing br(22, /*entries=*/2, /*bufSize=*/256);
        ASSERT_EQ(br.Register(*coop::GetUring()), 0);

        SocketPair inbound;
        SocketPair outbound;
        coop::io::Descriptor inDesc(inbound.fds[0], coop::GetUring());
        inbound.fds[0] = -1;
        coop::io::Descriptor outDesc(outbound.fds[0], coop::GetUring());
        outbound.fds[0] = -1;

        coop::Coordinator armedCoord;
        coop::io::ArmedHandle ah(ctx, inDesc, &br, &armedCoord);
        ah.Arm();

        for (int round = 0; round < 12; ++round)
        {
            std::string msg = "zero-copy-forward-" + std::to_string(round);
            ASSERT_EQ(::write(inbound.fds[1], msg.data(), msg.size()), (ssize_t)msg.size());

            coop::io::BufLease lease;
            ASSERT_EQ(ah.Next(&lease), (int)msg.size());
            ASSERT_TRUE(lease.Valid());
            int32_t const leasedBid = lease.Bid();
            ASSERT_GE(leasedBid, 0);
            EXPECT_EQ(br.SlotRefs(uint32_t(leasedBid)), 1u);

            coop::Coordinator sendCoord;
            coop::io::Handle sendHandle(ctx, outDesc, &sendCoord);
            sendHandle.SetSyncCqe(&coop::io::BufLease::SyncCqeRelease, &lease);
            ASSERT_TRUE(coop::io::Send(sendHandle, lease.Data(), lease.Size()));
            ASSERT_EQ(sendHandle.Wait(), (int)msg.size());

            // SyncCqeRelease recycled the lease inside Handle::Finalize before Wait() returned.
            //
            EXPECT_FALSE(lease.Valid());
            EXPECT_EQ(br.SlotRefs(uint32_t(leasedBid)), 0u);

            char echoed[64]{};
            ASSERT_EQ(::read(outbound.fds[1], echoed, msg.size()), (ssize_t)msg.size());
            EXPECT_EQ(std::string_view(echoed, msg.size()), msg);
        }
        EXPECT_EQ(ah.Enobufs(), 0u);
    });
}

TEST(ArmedHandleTest, TimedNextReturnsEtimedoutAndStaysArmedForSubsequentData)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::io::BufferRing br(23, /*entries=*/8, /*bufSize=*/256);
        ASSERT_EQ(br.Register(*coop::GetUring()), 0);

        SocketPair sp;
        coop::io::Descriptor reader(sp.fds[0], coop::GetUring());
        sp.fds[0] = -1;
        coop::Coordinator coord;
        coop::io::ArmedHandle ah(ctx, reader, &br, &coord);
        ah.Arm();

        coop::io::ArmedHandle::Chunk c{};
        EXPECT_EQ(ah.Next(&c, std::chrono::milliseconds(10)), -ETIMEDOUT);
        EXPECT_TRUE(ah.Armed());
        EXPECT_EQ(c.bid, -1);

        coop::io::BufLease lease;
        EXPECT_EQ(ah.Next(&lease, std::chrono::milliseconds(10)), -ETIMEDOUT);
        EXPECT_TRUE(ah.Armed());
        EXPECT_FALSE(lease.Valid());

        // Now deliver data without calling Arm() again: the multishot remained armed across both
        // timeouts.
        //
        const char* kMsg1 = "resumed-chunk";
        ASSERT_EQ(::write(sp.fds[1], kMsg1, 13), 13);
        ASSERT_EQ(ah.Next(&c, std::chrono::seconds(1)), 13);
        EXPECT_EQ(std::string_view(c.data, 13), kMsg1);

        const char* kMsg2 = "resumed-lease";
        ASSERT_EQ(::write(sp.fds[1], kMsg2, 13), 13);
        ASSERT_EQ(ah.Next(&lease, std::chrono::seconds(1)), 13);
        EXPECT_EQ(lease.View(), kMsg2);
    });
}

TEST(ArmedHandleTest, NextKillCancelsWhileParkedAndPreservesUnreadSlotsAndTeardownSafety)
{
    test::RunInCooperator([](coop::Context* driver)
    {
        coop::io::BufferRing br(24, /*entries=*/4, /*bufSize=*/256);
        ASSERT_EQ(br.Register(*coop::GetUring()), 0);

        // Case 1: explicit kill while parked in NextKill(Chunk*) and NextKill(BufLease*, timeout).
        //
        for (bool useLease : {false, true})
        {
            SocketPair sp;
            bool parked = false;
            bool exitedCleanly = false;
            int observedResult = 0;
            coop::Context::Handle workerHandle;

            driver->GetCooperator()->Spawn([&](coop::Context* worker)
            {
                {
                    coop::io::Descriptor reader(sp.fds[0], coop::GetUring());
                    sp.fds[0] = -1;
                    coop::Coordinator coord;
                    coop::io::ArmedHandle ah(worker, reader, &br, &coord);
                    ah.Arm();
                    parked = true;
                    if (useLease)
                    {
                        coop::io::BufLease lease;
                        observedResult = ah.NextKill(&lease, std::chrono::seconds(5));
                        EXPECT_FALSE(lease.Valid());
                    }
                    else
                    {
                        coop::io::ArmedHandle::Chunk chunk{};
                        observedResult = ah.NextKill(&chunk);
                    }
                    EXPECT_TRUE(ah.Armed());
                }
                // ~ArmedHandle ran TeardownDrain() above on a killed context; m_coord remained
                // held so Cancel + Flash drained cleanly before signalling completion.
                exitedCleanly = true;
            }, &workerHandle);

            while (!parked)
            {
                driver->Yield(true);
            }
            // Give the worker one yield to enter CoordinateWithKill.
            //
            driver->Yield(true);
            workerHandle.Kill();

            while (!exitedCleanly)
            {
                driver->Yield(true);
            }
            EXPECT_EQ(observedResult, -ECANCELED);
        }

        // Case 2: unread queued slots remain intact when NextKill returns -ECANCELED, allowing
        // either post-kill non-kill Next() drain reads or clean pool reclamation in ~ArmedHandle.
        //
        {
            SocketPair sp;
            bool done = false;

            driver->GetCooperator()->Spawn([&](coop::Context* worker)
            {
                {
                    coop::io::Descriptor reader(sp.fds[0], coop::GetUring());
                    sp.fds[0] = -1;
                    coop::Coordinator coord;
                    coop::io::ArmedHandle ah(worker, reader, &br, &coord);
                    ah.Arm();

                    ASSERT_EQ(::write(sp.fds[1], "first!", 6), 6);
                    while (ah.QueuedCount() == 0)
                    {
                        worker->Yield(true);
                    }
                    ASSERT_GE(ah.QueuedCount(), 1u);

                    worker->KillSelf(coop::KillCause::Kill);

                    coop::io::ArmedHandle::Chunk c{};
                    EXPECT_EQ(ah.NextKill(&c), -ECANCELED);
                    EXPECT_GE(ah.QueuedCount(), 1u); // unread slot preserved

                    // Non-kill Next() still drains post-kill unread data!
                    //
                    int n = ah.Next(&c);
                    ASSERT_EQ(n, 6);
                    EXPECT_EQ(std::string_view(c.data, 6), "first!");

                    // Queue one more unread message before destruction to verify ~ArmedHandle cleanup.
                    //
                    ASSERT_EQ(::write(sp.fds[1], "second", 6), 6);
                    while (ah.QueuedCount() == 0)
                    {
                        worker->Yield(true);
                    }
                }
                done = true;
            });

            while (!done)
            {
                driver->Yield(true);
            }

            for (uint32_t b = 0; b < br.Entries(); ++b)
            {
                EXPECT_EQ(br.SlotRefs(b), 0u);
            }
        }

        // Case 3: context deadline vs call timeout in NextKill(..., timeout).
        //
        {
            SocketPair sp;
            bool done = false;

            driver->GetCooperator()->Spawn([&](coop::Context* worker)
            {
                {
                    coop::io::Descriptor reader(sp.fds[0], coop::GetUring());
                    sp.fds[0] = -1;
                    coop::Coordinator coord;
                    coop::io::ArmedHandle ah(worker, reader, &br, &coord);
                    ah.Arm();

                    // Shorter per-call timeout fires with -ETIMEDOUT while context deadline remains live.
                    //
                    worker->SetDeadline(worker->GetCooperator()->NowUs() + 2'000'000);
                    coop::io::ArmedHandle::Chunk c{};
                    EXPECT_EQ(ah.NextKill(&c, std::chrono::milliseconds(10)), -ETIMEDOUT);
                    EXPECT_FALSE(worker->IsKilled());

                    // Shorter context deadline expires first with -ECANCELED and KillCause::Deadline.
                    //
                    worker->SetDeadline(worker->GetCooperator()->NowUs() + 10'000);
                    EXPECT_EQ(ah.NextKill(&c, std::chrono::milliseconds(500)), -ECANCELED);
                    EXPECT_TRUE(worker->IsKilled());
                    EXPECT_EQ(worker->m_killCause, coop::KillCause::Deadline);
                }
                done = true;
            });

            while (!done)
            {
                driver->Yield(true);
            }
        }

        // Case 4: simultaneous Kill + CQE wakeup in the same turn before the parked consumer
        // resumes: MultiCoordinator's leftmost-wins cleanup releases m_coord, so NextSlot MUST
        // restore m_coord ownership while leaving the concurrently queued slot intact.
        //
        {
            SocketPair sp;
            bool parked = false;
            bool done = false;
            coop::io::ArmedHandle* armedPtr = nullptr;
            coop::Context::Handle workerHandle;

            driver->GetCooperator()->Spawn([&](coop::Context* worker)
            {
                {
                    coop::io::Descriptor reader(sp.fds[0], coop::GetUring());
                    sp.fds[0] = -1;
                    coop::Coordinator coord;
                    coop::io::ArmedHandle ah(worker, reader, &br, &coord);
                    ah.Arm();
                    armedPtr = &ah;
                    parked = true;

                    coop::io::ArmedHandle::Chunk c{};
                    EXPECT_EQ(ah.NextKill(&c), -ECANCELED);
                    EXPECT_EQ(ah.QueuedCount(), 1u);

                    // Drain the raced chunk post-kill and let ~ArmedHandle run TeardownDrain().
                    //
                    ASSERT_EQ(ah.Next(&c), 5);
                    EXPECT_EQ(std::string_view(c.data, 5), "raced");
                    armedPtr = nullptr;
                }
                done = true;
            }, &workerHandle);

            while (!parked)
            {
                driver->Yield(true);
            }
            driver->Yield(true); // worker is now blocked inside CoordinateWithKill

            ASSERT_NE(armedPtr, nullptr);
            std::memcpy(br.Buffer(0), "raced", 5);
            io_uring_cqe racedCqe = MakePbufCqe(5, /*bid=*/0, /*more=*/true);
            // Fire CQE wakeup first (Release(..., schedule=false) marks m_coord satisfied without
            // switching), then Kill() (which marks killSignal satisfied and switches to worker with
            // BOTH MultiCoordinator entries satisfied simultaneously!).
            //
            armedPtr->OnCqe(&racedCqe);
            workerHandle.Kill();

            while (!done)
            {
                driver->Yield(true);
            }
            for (uint32_t b = 0; b < br.Entries(); ++b)
            {
                EXPECT_EQ(br.SlotRefs(b), 0u);
            }
        }
    });
}

TEST(ArmedHandleTest, RecvSendBundleGuardFallbackAndMultiBuffer64KiBBurstDelivery)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        // Guard: bundle is automatically disabled on an incremental BufferRing.
        //
        {
            coop::io::BufferRing incBr(25, /*entries=*/4, /*bufSize=*/4096);
            ASSERT_EQ(incBr.Register(*coop::GetUring()), 0);
            incBr.SetIncrementalForTest(true);

            SocketPair sp;
            coop::io::Descriptor reader(sp.fds[0], coop::GetUring());
            sp.fds[0] = -1;
            coop::Coordinator coord;
            coop::io::ArmedHandle ah(ctx, reader, &incBr, &coord, /*bundle=*/true);
            EXPECT_FALSE(ah.BundleEnabled());
            ah.SetBundle(true);
            EXPECT_FALSE(ah.BundleEnabled());
        }

        // Live socket 4 x 64 KiB (256 KiB) stream with SetBundle(true) over 4 KiB pool slots.
        // Exercises native IORING_RECVSEND_BUNDLE on Linux 6.10+ and transparent -EINVAL runtime
        // fallback on older kernels.
        //
        {
            coop::io::BufferRing br(26, /*entries=*/32, /*bufSize=*/4096);
            ASSERT_EQ(br.Register(*coop::GetUring()), 0);

            SocketPair sp;
            coop::io::Descriptor reader(sp.fds[0], coop::GetUring());
            sp.fds[0] = -1;
            coop::Coordinator coord;
            coop::io::ArmedHandle ah(ctx, reader, &br, &coord, /*bundle=*/true);
            EXPECT_TRUE(ah.BundleEnabled());
            ah.Arm();

            constexpr size_t kBurstBytes = 64 * 1024;
            constexpr int kBursts = 4;
            std::string expected(kBurstBytes * kBursts, '\0');
            for (size_t i = 0; i < expected.size(); ++i)
            {
                expected[i] = char(33 + (i * 131) % 90);
            }

            std::thread writer([fd = sp.fds[1], &expected, kBurstBytes]()
            {
                size_t off = 0;
                while (off < expected.size())
                {
                    size_t step = std::min(kBurstBytes, expected.size() - off);
                    ssize_t w = ::write(fd, expected.data() + off, step);
                    if (w <= 0) break;
                    off += size_t(w);
                }
            });

            std::string received;
            received.reserve(expected.size());
            while (received.size() < expected.size())
            {
                coop::io::BufLease lease;
                int n = ah.Next(&lease);
                if (n == -ENOBUFS)
                {
                    ah.Arm();
                    continue;
                }
                ASSERT_GT(n, 0);
                received.append(lease.Data(), size_t(n));
            }
            writer.join();
            EXPECT_EQ(received, expected);
        }

        // Deterministic 6.10 IORING_RECVSEND_BUNDLE multi-buffer CQE unpacking across 16 x 4 KiB
        // slots (64 KiB single CQE) with ring wraparound AND scrambled m_ringOrder after
        // out-of-order BufLease returns, plus partial-tail bundle (10,000B = 4096 + 4096 + 1808).
        //
        {
            coop::io::BufferRing br(27, /*entries=*/16, /*bufSize=*/4096);
            ASSERT_EQ(br.Register(*coop::GetUring()), 0);

            SocketPair sp;
            coop::io::Descriptor reader(sp.fds[0], coop::GetUring());
            sp.fds[0] = -1;
            coop::Coordinator coord;
            coop::io::ArmedHandle ah(ctx, reader, &br, &coord, /*bundle=*/true);
            ah.Arm();

            // Check out the first 11 slots (0..10) so m_kernelHead advances to slot 11, then
            // drop those 11 leases in a scrambled order! The ring now holds:
            //   [11, 12, 13, 14, 15, 9, 3, 0, 7, 1, 10, 4, 2, 8, 5, 6]
            //
            std::vector<coop::io::BufLease> preLeases(11);
            for (int b = 0; b < 11; ++b)
            {
                io_uring_cqe single = MakePbufCqe(64, uint16_t(b), /*more=*/true);
                ah.OnCqe(&single);
                ASSERT_EQ(ah.Next(&preLeases[b]), 64);
            }
            int const returnPerm[11] = {9, 3, 0, 7, 1, 10, 4, 2, 8, 5, 6};
            for (int b : returnPerm)
            {
                preLeases[b].Reset();
            }

            uint16_t const expectedOrder[16] = {
                11, 12, 13, 14, 15, 9, 3, 0, 7, 1, 10, 4, 2, 8, 5, 6
            };

            // Populate all 16 slots in expectedOrder with distinct 4 KiB patterns (64 KiB total)
            // and deliver ONE bundled CQE with res = 65536 and starting bid = 11!
            //
            std::string expected64K;
            expected64K.reserve(65536);
            for (int idx = 0; idx < 16; ++idx)
            {
                uint16_t bid = expectedOrder[idx];
                char* dst = br.Buffer(bid);
                for (uint32_t k = 0; k < 4096; ++k)
                {
                    char ch = char('!' + ((idx * 37 + k) % 90));
                    dst[k] = ch;
                    expected64K.push_back(ch);
                }
            }

            io_uring_cqe bundle64K = MakePbufCqe(65536, /*bid=*/11, /*more=*/true);
            ah.OnCqe(&bundle64K);
            ASSERT_EQ(ah.QueuedCount(), 16u);

            std::string got64K;
            got64K.reserve(65536);
            for (int idx = 0; idx < 16; ++idx)
            {
                coop::io::BufLease lease;
                int n = ah.Next(&lease);
                ASSERT_EQ(n, 4096);
                EXPECT_EQ(lease.Bid(), int32_t(expectedOrder[idx]));
                got64K.append(lease.Data(), size_t(n));
            }
            EXPECT_EQ(got64K, expected64K);

            // Follow immediately with a non-multiple 10,000B bundle (4096 + 4096 + 1808) across
            // the first 3 recycled slots (expectedOrder[0..2] = 11, 12, 13).
            //
            uint32_t const partLens[3] = {4096, 4096, 1808};
            std::string expected10K;
            for (int idx = 0; idx < 3; ++idx)
            {
                uint16_t bid = expectedOrder[idx];
                char* dst = br.Buffer(bid);
                for (uint32_t k = 0; k < partLens[idx]; ++k)
                {
                    char ch = char('a' + ((idx * 11 + k) % 26));
                    dst[k] = ch;
                    expected10K.push_back(ch);
                }
            }

            io_uring_cqe bundle10K = MakePbufCqe(10000, /*bid=*/expectedOrder[0], /*more=*/true);
            ah.OnCqe(&bundle10K);
            ASSERT_EQ(ah.QueuedCount(), 3u);

            std::string got10K;
            for (int idx = 0; idx < 3; ++idx)
            {
                coop::io::ArmedHandle::Chunk c{};
                int n = ah.Next(&c);
                ASSERT_EQ(n, int(partLens[idx]));
                EXPECT_EQ(c.bid, int32_t(expectedOrder[idx]));
                got10K.append(c.data, size_t(n));
            }
            EXPECT_EQ(got10K, expected10K);
            ah.DetachCurrent().Reset();

            for (uint32_t b = 0; b < br.Entries(); ++b)
            {
                EXPECT_EQ(br.SlotRefs(b), 0u);
            }
        }
    });
}

} // namespace
