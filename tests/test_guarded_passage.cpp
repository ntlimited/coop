#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <semaphore>
#include <string>
#include <thread>
#include <vector>

#include "coop/chan/guarded_passage.h"
#include "coop/chan/passage.h"
#include "coop/chan/channel.h"
#include "coop/detail/fixed_list.h"
#include "test_helpers.h"

// GuardedPassage's destructor waits for both RecvSide and SendSide to have run
// their destructors (the handshake that drives GuardedPassageState to
// Shutdown). These tests exercise that wait directly, with no cooperator
// involved -- TransitionTo/State are plain atomics, so the peer-never-tore-down
// scenario (a context killed before running its side's destructor) is
// reproducible deterministically by simply never running one side's
// destructor, rather than by racing real context teardown.

using coop::chan::FixedGuardedPassage;
using coop::chan::GuardedPassageState;
using coop::chan::RecvSide;
using coop::chan::SendSide;

namespace
{

struct RetryEvidence
{
    GuardedPassageState finalState;
    size_t reads;
    size_t attempts;
    std::vector<std::string> calls;
};

struct RecvTeardownRacePassage
{
    GuardedPassageState State()
    {
        ++m_reads;
        m_calls.push_back(m_state == GuardedPassageState::SendRecv
            ? "State SendRecv" : "State SendShutdown");
        return m_state;
    }

    bool TransitionTo(GuardedPassageState expected, GuardedPassageState next)
    {
        ++m_attempts;
        m_calls.push_back(expected == GuardedPassageState::SendRecv
            ? "Transition SendRecv->RecvShutdown"
            : "Transition SendShutdown->Shutdown");
        if (m_attempts == 1 && expected == GuardedPassageState::SendRecv &&
            next == GuardedPassageState::RecvShutdown)
        {
            m_state = GuardedPassageState::SendShutdown;
            return false;
        }
        if (m_state != expected)
            return false;
        m_state = next;
        return true;
    }

    RetryEvidence Evidence() const { return {m_state, m_reads, m_attempts, m_calls}; }

private:
    GuardedPassageState m_state = GuardedPassageState::SendRecv;
    size_t m_reads = 0;
    size_t m_attempts = 0;
    std::vector<std::string> m_calls;
};

struct SendTeardownRacePassage
{
    GuardedPassageState State()
    {
        ++m_reads;
        m_calls.push_back(m_state == GuardedPassageState::SendRecv
            ? "State SendRecv" : "State RecvShutdown");
        return m_state;
    }

    bool TransitionTo(GuardedPassageState expected, GuardedPassageState next)
    {
        ++m_attempts;
        m_calls.push_back(expected == GuardedPassageState::SendRecv
            ? "Transition SendRecv->SendShutdown"
            : "Transition RecvShutdown->Shutdown");
        if (m_attempts == 1 && expected == GuardedPassageState::SendRecv &&
            next == GuardedPassageState::SendShutdown)
        {
            m_state = GuardedPassageState::RecvShutdown;
            return false;
        }
        if (m_state != expected)
            return false;
        m_state = next;
        return true;
    }

    RetryEvidence Evidence() const { return {m_state, m_reads, m_attempts, m_calls}; }

private:
    GuardedPassageState m_state = GuardedPassageState::SendRecv;
    size_t m_reads = 0;
    size_t m_attempts = 0;
    std::vector<std::string> m_calls;
};

template<typename Teardown>
bool DetectRecvRetry(Teardown teardown, RetryEvidence& evidence)
{
    RecvTeardownRacePassage passage;
    teardown(passage);
    evidence = passage.Evidence();
    return evidence.finalState == GuardedPassageState::Shutdown &&
           evidence.reads == 2 &&
           evidence.attempts == 2 &&
           evidence.calls == std::vector<std::string>{
               "State SendRecv",
               "Transition SendRecv->RecvShutdown",
               "State SendShutdown",
               "Transition SendShutdown->Shutdown",
           };
}

template<typename Teardown>
bool DetectSendRetry(Teardown teardown, RetryEvidence& evidence)
{
    SendTeardownRacePassage passage;
    teardown(passage);
    evidence = passage.Evidence();
    return evidence.finalState == GuardedPassageState::Shutdown &&
           evidence.reads == 2 &&
           evidence.attempts == 2 &&
           evidence.calls == std::vector<std::string>{
               "State SendRecv",
               "Transition SendRecv->SendShutdown",
               "State RecvShutdown",
               "Transition RecvShutdown->Shutdown",
           };
}

template<typename Passage>
void HistoricalOneShotRecvTeardown(Passage& passage)
{
    auto s = passage.State();
    if (s == GuardedPassageState::RecvOnly)
    {
        passage.TransitionTo(GuardedPassageState::RecvOnly, GuardedPassageState::Shutdown);
        return;
    }
    if (s == GuardedPassageState::SendRecv)
    {
        passage.TransitionTo(GuardedPassageState::SendRecv, GuardedPassageState::RecvShutdown);
        return;
    }
    if (s == GuardedPassageState::SendShutdown)
        passage.TransitionTo(GuardedPassageState::SendShutdown, GuardedPassageState::Shutdown);
}

template<typename Passage>
void HistoricalOneShotSendTeardown(Passage& passage)
{
    auto s = passage.State();
    if (s == GuardedPassageState::SendRecv)
    {
        passage.TransitionTo(GuardedPassageState::SendRecv, GuardedPassageState::SendShutdown);
        return;
    }
    if (s == GuardedPassageState::RecvShutdown)
        passage.TransitionTo(GuardedPassageState::RecvShutdown, GuardedPassageState::Shutdown);
}

} // namespace

TEST(GuardedPassageTest, HealthyPairedTeardownIsImmediate)
{
    // Both sides tear down normally -- the paired/healthy path this change must
    // leave unchanged. Should complete essentially instantly, not wait anywhere
    // near the destructor's bounded deadline.
    //
    auto start = std::chrono::steady_clock::now();
    {
        FixedGuardedPassage<int, 4> passage;
        {
            RecvSide<int> recv(passage);
            SendSide<int> send(passage);
        }
    }
    auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_LT(elapsed, std::chrono::seconds(1));
}

// A peer that never finishes teardown must fail within the bound in every build.
// Returning from the destructor would reclaim memory the peer can still access.
//
TEST(GuardedPassageTest, DestructorAbortsWhenPeerSideNeverTearsDown)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";

    using Passage = FixedGuardedPassage<int, 4>;
    EXPECT_DEATH(
        {
            auto* passage = new Passage();
            auto* recv = new RecvSide<int>(*passage);
            alignas(SendSide<int>) unsigned char sendStorage[sizeof(SendSide<int>)];
            new (sendStorage) SendSide<int>(*passage);
            delete recv;
            // Leave the sender alive while attempting to reclaim its passage.
            delete passage;
        },
        "destructor timed out waiting for Shutdown");
}

