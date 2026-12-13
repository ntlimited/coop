#include <gtest/gtest.h>

#include <atomic>
#include <csignal>
#include <pthread.h>
#include <string>
#include <thread>
#include <sys/mman.h>
#include <unistd.h>

#include <cstring>

#include "coop/cooperator.h"
#include "coop/detail/stack_walk.h"
#include "coop/perf/sampler.h"
#include "coop/perf/seq_ring.h"
#include "test_helpers.h"

namespace
{

class StackWalkTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
        m_mapping = mmap(nullptr, 3 * m_page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        ASSERT_NE(m_mapping, MAP_FAILED);
        auto* stack = static_cast<char*>(m_mapping) + m_page;
        ASSERT_EQ(mprotect(stack, m_page, PROT_READ | PROT_WRITE), 0);
        m_bounds = {reinterpret_cast<uintptr_t>(stack),
                    reinterpret_cast<uintptr_t>(stack + m_page)};
    }

    void TearDown() override
    {
        if (m_mapping != MAP_FAILED) munmap(m_mapping, 3 * m_page);
    }

    uintptr_t Frame(size_t offset, uintptr_t next, uintptr_t pc)
    {
        auto* frame = reinterpret_cast<uintptr_t*>(m_bounds.lo + offset);
        frame[0] = next;
        frame[1] = pc;
        return reinterpret_cast<uintptr_t>(frame);
    }

    void* m_mapping{MAP_FAILED};
    size_t m_page{0};
    coop::detail::StackBounds m_bounds{0, 0};
    uintptr_t m_frames[8]{};
};

TEST_F(StackWalkTest, RequiresWholeFrameBeforeGuardPage)
{
    // The last aligned word is readable, but its return-address word is in PROT_NONE.
    auto fp = m_bounds.hi - sizeof(uintptr_t);
    EXPECT_EQ(coop::detail::WalkFrameChain(fp, m_bounds, m_frames, 8), 0);
    EXPECT_EQ(coop::detail::WalkFrameChain(m_bounds.hi, m_bounds, m_frames, 8), 0);
    EXPECT_EQ(coop::detail::WalkFrameChain(m_bounds.lo - sizeof(uintptr_t),
                                          m_bounds, m_frames, 8), 0);
    EXPECT_EQ(coop::detail::WalkFrameChain(UINTPTR_MAX - 7, m_bounds, m_frames, 8), 0);
}

TEST_F(StackWalkTest, IncludesCompleteLastFrame)
{
    auto fp = Frame(m_page - 2 * sizeof(uintptr_t), 0, 0x1234);
    EXPECT_EQ(coop::detail::WalkFrameChain(fp, m_bounds, m_frames, 8), 1);
    EXPECT_EQ(m_frames[0], 0x1234);
}

TEST_F(StackWalkTest, RejectsUnalignedAndNonIncreasingLinks)
{
    auto first = Frame(0, m_bounds.lo + 32, 0x1111);
    auto second = Frame(32, first, 0x2222); // cycle
    EXPECT_EQ(coop::detail::WalkFrameChain(first, m_bounds, m_frames, 8), 2);
    EXPECT_EQ(m_frames[0], 0x1111);
    EXPECT_EQ(m_frames[1], 0x2222);
    Frame(32, second, 0x2222); // self-link
    EXPECT_EQ(coop::detail::WalkFrameChain(second, m_bounds, m_frames, 8), 1);
    EXPECT_EQ(coop::detail::WalkFrameChain(first + 1, m_bounds, m_frames, 8), 0);
    Frame(0, second + 1, 0x1111);
    EXPECT_EQ(coop::detail::WalkFrameChain(first, m_bounds, m_frames, 8), 1);
}