TEST(GuardedPassageTest, RecvRetryDetectorAcceptsHelperAndRejectsOneShotTeardown)
{
    RetryEvidence good;
    EXPECT_TRUE(DetectRecvRetry([](auto& passage)
    {
        coop::chan::detail::CompleteRecvTeardown(passage);
    }, good));
    EXPECT_EQ(good.reads, 2u);
    EXPECT_EQ(good.attempts, 2u);
    EXPECT_EQ(good.finalState, GuardedPassageState::Shutdown);

    RetryEvidence historical;
    EXPECT_FALSE(DetectRecvRetry(HistoricalOneShotRecvTeardown<RecvTeardownRacePassage>,
                                 historical));
    EXPECT_EQ(historical.reads, 1u);
    EXPECT_EQ(historical.attempts, 1u);
    EXPECT_EQ(historical.finalState, GuardedPassageState::SendShutdown);
}

TEST(GuardedPassageTest, SendRetryDetectorAcceptsHelperAndRejectsOneShotTeardown)
{
    RetryEvidence good;
    EXPECT_TRUE(DetectSendRetry([](auto& passage)
    {
        coop::chan::detail::CompleteSendTeardown(passage);
    }, good));
    EXPECT_EQ(good.reads, 2u);
    EXPECT_EQ(good.attempts, 2u);
    EXPECT_EQ(good.finalState, GuardedPassageState::Shutdown);

    RetryEvidence historical;
    EXPECT_FALSE(DetectSendRetry(HistoricalOneShotSendTeardown<SendTeardownRacePassage>,
                                 historical));
    EXPECT_EQ(historical.reads, 1u);
    EXPECT_EQ(historical.attempts, 1u);
    EXPECT_EQ(historical.finalState, GuardedPassageState::RecvShutdown);
}

// This integration coverage establishes each partial state directly, then
// lets the real endpoint destructors complete the complementary transition.
// The deterministic fake tests above cover the concurrent stale-read race.
//
TEST(GuardedPassageTest, RealDestructorsCompleteEstablishedPartialStates)
{
    {
        FixedGuardedPassage<int, 4> passage;
        {
            RecvSide<int> recv(passage);
            SendSide<int> send(passage);
            auto senderObserved = passage.State();
            auto receiverObserved = passage.State();
            ASSERT_EQ(senderObserved, GuardedPassageState::SendRecv);
            ASSERT_EQ(receiverObserved, GuardedPassageState::SendRecv);

            ASSERT_TRUE(passage.TransitionTo(senderObserved, GuardedPassageState::SendShutdown));
            EXPECT_FALSE(passage.TransitionTo(receiverObserved, GuardedPassageState::RecvShutdown));
            EXPECT_EQ(passage.State(), GuardedPassageState::SendShutdown);
        }
        EXPECT_EQ(passage.State(), GuardedPassageState::Shutdown);
    }

    {
        FixedGuardedPassage<int, 4> passage;
        {
            RecvSide<int> recv(passage);
            SendSide<int> send(passage);
            auto receiverObserved = passage.State();
            auto senderObserved = passage.State();
            ASSERT_EQ(receiverObserved, GuardedPassageState::SendRecv);
            ASSERT_EQ(senderObserved, GuardedPassageState::SendRecv);

            ASSERT_TRUE(passage.TransitionTo(receiverObserved, GuardedPassageState::RecvShutdown));
            EXPECT_FALSE(passage.TransitionTo(senderObserved, GuardedPassageState::SendShutdown));
            EXPECT_EQ(passage.State(), GuardedPassageState::RecvShutdown);
        }
        EXPECT_EQ(passage.State(), GuardedPassageState::Shutdown);
    }
}

namespace
{

struct DestructionState
{
    std::mutex mutex;
    std::condition_variable changed;
    size_t destroyed = 0;
};

struct TrackedValue
{
    explicit TrackedValue(DestructionState& state) : m_state(state) {}
    ~TrackedValue()
    {
        std::lock_guard lock(m_state.mutex);
        ++m_state.destroyed;
        m_state.changed.notify_one();
    }
    DestructionState& m_state;
};

} // namespace

TEST(GuardedPassageTest, StorageLivesUntilBothEndpointsAreDestroyed)
{
    for (bool senderFirst : {false, true})
    {
        SCOPED_TRACE(senderFirst ? "sender first" : "receiver first");
        using Value = std::unique_ptr<TrackedValue>;
        DestructionState state;
        auto passage = std::make_unique<FixedGuardedPassage<Value, 4>>();
        auto recv = std::make_unique<RecvSide<Value>>(*passage);
        auto send = std::make_unique<SendSide<Value>>(*passage);
        for (size_t i = 0; i < 4; ++i)
            ASSERT_TRUE(send->TryPush(std::make_unique<TrackedValue>(state)));

        std::binary_semaphore deleting(0);
        std::atomic<bool> finished{false};
        std::thread owner([&]
        {
            deleting.release();
            passage.reset();
            finished.store(true);
        });
        deleting.acquire();

        auto expectStorageAlive = [&]
        {
            // Give premature element destruction a bounded chance to report itself.
            // Endpoints stay live throughout the wait, regardless of thread scheduling.
            //
            std::unique_lock lock(state.mutex);
            EXPECT_FALSE(state.changed.wait_for(lock, std::chrono::milliseconds(50), [&]
            {
                return state.destroyed != 0;
            }));
            EXPECT_FALSE(finished.load());
        };

        expectStorageAlive();
        if (senderFirst) send.reset();
        else recv.reset();
        expectStorageAlive();
        if (senderFirst) recv.reset();
        else send.reset();

        owner.join();
        EXPECT_TRUE(finished.load());
        EXPECT_EQ(state.destroyed, 4u);
    }
}

TEST(GuardedPassageTest, UnusedAndReceiverOnlyPassagesCanBeDestroyed)
{
    FixedGuardedPassage<int, 4> unused;
    EXPECT_EQ(unused.State(), GuardedPassageState::Created);

    FixedGuardedPassage<int, 4> receiverOnly;
    {
        RecvSide<int> recv(receiverOnly);
        EXPECT_EQ(receiverOnly.State(), GuardedPassageState::RecvOnly);
    }
    EXPECT_TRUE(receiverOnly.IsShutdown());
}

TEST(GuardedPassageTest, SenderShutdownPreservesQueuedValues)
{
    FixedGuardedPassage<int, 4> passage;
    RecvSide<int> recv(passage);
    {
        SendSide<int> send(passage);
        for (int i = 0; i < 4; ++i)
            EXPECT_TRUE(send.TryPush(i));
        EXPECT_FALSE(send.TryPush(4));
    }
    EXPECT_TRUE(recv.SenderDone());
    for (int i = 0; i < 4; ++i)
    {
        int value = -1;
        EXPECT_TRUE(recv.TryPop(value));
        EXPECT_EQ(value, i);
    }
    EXPECT_TRUE(recv.IsEmpty());
}