TEST_F(StackWalkTest, StopsAtZeroReturnAndOutputLimit)
{
    auto first = Frame(0, m_bounds.lo + 32, 0x1111);
    Frame(32, 0, 0);
    EXPECT_EQ(coop::detail::WalkFrameChain(first, m_bounds, m_frames, 8), 1);
    Frame(32, 0, 0x2222);
    m_frames[1] = 0x3333;
    EXPECT_EQ(coop::detail::WalkFrameChain(first, m_bounds, m_frames, 1), 1);
    EXPECT_EQ(m_frames[1], 0x3333);
    EXPECT_EQ(coop::detail::WalkFrameChain(first, m_bounds, nullptr, 0), 0);
}

TEST_F(StackWalkTest, ChecksCompleteSavedRegisterRecord)
{
    uintptr_t pc = 0, fp = 0;
#if defined(__x86_64__)
    constexpr size_t words = 7, fpSlot = 5, pcSlot = 6;
#elif defined(__aarch64__)
    constexpr size_t words = 20, fpSlot = 0, pcSlot = 1;
#endif
    auto address = m_bounds.hi - words * sizeof(uintptr_t);
    auto* saved = reinterpret_cast<uintptr_t*>(address);
    saved[fpSlot] = 0x1234;
    saved[pcSlot] = 0x5678;
    EXPECT_TRUE(coop::detail::ReadSavedStack(address, m_bounds, pc, fp));
    EXPECT_EQ(pc, 0x5678);
    EXPECT_EQ(fp, 0x1234);
    EXPECT_FALSE(coop::detail::ReadSavedStack(address + sizeof(uintptr_t), m_bounds, pc, fp));
    EXPECT_FALSE(coop::detail::ReadSavedStack(m_bounds.hi, m_bounds, pc, fp));
    EXPECT_FALSE(coop::detail::ReadSavedStack(address + 1, m_bounds, pc, fp));
    EXPECT_FALSE(coop::detail::ReadSavedStack(0, m_bounds, pc, fp));
}

TEST_F(StackWalkTest, InterruptedWalkRequiresMatchingStack)
{
    auto fp = Frame(32, 0, 0x2222);
    EXPECT_EQ(coop::detail::WalkInterruptedStack(0x1111, fp, m_bounds.lo,
                                               m_bounds, m_frames, 8), 2);
    EXPECT_EQ(m_frames[0], 0x1111);
    EXPECT_EQ(m_frames[1], 0x2222);
    // A switch may have changed SP before Scheduled() is updated. Do not follow the FP even
    // if it happens to point inside the old context's segment.
    EXPECT_EQ(coop::detail::WalkInterruptedStack(0x1111, fp, m_bounds.hi,
                                               m_bounds, m_frames, 8), 1);
    EXPECT_EQ(coop::detail::WalkInterruptedStack(0x1111, m_bounds.hi, m_bounds.lo,
                                               {0, 0}, m_frames, 8), 1);
    // On the right stack, reject frames below the interrupted SP; FP == SP is valid.
    EXPECT_EQ(coop::detail::WalkInterruptedStack(0x1111, fp, fp + 16,
                                               m_bounds, m_frames, 8), 1);
    EXPECT_EQ(coop::detail::WalkInterruptedStack(0x1111, fp, fp,
                                               m_bounds, m_frames, 8), 2);
}

TEST(StackSamplingTest, NativeThreadWithoutKnownBoundsCapturesOnlyPc)
{
    coop::perf::ResetSamples();
    coop::perf::SetStackSubsample(1);
    ASSERT_TRUE(coop::perf::StartSampling(2, true));
    raise(SIGPROF);
    coop::perf::StopSampling();
    coop::perf::StackSample sample{};
    ASSERT_EQ(coop::perf::ReadStackSamples(&sample, 1), 1);
    EXPECT_FALSE(sample.owner.hasContext);
    EXPECT_EQ(sample.depth, 1);
    EXPECT_NE(sample.frames[0], 0);
    coop::perf::SetStackSubsample(10);
}

// The status API reads the sample rings long after the sampled contexts exited and their
// cooperator shut down. A sample therefore carries the names by value; holding the Context and
// Cooperator pointers made that read a use-after-free (a SEGV under ASan, where context stacks
// are unmapped on free). raise(SIGPROF) lands the handler on the victim context deterministically.
//
TEST(SamplerLifetimeTest, SamplesCarryNamesPastContextAndCooperatorLifetime)
{
    coop::perf::ResetSamples();
    coop::perf::SetStackSubsample(1);
    ASSERT_TRUE(coop::perf::StartSampling(2, true));
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::Spawn({.stackSize = 65536}, [](coop::Context* victim)
        {
            victim->SetName("sampler-victim");
            raise(SIGPROF);
        });
        ctx->JoinChildren();
    }, {.stackSize = 131072});
    coop::perf::StopSampling();
    coop::perf::SetStackSubsample(10);

    // The cooperator and every Context are gone now. Ring capacities as in sampler.cpp.
    constexpr size_t kPcRing = 8192, kStackRing = 2048;
    auto* pcs = new coop::perf::Sample[kPcRing];
    auto* stacks = new coop::perf::StackSample[kStackRing];
    size_t pcCount = coop::perf::ReadSamples(pcs, kPcRing);
    size_t stackCount = coop::perf::ReadStackSamples(stacks, kStackRing);
    size_t pcVictims = 0, stackVictims = 0;
    for (size_t i = 0; i < pcCount; i++)
        if (pcs[i].owner.ContextName() && !strcmp(pcs[i].owner.ContextName(), "sampler-victim"))
        {
            ++pcVictims;
            EXPECT_NE(pcs[i].owner.CooperatorName(), nullptr);
        }
    for (size_t i = 0; i < stackCount; i++)
        if (stacks[i].owner.ContextName() &&
            !strcmp(stacks[i].owner.ContextName(), "sampler-victim"))
            ++stackVictims;
    EXPECT_GE(pcVictims, 1u);
    EXPECT_GE(stackVictims, 1u);
    delete[] pcs;
    delete[] stacks;
}

// A reader must never return a slot the handler is in the middle of writing. Without the sequence
// check the half-written slot below comes back as the name "drainam-maint": the first six bytes
// of the new name over the tail of the old one, with the new pc beside the old timestamp.
//
coop::perf::Sample MakeSample(uint64_t id, const char* context)
{
    coop::perf::Sample s{};
    s.pc = 1000 + id;
    s.timestamp = 7 * id;
    s.owner.hasContext = true;
    s.owner.hasCooperator = true;
    strncpy(s.owner.contextName, context, coop::perf::SAMPLE_NAME_MAX - 1);
    strncpy(s.owner.cooperatorName, "coop", coop::perf::SAMPLE_NAME_MAX - 1);
    return s;
}

TEST(SeqRingTest, ReaderSkipsSlotWhileWriterIsMidWrite)
{
    constexpr size_t kCap = 8;
    coop::perf::SeqRing<coop::perf::Sample, kCap> ring;
    for (uint64_t i = 0; i < kCap; i++) ASSERT_TRUE(ring.Write(MakeSample(i, "stratum-maint")));

    // Ticket 8 reuses slot 0. Store pc and the first name bytes (words 0 and 1), stop.
    size_t ticket = ring.Claim();
    ASSERT_EQ(ticket, kCap);
    ASSERT_TRUE(ring.Begin(ticket));
    ring.StoreWords(ticket, MakeSample(kCap, "drainage-pool-x"), 2);

    coop::perf::Sample out[kCap];
    size_t n = ring.Read(out, kCap);
    // Tickets 1..7: ticket 0 was overwritten, ticket 8 is in flight.
    for (size_t i = 0; i < n; i++)
    {
        EXPECT_STREQ(out[i].owner.contextName, "stratum-maint");
        EXPECT_EQ(out[i].pc, 1000 + 1 + i);
        EXPECT_EQ(out[i].timestamp, 7 * (1 + i));
    }
    ASSERT_EQ(n, kCap - 1);

    // Finish the write: the sample appears whole, as the newest.
    ring.StoreWords(ticket, MakeSample(kCap, "drainage-pool-x"), ring.WORDS);
    ring.End(ticket);
    n = ring.Read(out, kCap);
    ASSERT_EQ(n, kCap);
    EXPECT_STREQ(out[kCap - 1].owner.contextName, "drainage-pool-x");
    EXPECT_EQ(out[kCap - 1].pc, 1000 + kCap);
    EXPECT_EQ(out[kCap - 1].timestamp, 7 * kCap);
}