// A rejected nonblocking send must leave ownership with the caller for retry.
// Exercise both the ring and its public producer wrappers.
//
TEST(GuardedPassageTest, FullQueuePreservesOwnershipForRetry)
{
    for (bool throughSendSide : {false, true})
    {
        SCOPED_TRACE(throughSendSide);
        FixedGuardedPassage<std::unique_ptr<int>, 2> passage;
        RecvSide<std::unique_ptr<int>> recv(passage);
        SendSide<std::unique_ptr<int>> send(passage);
        auto push = [&](std::unique_ptr<int>& value) {
            return throughSendSide ? send.TryPush(std::move(value))
                                   : passage.TryPush(std::move(value));
        };
        auto first = std::make_unique<int>(1);
        auto second = std::make_unique<int>(2);
        auto retry = std::make_unique<int>(3);
        int* identity = retry.get();
        ASSERT_TRUE(push(first));
        ASSERT_TRUE(push(second));
        EXPECT_EQ(first, nullptr);
        EXPECT_EQ(second, nullptr);
        EXPECT_FALSE(push(retry));
        EXPECT_EQ(retry.get(), identity);
        if (!retry)
            continue;
        std::unique_ptr<int> popped;
        ASSERT_TRUE(recv.TryPop(popped));
        EXPECT_EQ(*popped, 1);
        ASSERT_TRUE(push(retry));
        EXPECT_EQ(retry, nullptr);
        ASSERT_TRUE(recv.TryPop(popped));
        EXPECT_EQ(*popped, 2);
        ASSERT_TRUE(recv.TryPop(popped));
        EXPECT_EQ(popped.get(), identity);
        EXPECT_EQ(*popped, 3);
        EXPECT_FALSE(recv.TryPop(popped));
    }
}

namespace
{
template<typename Ring>
void CheckFullRingRetry()
{
    Ring ring;
    ASSERT_TRUE(ring.Push(std::make_unique<int>(1)));
    ASSERT_TRUE(ring.Push(std::make_unique<int>(2)));
    auto retry = std::make_unique<int>(3);
    int* identity = retry.get();
    EXPECT_FALSE(ring.Push(std::move(retry)));
    ASSERT_EQ(retry.get(), identity);
    std::unique_ptr<int> popped;
    ASSERT_TRUE(ring.Pop(popped));
    EXPECT_EQ(*popped, 1);
    ASSERT_TRUE(ring.Push(std::move(retry)));
    EXPECT_EQ(retry, nullptr);
    ASSERT_TRUE(ring.Pop(popped));
    EXPECT_EQ(*popped, 2);
    ASSERT_TRUE(ring.Pop(popped));
    EXPECT_EQ(popped.get(), identity);
    EXPECT_EQ(*popped, 3);
    EXPECT_FALSE(ring.Pop(popped));
}

template<typename Passage>
void CheckFullPassageRetry(coop::Context* ctx)
{
    Passage passage(ctx, ctx->GetCooperator());
    ASSERT_TRUE(passage.Send(std::make_unique<int>(1)));
    ASSERT_TRUE(passage.Send(std::make_unique<int>(2)));
    auto retry = std::make_unique<int>(3);
    int* identity = retry.get();
    EXPECT_FALSE(passage.Send(std::move(retry)));
    ASSERT_EQ(retry.get(), identity);
    std::unique_ptr<int> popped;
    ASSERT_TRUE(passage.TryRecv(popped));
    EXPECT_EQ(*popped, 1);
    ASSERT_TRUE(passage.Send(std::move(retry)));
    EXPECT_EQ(retry, nullptr);
    ASSERT_TRUE(passage.TryRecv(popped));
    EXPECT_EQ(*popped, 2);
    ASSERT_TRUE(passage.TryRecv(popped));
    EXPECT_EQ(popped.get(), identity);
    EXPECT_EQ(*popped, 3);
    EXPECT_FALSE(passage.TryRecv(popped));
}
} // namespace

TEST(PassageTest, FullMpscRingPreservesOwnershipForRetry)
{
    CheckFullRingRetry<coop::chan::MpscRing<std::unique_ptr<int>, 2>>();
}

TEST(SpscPassageTest, FullSpscRingPreservesOwnershipForRetry)
{
    CheckFullRingRetry<coop::chan::SpscRing<std::unique_ptr<int>, 2>>();
}

TEST(PassageTest, FullQueuePreservesOwnershipForRetry)
{
    test::RunInCooperator(
        [](coop::Context* ctx)
        { CheckFullPassageRetry<coop::chan::Passage<std::unique_ptr<int>, 2>>(ctx); });
}

TEST(SpscPassageTest, FullQueuePreservesOwnershipForRetry)
{
    test::RunInCooperator(
        [](coop::Context* ctx)
        { CheckFullPassageRetry<coop::chan::SpscPassage<std::unique_ptr<int>, 2>>(ctx); });
}

TEST(FixedListTest, FullQueuePreservesOwnershipForRetry)
{
    // FixedList::Pop copies: shared ownership exercises its existing contract.
    coop::FixedList<std::shared_ptr<int>, 2> list;
    ASSERT_TRUE(list.Push(std::make_shared<int>(1)));
    auto retry = std::make_shared<int>(2);
    int* identity = retry.get();
    EXPECT_FALSE(list.Push(std::move(retry)));
    ASSERT_EQ(retry.get(), identity);
    std::shared_ptr<int> popped;
    ASSERT_TRUE(list.Pop(popped));
    EXPECT_EQ(*popped, 1);
    ASSERT_TRUE(list.Push(std::move(retry)));
    EXPECT_EQ(retry, nullptr);
    ASSERT_TRUE(list.Pop(popped));
    EXPECT_EQ(popped.get(), identity);
    EXPECT_EQ(*popped, 2);
    EXPECT_FALSE(list.Pop(popped));
}

TEST(ChannelTest, FullQueuePreservesOwnershipForRetry)
{
    test::RunInCooperator(
        [](coop::Context* ctx)
        {
            for (bool throughSendSide : {false, true})
            {
                SCOPED_TRACE(throughSendSide);
                coop::chan::FixedChannel<std::unique_ptr<int>, 2> channel(ctx);
                coop::chan::SendChannel<std::unique_ptr<int>> send(channel);
                auto push = [&](std::unique_ptr<int>& value) {
                    return throughSendSide ? send.TrySend(std::move(value))
                                           : channel.TrySend(std::move(value));
                };
                auto first = std::make_unique<int>(1);
                auto second = std::make_unique<int>(2);
                auto retry = std::make_unique<int>(3);
                int* identity = retry.get();
                ASSERT_TRUE(push(first));
                ASSERT_TRUE(push(second));
                EXPECT_FALSE(push(retry));
                EXPECT_EQ(retry.get(), identity);
                if (!retry)
                    continue;
                std::unique_ptr<int> popped;
                ASSERT_TRUE(channel.TryRecv(popped));
                EXPECT_EQ(*popped, 1);
                ASSERT_TRUE(push(retry));
                EXPECT_EQ(retry, nullptr);
                ASSERT_TRUE(channel.TryRecv(popped));
                EXPECT_EQ(*popped, 2);
                ASSERT_TRUE(channel.TryRecv(popped));
                EXPECT_EQ(popped.get(), identity);
                EXPECT_EQ(*popped, 3);
                EXPECT_FALSE(channel.TryRecv(popped));
            }
        });
}

TEST(PassageTest, BracedValuesRemainAccepted)
{
    using Value = std::pair<int, int>;
    coop::chan::MpscRing<Value, 2> mpsc;
    coop::chan::SpscRing<Value, 2> spsc;
    coop::FixedList<Value, 2> list;
    ASSERT_TRUE(mpsc.Push({1, 2}));
    ASSERT_TRUE(spsc.Push({1, 2}));
    ASSERT_TRUE(list.Push({1, 2}));
    Value value;
    ASSERT_TRUE(mpsc.Pop(value));
    EXPECT_EQ(value, (Value{1, 2}));
    ASSERT_TRUE(spsc.Pop(value));
    EXPECT_EQ(value, (Value{1, 2}));
    ASSERT_TRUE(list.Pop(value));
    EXPECT_EQ(value, (Value{1, 2}));
    {
        FixedGuardedPassage<Value, 2> passage;
        RecvSide<Value> recv(passage);
        SendSide<Value> send(passage);
        ASSERT_TRUE(passage.TryPush({1, 2}));
        ASSERT_TRUE(send.TryPush({3, 4}));
        ASSERT_TRUE(recv.TryPop(value));
        EXPECT_EQ(value, (Value{1, 2}));
        ASSERT_TRUE(recv.TryPop(value));
        EXPECT_EQ(value, (Value{3, 4}));
    }
    test::RunInCooperator([](coop::Context* ctx)
    {
        coop::chan::Passage<Value, 2> mpscPassage(ctx, ctx->GetCooperator());
        coop::chan::SpscPassage<Value, 2> spscPassage(ctx, ctx->GetCooperator());
        coop::chan::FixedChannel<Value, 2> channel(ctx);
        coop::chan::SendChannel<Value> send(channel);
        ASSERT_TRUE(mpscPassage.Send({1, 2}));
        ASSERT_TRUE(spscPassage.Send({1, 2}));
        ASSERT_TRUE(channel.TrySend({1, 2}));
        ASSERT_TRUE(send.TrySend({3, 4}));
        Value value;
        ASSERT_TRUE(mpscPassage.TryRecv(value));
        EXPECT_EQ(value, (Value{1, 2}));
        ASSERT_TRUE(spscPassage.TryRecv(value));
        EXPECT_EQ(value, (Value{1, 2}));
        ASSERT_TRUE(channel.TryRecv(value));
        EXPECT_EQ(value, (Value{1, 2}));
        ASSERT_TRUE(channel.TryRecv(value));
        EXPECT_EQ(value, (Value{3, 4}));
    });
}

// ---------------------------------------------------------------------------
// GuardedPassage cooperative park/wake and multi-passage fan-in tests
// ---------------------------------------------------------------------------

namespace
{

template<typename T, size_t N>
struct LayoutProbePassage : FixedGuardedPassage<T, N>
{
    T const* BaseRingPtr() const { return &this->m_ring[0]; }
};

struct alignas(64) Aligned64Value
{
    uint64_t a{0};
    uint64_t b{0};
};

struct alignas(128) Aligned128Value
{
    uint64_t a{0};
    uint64_t b{0};
};

} // namespace

TEST(GuardedPassageTest, FlexibleArrayContiguityAcrossAlignments)
{
    {
        LayoutProbePassage<char, 7> p;
        RecvSide<char> r(p);
        SendSide<char> s(p);
        EXPECT_NE(p.BaseRingPtr(), nullptr);
        for (int i = 0; i < 7; ++i)
            ASSERT_TRUE(s.TryPush(static_cast<char>('a' + i)));
        EXPECT_TRUE(s.IsFull());
        for (int i = 0; i < 7; ++i)
        {
            char v = 0;
            ASSERT_TRUE(r.TryPop(v));
            EXPECT_EQ(v, static_cast<char>('a' + i));
        }
    }

    {
        LayoutProbePassage<Aligned64Value, 4> p;
        RecvSide<Aligned64Value> r(p);
        SendSide<Aligned64Value> s(p);
        EXPECT_EQ(reinterpret_cast<uintptr_t>(p.BaseRingPtr()) % 64u, 0u);
        for (uint64_t i = 0; i < 4; ++i)
            ASSERT_TRUE(s.TryPush(Aligned64Value{i, i * 10}));
        for (uint64_t i = 0; i < 4; ++i)
        {
            Aligned64Value v;
            ASSERT_TRUE(r.TryPop(v));
            EXPECT_EQ(v.a, i);
            EXPECT_EQ(v.b, i * 10);
        }
    }

    {
        LayoutProbePassage<Aligned128Value, 3> p;
        RecvSide<Aligned128Value> r(p);
        SendSide<Aligned128Value> s(p);
        EXPECT_EQ(reinterpret_cast<uintptr_t>(p.BaseRingPtr()) % 128u, 0u);
        for (uint64_t i = 0; i < 3; ++i)
            ASSERT_TRUE(s.TryPush(Aligned128Value{i + 1, i + 100}));
        for (uint64_t i = 0; i < 3; ++i)
        {
            Aligned128Value v;
            ASSERT_TRUE(r.TryPop(v));
            EXPECT_EQ(v.a, i + 1);
            EXPECT_EQ(v.b, i + 100);
        }
    }
}

TEST(GuardedPassageTest, SameCooperatorBlockingPushPopBackpressureAndTeardown)
{
    test::RunInCooperator([](coop::Context* ctx)
    {
        constexpr int kCount = 512;
        FixedGuardedPassage<int, 2> passage;
        auto recv = std::make_unique<RecvSide<int>>(passage);

        coop::Coordinator producerDone(ctx);
        ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* pCtx)
        {
            {
                SendSide<int> send(passage);
                for (int i = 0; i < kCount; ++i)
                {
                    EXPECT_TRUE(send.Push(pCtx, i));
                }
            }
            producerDone.Release(pCtx, false);
        }));

        for (int expected = 0; expected < kCount; ++expected)
        {
            int got = -1;
            ASSERT_TRUE(recv->Pop(ctx, got));
            EXPECT_EQ(got, expected);
        }

        // Sender tears down after pushing kCount items; next Pop must return false.
        int trailing = -1;
        EXPECT_FALSE(recv->Pop(ctx, trailing));
        EXPECT_TRUE(recv->SenderDone());

        CoordinateWith(ctx, &producerDone);
        recv.reset();
    });
}