// Two writers on one slot (a handler delayed by a whole lap): the older ticket is dropped, never
// interleaved with the newer one, whether the newer is in flight or complete.
//
TEST(SeqRingTest, DelayedWriterIsDroppedNotInterleaved)
{
    coop::perf::SeqRing<coop::perf::Sample, 4> ring;
    size_t late = ring.Claim();  // ticket 0, slot 0, not yet started
    for (uint64_t i = 1; i <= 4; i++) ring.Write(MakeSample(i, "newer"));  // ticket 4 reuses slot 0
    EXPECT_FALSE(ring.Begin(late));

    size_t inflight = ring.Claim();  // ticket 5, slot 1
    ASSERT_TRUE(ring.Begin(inflight));
    EXPECT_FALSE(ring.Begin(inflight + 4));  // slot 1 is mid-write: the lapping writer drops
    ring.End(inflight);
}

// A reader that validated ticket 0 of one sampling session and copies its first words, then a
// stop/Reset/start publishes a different ticket-0 sample in the same slot: the reader must not
// accept the splice. Sequences name a ticket for the life of the ring, so a reset session's first
// sample never repeats the previous session's.
//
TEST(SeqRingTest, ReaderPausedAcrossResetDoesNotAcceptTheNewSessionsSlot)
{
    coop::perf::SeqRing<coop::perf::Sample, 4> ring;
    ASSERT_TRUE(ring.Write(MakeSample(1, "session-one-context")));

    constexpr size_t kWords = coop::perf::SeqRing<coop::perf::Sample, 4>::WORDS;
    uint64_t local[kWords];
    ASSERT_TRUE(ring.ReadBegin(0));
    ring.ReadWords(0, local, 0, 2);  // pc and the first name bytes of session one

    // Session two fills the ring: some write of it reuses slot 0.
    ring.Reset();
    for (uint64_t i = 0; i < 4; i++) ASSERT_TRUE(ring.Write(MakeSample(2 + i, "other-session-context")));

    ring.ReadWords(0, local, 2, kWords);
    EXPECT_FALSE(ring.ReadEnd(0)) << "the reader would return a mix of two sessions";

    coop::perf::Sample out[4];
    ASSERT_EQ(ring.Read(out, 4), 4u);
    for (const auto& sample : out) EXPECT_STREQ(sample.owner.contextName, "other-session-context");
    EXPECT_EQ(ring.Total(), 4u);
}