TEST(GuardedPassageTest, CrossCooperatorBlockingPushPopAndTeardownWake)
{
    // Part 1: Full stream transfer across two cooperators with capacity-4 backpressure
    // and sender-teardown EOF wake.
    {
        constexpr int kItems = 4096;
        FixedGuardedPassage<std::unique_ptr<int>, 4> passage;
        RecvSide<std::unique_ptr<int>> recv(passage);
        SendSide<std::unique_ptr<int>> send(passage);

        std::atomic<int> consumedCount{0};
        std::atomic<int64_t> consumedSum{0};

        {
            coop::Cooperator prodCoop;
            coop::Cooperator consCoop;
            coop::Thread prodThread(&prodCoop);
            coop::Thread consThread(&consCoop);

            consCoop.Submit([&, recv = std::move(recv)](coop::Context* cCtx) mutable
            {
                {
                    auto localRecv = std::move(recv);
                    std::unique_ptr<int> item;
                    int expected = 0;
                    while (localRecv.Pop(item))
                    {
                        ASSERT_NE(item, nullptr);
                        EXPECT_EQ(*item, expected);
                        consumedSum.fetch_add(*item, std::memory_order_relaxed);
                        consumedCount.fetch_add(1, std::memory_order_relaxed);
                        ++expected;
                    }
                    EXPECT_EQ(expected, kItems);
                }
                cCtx->GetCooperator()->Shutdown();
            });

            prodCoop.Submit([&, send = std::move(send)](coop::Context* pCtx) mutable
            {
                {
                    auto localSend = std::move(send);
                    for (int i = 0; i < kItems; ++i)
                    {
                        auto ptr = std::make_unique<int>(i);
                        ASSERT_TRUE(localSend.Push(std::move(ptr)));
                        EXPECT_EQ(ptr, nullptr);
                    }
                }
                pCtx->GetCooperator()->Shutdown();
            });
        }

        EXPECT_EQ(consumedCount.load(), kItems);
        int64_t const expectedSum = static_cast<int64_t>(kItems - 1) * kItems / 2;
        EXPECT_EQ(consumedSum.load(), expectedSum);
    }

    // Part 2: Receiver teardown wakes a producer blocked in Push on a full ring,
    // returning false and preserving ownership of the unpushed value.
    {
        FixedGuardedPassage<std::unique_ptr<int>, 2> passage;
        RecvSide<std::unique_ptr<int>> recv(passage);
        SendSide<std::unique_ptr<int>> send(passage);

        std::binary_semaphore ringFull(0);
        std::atomic<bool> thirdPushResult{true};
        std::atomic<bool> ownershipPreserved{false};

        {
            coop::Cooperator prodCoop;
            coop::Cooperator consCoop;
            coop::Thread prodThread(&prodCoop);
            coop::Thread consThread(&consCoop);

            prodCoop.Submit([&, send = std::move(send)](coop::Context* pCtx) mutable
            {
                {
                    auto localSend = std::move(send);
                    ASSERT_TRUE(localSend.Push(pCtx, std::make_unique<int>(10)));
                    ASSERT_TRUE(localSend.Push(pCtx, std::make_unique<int>(20)));
                    EXPECT_TRUE(localSend.IsFull());
                    ringFull.release();

                    auto unpushed = std::make_unique<int>(999);
                    int* raw = unpushed.get();
                    bool ok = localSend.Push(pCtx, std::move(unpushed));
                    thirdPushResult.store(ok, std::memory_order_release);
                    ownershipPreserved.store(
                        unpushed.get() == raw && *unpushed == 999,
                        std::memory_order_release);
                }
                pCtx->GetCooperator()->Shutdown();
            });

            consCoop.Submit([&, recv = std::move(recv)](coop::Context* cCtx) mutable
            {
                ringFull.acquire();
                // Give the producer a moment to park in Push, then tear down RecvSide.
                usleep(2000);
                {
                    auto localRecv = std::move(recv);
                }
                cCtx->GetCooperator()->Shutdown();
            });
        }

        EXPECT_FALSE(thirdPushResult.load(std::memory_order_acquire));
        EXPECT_TRUE(ownershipPreserved.load(std::memory_order_acquire));
    }
}

TEST(GuardedPassageTest, PushKillAndPopKillRespectCancellationAndDeadline)
{
    // Part 1: PopKill parked on an empty passage unblocks when its context is killed.
    {
        FixedGuardedPassage<int, 2> passage;
        RecvSide<int> recv(passage);
        SendSide<int> send(passage);

        test::RunInCooperator([&](coop::Context* ctx)
        {
            coop::Context::Handle childHandle;
            coop::Coordinator entered(ctx);
            coop::Coordinator finished(ctx);
            bool popOk = true;

            ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* cCtx)
            {
                entered.Release(cCtx, false);
                int v = -1;
                popOk = recv.PopKill(cCtx, v);
                finished.Release(cCtx, false);
            }, &childHandle));

            CoordinateWith(ctx, &entered);
            ctx->Yield(true);
            ctx->GetCooperator()->BoundarySafeKill(&childHandle);
            CoordinateWith(ctx, &finished);

            EXPECT_FALSE(popOk);

            // Passage remains usable by non-killed contexts after cancelled PopKill.
            ASSERT_TRUE(send.Push(ctx, 77));
            int got = 0;
            ASSERT_TRUE(recv.Pop(ctx, got));
            EXPECT_EQ(got, 77);
        });
    }

    // Part 2: PushKill parked on a full passage unblocks on context deadline expiry
    // and preserves ownership of the caller's move-only value.
    {
        FixedGuardedPassage<std::unique_ptr<int>, 1> passage;
        RecvSide<std::unique_ptr<int>> recv(passage);
        SendSide<std::unique_ptr<int>> send(passage);

        test::RunInCooperator([&](coop::Context* ctx)
        {
            ASSERT_TRUE(send.TryPush(std::make_unique<int>(1)));
            EXPECT_TRUE(send.IsFull());

            coop::Coordinator finished(ctx);
            bool pushOk = true;
            bool valueIntact = false;
            coop::KillCause cause = coop::KillCause::None;

            ASSERT_TRUE(ctx->GetCooperator()->Spawn([&](coop::Context* pCtx)
            {
                pCtx->SetDeadlineIn(std::chrono::milliseconds(15));
                auto blockedVal = std::make_unique<int>(4242);
                int* identity = blockedVal.get();
                pushOk = send.PushKill(pCtx, std::move(blockedVal));
                valueIntact = (blockedVal.get() == identity && *blockedVal == 4242);
                cause = pCtx->WhyKilled();
                finished.Release(pCtx, false);
            }));

            CoordinateWith(ctx, &finished);
            EXPECT_FALSE(pushOk);
            EXPECT_TRUE(valueIntact);
            EXPECT_EQ(cause, coop::KillCause::Deadline);

            std::unique_ptr<int> first;
            ASSERT_TRUE(recv.Pop(ctx, first));
            ASSERT_NE(first, nullptr);
            EXPECT_EQ(*first, 1);
        });
    }
}

TEST(GuardedPassageTest, BlockingPushPopZeroHeapAllocations)
{
    FixedGuardedPassage<int, 1> ping;
    FixedGuardedPassage<int, 1> pong;
    RecvSide<int> pingRecv(ping);
    SendSide<int> pingSend(ping);
    RecvSide<int> pongRecv(pong);
    SendSide<int> pongSend(pong);

    constexpr int kWarmupRounds = 8;
    constexpr int kMeasuredRounds = 128;

    std::atomic<unsigned> prodAllocs{999};
    std::atomic<unsigned> consAllocs{999};

    {
        coop::Cooperator prodCoop;
        coop::Cooperator consCoop;
        coop::Thread prodThread(&prodCoop);
        coop::Thread consThread(&consCoop);

        consCoop.Submit(
            [&, pingRecv = std::move(pingRecv), pongSend = std::move(pongSend)](
                coop::Context* cCtx) mutable
            {
                {
                    auto r = std::move(pingRecv);
                    auto s = std::move(pongSend);
                    int v = 0;
                    for (int i = 0; i < kWarmupRounds; ++i)
                    {
                        ASSERT_TRUE(r.Pop(cCtx, v));
                        ASSERT_TRUE(s.Push(cCtx, v + 1));
                    }

                    test::ScopedAllocationProbe probe(1);
                    for (int i = 0; i < kMeasuredRounds; ++i)
                    {
                        ASSERT_TRUE(r.Pop(cCtx, v));
                        ASSERT_TRUE(s.Push(cCtx, v + 1));
                    }
                    consAllocs.store(probe.Count(), std::memory_order_release);
                }
                cCtx->GetCooperator()->Shutdown();
            });

        prodCoop.Submit(
            [&, pingSend = std::move(pingSend), pongRecv = std::move(pongRecv)](
                coop::Context* pCtx) mutable
            {
                {
                    auto s = std::move(pingSend);
                    auto r = std::move(pongRecv);
                    int reply = 0;
                    for (int i = 0; i < kWarmupRounds; ++i)
                    {
                        ASSERT_TRUE(s.Push(pCtx, i));
                        ASSERT_TRUE(r.Pop(pCtx, reply));
                        EXPECT_EQ(reply, i + 1);
                    }

                    test::ScopedAllocationProbe probe(0);
                    for (int i = 0; i < kMeasuredRounds; ++i)
                    {
                        ASSERT_TRUE(s.Push(pCtx, i));
                        ASSERT_TRUE(r.Pop(pCtx, reply));
                        EXPECT_EQ(reply, i + 1);
                    }
                    prodAllocs.store(probe.Count(), std::memory_order_release);
                }
                pCtx->GetCooperator()->Shutdown();
            });
    }

    EXPECT_EQ(prodAllocs.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(consAllocs.load(std::memory_order_acquire), 0u);
}

TEST(GuardedPassageTest, MultiPassageFanInSharedDoorbellZeroLostWakes)
{
    constexpr size_t kSenders = 4;
    constexpr uint64_t kItemsPerSender = 1000;

    struct TaggedItem
    {
        uint32_t sender{0};
        uint64_t seq{0};
    };

    std::vector<std::unique_ptr<FixedGuardedPassage<TaggedItem, 16>>> passages;
    std::vector<RecvSide<TaggedItem>> recvs;
    std::vector<SendSide<TaggedItem>> sends;
    passages.reserve(kSenders);
    recvs.reserve(kSenders);
    sends.reserve(kSenders);

    for (size_t i = 0; i < kSenders; ++i)
    {
        passages.push_back(std::make_unique<FixedGuardedPassage<TaggedItem, 16>>());
        recvs.emplace_back(*passages.back());
        sends.emplace_back(*passages.back());
    }

    std::atomic<uint64_t> totalReceived{0};
    std::atomic<unsigned> receiverSteadyAllocs{999};

    {
        struct SenderWorker
        {
            coop::Cooperator coop;
            coop::Thread thread;
            SenderWorker() : coop(), thread(&coop) {}
        };

        std::vector<std::unique_ptr<SenderWorker>> senderWorkers;
        senderWorkers.reserve(kSenders);
        for (size_t i = 0; i < kSenders; ++i)
        {
            senderWorkers.push_back(std::make_unique<SenderWorker>());
        }

        coop::Cooperator recvCoop;
        coop::Thread recvThread(&recvCoop);

        recvCoop.Submit([&, recvs = std::move(recvs)](coop::Context* rCtx) mutable
        {
            {
                auto localRecvs = std::move(recvs);
                coop::Coordinator sharedDoorbell(rCtx);
                for (size_t i = 0; i < kSenders; ++i)
                {
                    localRecvs[i].BindWake(rCtx->GetCooperator(), &sharedDoorbell);
                }

                uint64_t nextSeq[kSenders]{};
                size_t cursor = 0;
                uint64_t count = 0;

                test::ScopedAllocationProbe probe(2);

                while (true)
                {
                    bool poppedAny = false;
                    bool anyLive = false;

                    for (size_t step = 0; step < kSenders; ++step)
                    {
                        size_t const idx = (cursor + step) % kSenders;
                        TaggedItem item;
                        while (localRecvs[idx].TryPop(item))
                        {
                            ASSERT_EQ(item.sender, idx);
                            EXPECT_EQ(item.seq, nextSeq[idx]);
                            ++nextSeq[idx];
                            ++count;
                            poppedAny = true;
                        }
                        if (!localRecvs[idx].SenderDone() || !localRecvs[idx].IsEmpty())
                        {
                            anyLive = true;
                        }
                    }
                    cursor = (cursor + 1) % kSenders;

                    if (poppedAny)
                    {
                        continue;
                    }
                    if (!anyLive)
                    {
                        break;
                    }

                    bool wakeAborted = false;
                    for (size_t i = 0; i < kSenders; ++i)
                    {
                        if (localRecvs[i].SenderDone() && localRecvs[i].IsEmpty())
                        {
                            continue;
                        }
                        if (localRecvs[i].ArmWake())
                        {
                            wakeAborted = true;
                            for (size_t j = 0; j < i; ++j)
                            {
                                localRecvs[j].DisarmWake();
                            }
                            break;
                        }
                    }

                    if (wakeAborted)
                    {
                        continue;
                    }

                    CoordinateWith(rCtx, &sharedDoorbell);
                    for (size_t i = 0; i < kSenders; ++i)
                    {
                        localRecvs[i].DisarmWake();
                    }
                }

                receiverSteadyAllocs.store(probe.Count(), std::memory_order_release);

                for (size_t i = 0; i < kSenders; ++i)
                {
                    localRecvs[i].UnbindWake();
                    EXPECT_EQ(nextSeq[i], kItemsPerSender);
                }
                totalReceived.store(count, std::memory_order_release);
            }
            rCtx->GetCooperator()->Shutdown();
        });

        for (size_t i = 0; i < kSenders; ++i)
        {
            senderWorkers[i]->coop.Submit(
                [i, send = std::move(sends[i])](coop::Context* sCtx) mutable
                {
                    {
                        auto localSend = std::move(send);
                        for (uint64_t seq = 0; seq < kItemsPerSender; ++seq)
                        {
                            ASSERT_TRUE(localSend.Push(
                                sCtx, TaggedItem{static_cast<uint32_t>(i), seq}));
                            // Stagger bursts across senders to force repeated empty-ring
                            // fan-in parks and multi-sender concurrent wakeups.
                            if ((seq & 31u) == (i * 7u))
                            {
                                sCtx->Yield(true);
                            }
                        }
                    }
                    sCtx->GetCooperator()->Shutdown();
                });
        }
    }

    EXPECT_EQ(totalReceived.load(std::memory_order_acquire), kSenders * kItemsPerSender);
    EXPECT_EQ(receiverSteadyAllocs.load(std::memory_order_acquire), 0u);
}

TEST(GuardedPassageTest, MultiPassageFanInReceiverEarlyAbortWakesAllSenders)
{
    constexpr size_t kSenders = 4;
    std::vector<std::unique_ptr<FixedGuardedPassage<int, 4>>> passages;
    std::vector<RecvSide<int>> recvs;
    std::vector<SendSide<int>> sends;

    for (size_t i = 0; i < kSenders; ++i)
    {
        passages.push_back(std::make_unique<FixedGuardedPassage<int, 4>>());
        recvs.emplace_back(*passages.back());
        sends.emplace_back(*passages.back());
    }

    std::atomic<size_t> sendersExited{0};

    {
        struct SenderWorker
        {
            coop::Cooperator coop;
            coop::Thread thread;
            SenderWorker() : coop(), thread(&coop) {}
        };

        std::vector<std::unique_ptr<SenderWorker>> senderWorkers;
        for (size_t i = 0; i < kSenders; ++i)
        {
            senderWorkers.push_back(std::make_unique<SenderWorker>());
        }

        coop::Cooperator recvCoop;
        coop::Thread recvThread(&recvCoop);

        for (size_t i = 0; i < kSenders; ++i)
        {
            senderWorkers[i]->coop.Submit(
                [&, send = std::move(sends[i])](coop::Context* sCtx) mutable
                {
                    {
                        auto localSend = std::move(send);
                        int seq = 0;
                        while (localSend.Push(sCtx, seq++)) {}
                    }
                    sendersExited.fetch_add(1, std::memory_order_acq_rel);
                    sCtx->GetCooperator()->Shutdown();
                });
        }

        recvCoop.Submit([&, recvs = std::move(recvs)](coop::Context* rCtx) mutable
        {
            {
                auto localRecvs = std::move(recvs);
                coop::Coordinator sharedDoorbell(rCtx);
                for (size_t i = 0; i < kSenders; ++i)
                {
                    localRecvs[i].BindWake(rCtx, &sharedDoorbell);
                }

                int consumed = 0;
                while (consumed < 32)
                {
                    bool any = false;
                    for (size_t i = 0; i < kSenders && consumed < 32; ++i)
                    {
                        int v = 0;
                        if (localRecvs[i].TryPop(v))
                        {
                            ++consumed;
                            any = true;
                        }
                    }
                    if (any || consumed >= 32)
                        continue;

                    bool ready = false;
                    for (size_t i = 0; i < kSenders; ++i)
                    {
                        if (localRecvs[i].ArmWake())
                        {
                            ready = true;
                            for (size_t j = 0; j < i; ++j)
                                localRecvs[j].CancelWake();
                            break;
                        }
                    }
                    if (!ready)
                    {
                        CoordinateWithKill(rCtx, &sharedDoorbell);
                        for (size_t i = 0; i < kSenders; ++i)
                            localRecvs[i].CancelWake();
                    }
                }

                // Unbind before sharedDoorbell unwinds; localRecvs destruction then
                // wakes all 4 senders parked on full rings.
                for (size_t i = 0; i < kSenders; ++i)
                {
                    localRecvs[i].UnbindWake();
                }
            }
            rCtx->GetCooperator()->Shutdown();
        });
    }

    EXPECT_EQ(sendersExited.load(std::memory_order_acquire), kSenders);
}

TEST(GuardedPassageTest, ImmediateDestructionWhileWakeNotificationInFlightIsSafe)
{
    // Stress WaitForShutdown()'s m_wakesInFlight tracking: the consumer owns the
    // FixedGuardedPassage on its own cooperator fiber, arms wake, catches the item
    // or wake as the remote producer pushes and immediately destroys SendSide, and
    // then immediately destroys RecvSide + FixedGuardedPassage before yielding to
    // drain the cooperator's inbound submission list.
    //
    constexpr int kIterations = 256;

    std::binary_semaphore sendReady(0);
    std::binary_semaphore iterDone(0);
    SendSide<int>* sharedSendSlot = nullptr;
    std::atomic<bool> stopProducer{false};
    std::atomic<uint32_t> observedInFlightOnDestroy{0};

    {
        coop::Cooperator prodCoop;
        coop::Cooperator consCoop;
        coop::Thread prodThread(&prodCoop);
        coop::Thread consThread(&consCoop);

        prodCoop.Submit([&](coop::Context* pCtx)
        {
            while (true)
            {
                sendReady.acquire();
                if (stopProducer.load(std::memory_order_acquire))
                {
                    break;
                }
                auto localSend = std::move(*sharedSendSlot);
                sharedSendSlot = nullptr;
                // Consumer is already armed, so TryPush posts an inline SubmissionEntry
                // onto consCoop right before ~SendSide tears down the sender endpoint.
                ASSERT_TRUE(localSend.TryPush(12345));
                // ~SendSide runs right here at end of iteration!
                iterDone.release();
            }
            pCtx->GetCooperator()->Shutdown();
        });

        consCoop.Submit([&](coop::Context* cCtx)
        {
            for (int iter = 0; iter < kIterations; ++iter)
            {
                auto passage = std::make_unique<FixedGuardedPassage<int, 2>>();
                auto recv = std::make_unique<RecvSide<int>>(*passage);
                SendSide<int> send(*passage);

                coop::Coordinator doorbell(cCtx);
                recv->BindWake(cCtx, &doorbell);
                // Arm m_consumerWaiting = true BEFORE waking producer thread so producer's
                // TryPush + ~SendSide posts an inline SubmissionEntry onto consCoop.
                ASSERT_FALSE(recv->ArmWake());

                sharedSendSlot = &send;
                sendReady.release();

                int val = 0;
                if ((iter & 1) == 0)
                {
                    // Spin-catch TryPop without yielding first, so consCoop's submission
                    // queue STILL holds &passage->m_consumerWakeEntry when passage.reset()
                    // runs right below!
                    while (!recv->TryPop(val)) {}
                    recv->DisarmWake();
                }
                else
                {
                    ASSERT_TRUE(recv->Pop(cCtx, val));
                }
                EXPECT_EQ(val, 12345);

                iterDone.acquire();
                recv->UnbindWake();
                recv.reset();
                if (passage->WakesInFlight() > 0)
                {
                    observedInFlightOnDestroy.fetch_add(1, std::memory_order_relaxed);
                }
                passage.reset(); // Must block/yield until m_wakesInFlight reaches 0!
            }

            stopProducer.store(true, std::memory_order_release);
            sendReady.release();
            cCtx->GetCooperator()->Shutdown();
        });
    }

    EXPECT_GT(observedInFlightOnDestroy.load(std::memory_order_acquire), 0u);
}

TEST(GuardedPassageTest, ForcedMembarrierFallbackPreEnablesWakeAndDeliversAllWakes)
{
    struct FallbackGuard
    {
        FallbackGuard() noexcept
        {
            coop::chan::detail::SetForceMembarrierUnavailableForTesting(true);
        }
        ~FallbackGuard() noexcept
        {
            coop::chan::detail::SetForceMembarrierUnavailableForTesting(false);
        }
    } fallbackGuard;

    EXPECT_FALSE(coop::chan::detail::MembarrierAvailable());

    FixedGuardedPassage<int, 2> passage;
    EXPECT_TRUE(passage.IsWakeEnabled());

    RecvSide<int> recv(passage);
    SendSide<int> send(passage);

    std::atomic<int> receivedSum{0};
    constexpr int kCount = 128;

    {
        coop::Cooperator prodCoop;
        coop::Cooperator consCoop;
        coop::Thread prodThread(&prodCoop);
        coop::Thread consThread(&consCoop);

        consCoop.Submit([&, recv = std::move(recv)](coop::Context* cCtx) mutable
        {
            {
                auto localRecv = std::move(recv);
                int sum = 0;
                int v = 0;
                while (localRecv.Pop(cCtx, v))
                {
                    sum += v;
                }
                receivedSum.store(sum, std::memory_order_release);
            }
            cCtx->GetCooperator()->Shutdown();
        });

        prodCoop.Submit([&, send = std::move(send)](coop::Context* pCtx) mutable
        {
            {
                auto localSend = std::move(send);
                for (int i = 1; i <= kCount; ++i)
                {
                    ASSERT_TRUE(localSend.Push(pCtx, i));
                    if ((i & 3) == 0)
                    {
                        pCtx->Yield(true);
                    }
                }
            }
            pCtx->GetCooperator()->Shutdown();
        });
    }

    EXPECT_EQ(receivedSum.load(std::memory_order_acquire), kCount * (kCount + 1) / 2);
}

TEST(GuardedPassageTest, UnconditionalPopAndPushCompleteCleanlyDuringTargetCooperatorShutdown)
{
    // An unconditional Pop or Push entered during (or prior to) Cooperator::Shutdown() must
    // Cooperator::Shutdown() must register a completion wait (preventing FailShutdownInvariant)
    // and still receive remote PostCompletionNotification wakes from peer data or teardown.
    //
    {
        FixedGuardedPassage<int, 2> passage;
        RecvSide<int> recv(passage);
        SendSide<int> send(passage);

        std::binary_semaphore consumerParked(0);
        std::atomic<int> poppedValue{-1};
        std::atomic<bool> observedEof{false};

        coop::Cooperator consCoop;
        coop::Thread consThread(&consCoop);

        ASSERT_TRUE(consCoop.Submit([&, recv = std::move(recv)](coop::Context* cCtx) mutable
        {
            auto localRecv = std::move(recv);
            consumerParked.release();
            int v = 0;
            ASSERT_TRUE(localRecv.Pop(cCtx, v));
            poppedValue.store(v, std::memory_order_release);
            EXPECT_FALSE(localRecv.Pop(cCtx, v));
            observedEof.store(true, std::memory_order_release);
        }));

        consumerParked.acquire();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));

        // Request Shutdown() on consCoop BEFORE remote peer pushes or tears down SendSide!
        //
        consCoop.Shutdown();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));

        {
            auto localSend = std::move(send);
            ASSERT_TRUE(localSend.TryPush(777));
            // ~SendSide tears down and posts EOF completion wake to shutting-down consCoop.
        }
    }

    // Symmetric full-ring SendSide::Push satisfied by remote RecvSide teardown after
    // prodCoop.Shutdown() is requested.
    //
    {
        FixedGuardedPassage<int, 1> passage;
        RecvSide<int> recv(passage);
        SendSide<int> send(passage);
        ASSERT_TRUE(send.TryPush(1));

        std::binary_semaphore producerParked(0);
        std::atomic<bool> pushReturnedFalse{false};

        coop::Cooperator prodCoop;
        coop::Thread prodThread(&prodCoop);

        ASSERT_TRUE(prodCoop.Submit([&, send = std::move(send)](coop::Context* pCtx) mutable
        {
            auto localSend = std::move(send);
            producerParked.release();
            bool const ok = localSend.Push(pCtx, 2);
            pushReturnedFalse.store(!ok, std::memory_order_release);
        }));

        producerParked.acquire();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));

        prodCoop.Shutdown();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));

        {
            auto localRecv = std::move(recv);
        }
        // ~Thread joins prodCoop cleanly once remote ~RecvSide wakes the unconditional Push.
    }
}