// A sampling thread at a very high rate (SIGPROF sent by the reader itself) against a reader that
// checks every returned sample, PC ring and stack ring (both lap many times). Every name must be
// one of the two names the sampled context uses, every sample must be internally consistent, and
// the cooperator name must be the cooperator's.
//
TEST(SamplerStressTest, ReaderNeverSeesSplicedOrMixedSamples)
{
#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
    // ThreadSanitizer defers a signal until the target thread next calls an intercepted function,
    // which this loop never does; the ring test below covers the same publication under TSan.
    GTEST_SKIP() << "signal delivery is deferred under ThreadSanitizer";
#endif
#endif
    const std::string kA = "stratum-maint-worker";
    const std::string kB = "drain-aaaaaaaaaaaaaaaaaaa";  // 25 bytes, differs from kA at byte 0
    constexpr int kSignals = 30000;
    constexpr size_t kPcRing = 8192, kStackRing = 2048;

    std::atomic<pthread_t> target{};
    std::atomic<bool> targetSet{false}, stop{false};
    std::string coopName;

    coop::perf::ResetSamples();
    coop::perf::SetStackSubsample(1);
    ASSERT_TRUE(coop::perf::StartSampling(2, true));

    std::thread cooperatorThread([&]
    {
        test::RunInCooperator([&](coop::Context* ctx)
        {
            coopName = std::string(ctx->GetCooperator()->GetName()).substr(0, 31);
            target.store(pthread_self());
            targetSet.store(true);
            for (uint64_t i = 0; !stop.load(std::memory_order_relaxed); i++)
            {
                ctx->SetName((i & 1) ? kA.c_str() : kB.c_str());
                for (int spin = 0; spin < 50; spin = spin + 1) asm volatile("");
            }
        });
    });
    while (!targetSet.load()) std::this_thread::yield();

    auto* pcs = new coop::perf::Sample[kPcRing];
    auto* stacks = new coop::perf::StackSample[kStackRing];
    size_t pcSeen = 0, stackSeen = 0, bad = 0;
    auto good = [&](const coop::perf::SampleOwner& o)
    {
        return kA == o.contextName || kB == o.contextName;
    };
    for (int sent = 0; sent < kSignals; sent++)
    {
        pthread_kill(target.load(), SIGPROF);
        if (sent % 64 != 0) continue;
        size_t n = coop::perf::ReadSamples(pcs, kPcRing);
        for (size_t i = 0; i < n; i++)
        {
            const auto& o = pcs[i].owner;
            if (o.hasContext && !good(o)) ++bad;
            if (o.hasContext && coopName != o.cooperatorName) ++bad;
            if (pcs[i].pc == 0 || pcs[i].timestamp == 0) ++bad;
        }
        pcSeen += n;
        n = coop::perf::ReadStackSamples(stacks, kStackRing);
        for (size_t i = 0; i < n; i++)
        {
            const auto& o = stacks[i].owner;
            if (o.hasContext && !good(o)) ++bad;
            if (stacks[i].depth == 0 || stacks[i].depth > coop::perf::MAX_STACK_DEPTH) ++bad;
            if (stacks[i].timestamp == 0 || stacks[i].frames[0] == 0) ++bad;
        }
        stackSeen += n;
    }
    stop.store(true);
    cooperatorThread.join();
    coop::perf::StopSampling();
    coop::perf::SetStackSubsample(10);
    delete[] pcs;
    delete[] stacks;
    EXPECT_EQ(bad, 0u);
    EXPECT_GT(pcSeen, 0u);
    EXPECT_GT(stackSeen, 0u);
}

// Many writers on a tiny ring against a reader: the ring itself, with no signals, so the writers
// lap the reader constantly and collide on slots. Each sample's fields are a function of its id,
// so a mixture of two writes shows as a field that does not match.
//
TEST(SamplerStressTest, RingWritersAndReaderStayConsistentUnderOverwrite)
{
    constexpr size_t kCap = 16;
    constexpr uint64_t kPerWriter = 100000;
    static coop::perf::SeqRing<coop::perf::Sample, kCap> ring;
    const char* names[4] = {"stratum-maint-worker", "drain", "bg-compaction-0123456789", "x"};
    std::atomic<int> running{3};
    std::atomic<uint64_t> validated{0};

    std::thread writers[3];
    for (int w = 0; w < 3; w++)
    {
        writers[w] = std::thread([&, w]
        {
            for (uint64_t k = 1; k <= kPerWriter; k++)
            {
                uint64_t id = k * 4 + w;
                ring.Write(MakeSample(id, names[id % 4]));
            }
            running.fetch_sub(1);
        });
    }
    coop::perf::Sample out[kCap];
    uint64_t bad = 0;
    do
    {
        size_t n = ring.Read(out, kCap);
        for (size_t i = 0; i < n; i++)
        {
            uint64_t id = out[i].pc - 1000;
            if (out[i].timestamp != 7 * id) ++bad;
            if (strcmp(out[i].owner.contextName, names[id % 4]) != 0) ++bad;
            if (strcmp(out[i].owner.cooperatorName, "coop") != 0) ++bad;
        }
        validated.fetch_add(n);
    } while (running.load() > 0);
    for (auto& t : writers) t.join();
    EXPECT_EQ(bad, 0u);
    EXPECT_GT(validated.load(), 0u);
}

} // namespace