TEST(GuardedPassageTest, InlineNotificationTeardownAndCancelWakePreventDanglingDoorbellAccess)
{
    // Part 1: destroy FixedGuardedPassage inside an inline notification callback on the bare
    // the bare scheduler stack (Scheduled() == nullptr) while the passage's own wake entry sits
    // later in the very same detached submission batch. Re-entrant DrainSubmissions() must drain
    // the wake immediately without hitting the 5-second destructor timeout.
    //
    {
        coop::Cooperator owner;
        coop::Thread ownerThread(&owner);
        ASSERT_TRUE(owner.SubmitSync([](coop::Context*) {}));

        std::binary_semaphore holdOwner(0);
        std::binary_semaphore ownerHeld(0);
        ASSERT_TRUE(owner.Submit([&](coop::Context*)
        {
            ownerHeld.release();
            holdOwner.acquire();
        }));
        ownerHeld.acquire();

        auto passage = std::make_unique<FixedGuardedPassage<int, 2>>();
        auto recv = std::make_unique<RecvSide<int>>(*passage);
        auto send = std::make_unique<SendSide<int>>(*passage);

        ASSERT_TRUE(owner.Submit([&](coop::Context*) {}));

        // Bind and arm on owner first? Even better: construct & arm on owner before holding owner!
        //
        holdOwner.release();
        ASSERT_TRUE(owner.SubmitSync([&](coop::Context* ctx)
        {
            static coop::Coordinator persistentDoorbell;
            recv->BindWake(ctx, &persistentDoorbell);
            ASSERT_FALSE(recv->ArmWake());
        }));

        // Now hold owner's OS thread so both our inline destroyer notification (E1) and the
        // passage's cross-thread wake notification (E2) accumulate in the SAME detached batch!
        //
        std::binary_semaphore holdBatch(0);
        std::binary_semaphore batchReady(0);
        ASSERT_TRUE(owner.Submit([&](coop::Context*)
        {
            batchReady.release();
            holdBatch.acquire();
        }));
        batchReady.acquire();

        std::binary_semaphore destroyedDone(0);
        struct InlineDestroyer : coop::SubmissionEntry
        {
            std::unique_ptr<RecvSide<int>>* m_recv;
            std::unique_ptr<FixedGuardedPassage<int, 2>>* m_passage;
            std::binary_semaphore* m_done;

            InlineDestroyer(
                std::unique_ptr<RecvSide<int>>* r,
                std::unique_ptr<FixedGuardedPassage<int, 2>>* p,
                std::binary_semaphore* d) noexcept
            : m_recv(r)
            , m_passage(p)
            , m_done(d)
            {
                m_inline = true;
                m_invoke = [](coop::SubmissionEntry* e, coop::Context* scheduled)
                {
                    auto* self = static_cast<InlineDestroyer*>(e);
                    EXPECT_EQ(scheduled, nullptr);
                    EXPECT_FALSE(coop::CanYield());
                    self->m_recv->reset();
                    self->m_passage->reset();
                    self->m_done->release();
                };
                m_destroy = [](coop::SubmissionEntry*) {};
            }
        } destroyer(&recv, &passage, &destroyedDone);

        // Enqueue E1 first, then push & close SendSide from this external thread to enqueue E2
        // behind E1 in the same submission batch!
        //
        ASSERT_TRUE(owner.PostNotification(&destroyer));
        ASSERT_TRUE(send->TryPush(42));
        send.reset();

        holdBatch.release();
        destroyedDone.acquire();
        owner.Shutdown();
    }

    // Part 2: CancelWake() disarms a bound stack Coordinator doorbell so a queued cross-thread
    // cross-thread wake callback running after that stack Coordinator has been destroyed never
    // dereferences the cancelled doorbell pointer.
    //
    {
        FixedGuardedPassage<int, 2> passage;
        RecvSide<int> recv(passage);
        SendSide<int> send(passage);

        test::RunInCooperator([&](coop::Context* ctx)
        {
            {
                auto heapDoorbell = std::make_unique<coop::Coordinator>(ctx);
                recv.BindWake(ctx, heapDoorbell.get());
                ASSERT_FALSE(recv.ArmWake());

                std::thread remotePusher([&]
                {
                    EXPECT_TRUE(send.TryPush(99));
                });
                remotePusher.join();

                // CancelWake() without UnbindWake(), then immediately free heapDoorbell BEFORE
                // yielding to DrainSubmissions(): under ASan, touching heapDoorbell inside
                // InvokeConsumerWake would immediately trigger heap-use-after-free!
                //
                recv.CancelWake();
                heapDoorbell.reset();
            }

            ctx->Yield(true);
            int val = 0;
            EXPECT_TRUE(recv.TryPop(val));
            EXPECT_EQ(val, 99);
            recv.UnbindWake();
        });
    }
}

