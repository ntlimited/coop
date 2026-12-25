// Standalone targeted-wake panel. See docs/tiered_wake_01.md.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <sched.h>
#include <string>
#include <sys/resource.h>
#include <thread>
#include <vector>

#include "coop/cooperator.h"
#include "coop/dispatch.h"
#include "coop/thread.h"

using Clock = std::chrono::steady_clock;
using coop::detail::WakeTier;

namespace
{
struct Worker
{
    coop::Cooperator co;
    coop::Thread thread;
    explicit Worker(coop::CooperatorConfiguration const& config) : co(config), thread(&co) {}
    ~Worker() { co.Shutdown(); }
};

long Micros(timeval t)
{
    return t.tv_sec * 1000000L + t.tv_usec;
}

void Panel(std::string const& mode, int n, bool warm, int samples)
{
    auto config = coop::s_defaultCooperatorConfiguration;
    config.tieredWake = mode != "eventfd";
    config.wakeDiagnostics = true;
    config.wakeHotUs = mode == "hot" ? 100 : 0;
    config.wakeSemiColdUs = mode == "semi" ? 100 : 0;
    std::vector<std::unique_ptr<Worker>> workers;
    std::atomic<bool> stopWarm{false};
    for (int i = 0; i < n; ++i)
    {
        workers.emplace_back(std::make_unique<Worker>(config));
        if (warm)
            workers.back()->co.Submit(
                [&](coop::Context* ctx)
                {
                    while (!stopWarm.load() && !ctx->IsKilled())
                        ctx->Yield(true);
                });
    }
    WakeTier desired = mode == "cold"   ? WakeTier::Cold
                       : mode == "semi" ? WakeTier::SemiCold
                                        : WakeTier::Hot;
    std::vector<double> latency;
    std::vector<double> tierLatency[3];
    latency.reserve(samples);
    uint64_t counts[3]{};
    int missed = 0;
    rusage before{}, after{};
    getrusage(RUSAGE_SELF, &before);
    for (int i = 0; i < samples; ++i)
    {
        auto& co = workers[i % n]->co;
        if (!warm)
        {
            if (mode == "eventfd")
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            else
            {
                if (!co.SubmitSync([](coop::Context*) {}))
                    std::abort();
                auto end = Clock::now() + std::chrono::milliseconds(10);
                while (co.WakeState() != desired && Clock::now() < end)
                    coop::detail::WakePause();
                if (co.WakeState() != desired)
                    ++missed;
            }
        }
        uint64_t prior[3];
        for (int t = 0; t < 3; ++t)
            prior[t] = co.WakeCount(WakeTier(t));
        std::atomic<bool> done{false};
        double ns = 0;
        auto start = Clock::now();
        if (!co.Submit(
                [&](coop::Context*)
                {
                    ns = std::chrono::duration<double, std::nano>(Clock::now() - start).count();
                    done.store(true, std::memory_order_release);
                }))
            std::abort();
        while (!done.load(std::memory_order_acquire))
            coop::detail::WakePause();
        latency.push_back(ns);
        for (int t = 0; t < 3; ++t)
        {
            auto delta = co.WakeCount(WakeTier(t)) - prior[t];
            counts[t] += delta;
            if (delta == 1)
                tierLatency[t].push_back(ns);
        }
    }
    std::sort(latency.begin(), latency.end());

    // Batch submission measures queueing plus context spawn/drain, without per-task handshakes.
    constexpr int tasks = 32768;
    std::atomic<int> completed{0};
    auto start = Clock::now();
    for (int i = 0; i < tasks; ++i)
        if (!workers[i % n]->co.Submit([&](coop::Context*) { completed.fetch_add(1); }))
            std::abort();
    while (completed.load() != tasks)
        coop::detail::WakePause();
    double seconds = std::chrono::duration<double>(Clock::now() - start).count();
    getrusage(RUSAGE_SELF, &after);
    stopWarm.store(true);
    auto monitor = coop::detail::MonitorName(workers.front()->co.WakeMonitor());
    cpu_set_t mask;
    CPU_ZERO(&mask);
    sched_getaffinity(0, sizeof(mask), &mask);
    std::string tierMedians = "[";
    for (int t = 0; t < 3; ++t)
    {
        auto& values = tierLatency[t];
        std::sort(values.begin(), values.end());
        if (t)
            tierMedians += ",";
        tierMedians += values.empty() ? "null" : std::to_string(values[values.size() / 2]);
    }
    tierMedians += "]";
    std::printf(
        "{\"resource_scope\":\"latency-preparation-and-throughput\",\"tier_p50_ns\":%s,\"mode\":\"%s\",\"cooperators\":%d,\"warm\":%s,\"monitor\":\"%s\",\"cold_transport\":\"%s\","
        "\"cpus\":%d,\"samples\":%d,\"p50_ns\":%.1f,\"p95_ns\":%.1f,\"p99_ns\":%.1f,"
        "\"tasks_per_s\":%.1f,\"observed_hot\":%llu,\"observed_semi\":%llu,"
        "\"observed_cold\":%llu,\"missed_tier\":%d,\"user_us\":%ld,\"system_us\":%ld,"
        "\"minor_faults\":%ld,\"major_faults\":%ld,\"voluntary_switches\":%ld,"
        "\"involuntary_switches\":%ld}\n",
        tierMedians.c_str(), mode.c_str(), n, warm ? "true" : "false", monitor,
        workers.front()->co.WakeUsesMsgRing() ? "msg_ring" : "eventfd", CPU_COUNT(&mask), samples,
        latency[samples / 2], latency[samples * 95 / 100], latency[samples * 99 / 100],
        tasks / seconds, (unsigned long long)counts[0], (unsigned long long)counts[1],
        (unsigned long long)counts[2], missed, Micros(after.ru_utime) - Micros(before.ru_utime),
        Micros(after.ru_stime) - Micros(before.ru_stime), after.ru_minflt - before.ru_minflt,
        after.ru_majflt - before.ru_majflt, after.ru_nvcsw - before.ru_nvcsw,
        after.ru_nivcsw - before.ru_nivcsw);
    std::fflush(stdout);
    workers.clear(); // Join warm contexts before stopWarm and captured counters die.
}
void DispatchPanel(std::string const& mode, int n, bool warm, int samples)
{
    auto config = coop::s_defaultCooperatorConfiguration;
    config.tieredWake = mode != "eventfd";
    config.wakeDiagnostics = true;
    config.wakeHotUs = mode == "hot" ? 100 : 0;
    config.wakeSemiColdUs = mode == "semi" ? 100 : 0;

    std::vector<std::unique_ptr<Worker>> workers;
    std::atomic<bool> stopWarm{false};
    for (int i = 0; i < n; ++i)
    {
        workers.emplace_back(std::make_unique<Worker>(config));
        if (warm)
        {
            workers.back()->co.Submit([&](coop::Context* ctx)
            {
                while (!stopWarm.load(std::memory_order_relaxed) && !ctx->IsKilled())
                    ctx->Yield(true);
            });
        }
    }

    coop::Cooperator caller(config);
    coop::Thread callerThread(&caller);

    std::vector<double> roundTripNs;
    roundTripNs.reserve(samples);
    double fanoutPerSec = 0.0;

    rusage before{}, after{};
    getrusage(RUSAGE_SELF, &before);

    if (!caller.SubmitSync([&](coop::Context* ctx)
    {
        for (int i = 0; i < samples; ++i)
        {
            auto& target = workers[i % n]->co;
            if (!warm)
            {
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
            auto start = Clock::now();
            if (!coop::Dispatch(ctx, &target, []() noexcept {}))
            {
                std::abort();
            }
            roundTripNs.push_back(
                std::chrono::duration<double, std::nano>(Clock::now() - start).count());
        }

        std::vector<coop::Cooperator*> targets(n);
        for (int i = 0; i < n; ++i)
        {
            targets[i] = &workers[i]->co;
        }
        constexpr int kFanoutRounds = 4096;
        auto fanStart = Clock::now();
        for (int r = 0; r < kFanoutRounds; ++r)
        {
            if (!coop::DispatchAll(ctx, targets, [](size_t) noexcept {}))
            {
                std::abort();
            }
        }
        double fanSeconds = std::chrono::duration<double>(Clock::now() - fanStart).count();
        fanoutPerSec = (static_cast<double>(kFanoutRounds) * n) / fanSeconds;
    }))
    {
        std::abort();
    }

    getrusage(RUSAGE_SELF, &after);
    std::sort(roundTripNs.begin(), roundTripNs.end());
    stopWarm.store(true, std::memory_order_release);
    caller.Shutdown();

    std::printf(
        "{\"primitive\":\"dispatch\",\"mode\":\"%s\",\"cooperators\":%d,\"warm\":%s,"
        "\"samples\":%d,\"rt_p50_ns\":%.1f,\"rt_p95_ns\":%.1f,\"rt_p99_ns\":%.1f,"
        "\"fanout_dispatches_per_s\":%.1f,\"user_us\":%ld,\"system_us\":%ld}\n",
        mode.c_str(), n, warm ? "true" : "false", samples,
        roundTripNs[samples / 2], roundTripNs[samples * 95 / 100], roundTripNs[samples * 99 / 100],
        fanoutPerSec, Micros(after.ru_utime) - Micros(before.ru_utime),
        Micros(after.ru_stime) - Micros(before.ru_stime));
    std::fflush(stdout);
    workers.clear();
}

void ContendPanel(std::string const& mode, int producers, bool warm, int samples)
{
    auto config = coop::s_defaultCooperatorConfiguration;
    config.tieredWake = mode != "eventfd";
    config.wakeDiagnostics = true;
    config.wakeHotUs = mode == "hot" ? 100 : 0;
    config.wakeSemiColdUs = mode == "semi" ? 100 : 0;

    Worker target(config);
    std::atomic<bool> stopWarm{false};
    if (warm)
    {
        target.co.Submit([&](coop::Context* ctx)
        {
            while (!stopWarm.load(std::memory_order_relaxed) && !ctx->IsKilled())
            {
                ctx->Yield(true);
            }
        });
    }

    struct NoteSlot : coop::SubmissionEntry
    {
        std::atomic<int>* completed{nullptr};
        void Init(std::atomic<int>* c) noexcept
        {
            completed = c;
            m_inline = true;
            m_invoke = [](coop::SubmissionEntry* e, coop::Context*)
            {
                static_cast<NoteSlot*>(e)->completed->fetch_add(1, std::memory_order_release);
            };
            m_destroy = [](coop::SubmissionEntry*) {};
        }
    };

    int const perProducer = std::max(1, samples / producers);
    int const totalItems = perProducer * producers;
    std::vector<NoteSlot> notes(totalItems);
    std::atomic<int> notesCompleted{0};
    for (auto& note : notes)
    {
        note.Init(&notesCompleted);
    }

    rusage before{}, after{};
    getrusage(RUSAGE_SELF, &before);

    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    threads.reserve(producers);
    for (int p = 0; p < producers; ++p)
    {
        threads.emplace_back([&, p]
        {
            ready.fetch_add(1, std::memory_order_acq_rel);
            while (!go.load(std::memory_order_acquire))
            {
                coop::detail::WakePause();
            }
            int const base = p * perProducer;
            for (int i = 0; i < perProducer; ++i)
            {
                if (!target.co.PostNotification(&notes[base + i]))
                {
                    std::abort();
                }
            }
        });
    }
    while (ready.load(std::memory_order_acquire) != producers)
    {
        coop::detail::WakePause();
    }
    auto noteStart = Clock::now();
    go.store(true, std::memory_order_release);
    for (auto& t : threads)
    {
        t.join();
    }
    while (notesCompleted.load(std::memory_order_acquire) != totalItems)
    {
        coop::detail::WakePause();
    }
    double const noteSeconds = std::chrono::duration<double>(Clock::now() - noteStart).count();

    threads.clear();
    ready.store(0, std::memory_order_relaxed);
    go.store(false, std::memory_order_relaxed);
    uint64_t dispatchAcc = 0;
    for (int p = 0; p < producers; ++p)
    {
        threads.emplace_back([&]
        {
            ready.fetch_add(1, std::memory_order_acq_rel);
            while (!go.load(std::memory_order_acquire))
            {
                coop::detail::WakePause();
            }
            for (int i = 0; i < perProducer; ++i)
            {
                if (!coop::Dispatch(&target.co, [&]() noexcept { ++dispatchAcc; }))
                {
                    std::abort();
                }
            }
        });
    }
    while (ready.load(std::memory_order_acquire) != producers)
    {
        coop::detail::WakePause();
    }
    auto dispatchStart = Clock::now();
    go.store(true, std::memory_order_release);
    for (auto& t : threads)
    {
        t.join();
    }
    double const dispatchSeconds =
        std::chrono::duration<double>(Clock::now() - dispatchStart).count();
    getrusage(RUSAGE_SELF, &after);
    stopWarm.store(true, std::memory_order_release);

    std::printf(
        "{\"primitive\":\"mpsc_contend\",\"mode\":\"%s\",\"producers\":%d,\"warm\":%s,"
        "\"items\":%d,\"notifications_per_s\":%.1f,\"dispatches_per_s\":%.1f,"
        "\"eventfd_writes\":%llu,\"user_us\":%ld,\"system_us\":%ld}\n",
        mode.c_str(), producers, warm ? "true" : "false", totalItems,
        totalItems / noteSeconds, totalItems / dispatchSeconds,
        static_cast<unsigned long long>(target.co.EventfdWakeWrites()),
        Micros(after.ru_utime) - Micros(before.ru_utime),
        Micros(after.ru_stime) - Micros(before.ru_stime));
    std::fflush(stdout);
}
} // namespace

int main(int argc, char** argv)
{
    std::string onlyMode;
    bool runDispatch = false;
    bool runContend = false;
    int onlyN = 0, samples = 1000;
    for (int i = 1; i < argc; ++i)
    {
        std::string arg = argv[i];
        if (arg == "--mode" && i + 1 < argc)
            onlyMode = argv[++i];
        else if (arg == "--cooperators" && i + 1 < argc)
            onlyN = std::atoi(argv[++i]);
        else if (arg == "--producers" && i + 1 < argc)
        {
            onlyN = std::atoi(argv[++i]);
            runContend = true;
        }
        else if (arg == "--samples" && i + 1 < argc)
            samples = std::atoi(argv[++i]);
        else if (arg == "--dispatch")
            runDispatch = true;
        else if (arg == "--contend")
            runContend = true;
        else
            return 2;
    }
    if (samples < 100 || samples > 1000000 || onlyN < 0 || onlyN > 16)
        return 2;
    if (!onlyMode.empty() && onlyMode != "eventfd" && onlyMode != "hot" && onlyMode != "semi" &&
        onlyMode != "cold")
        return 2;
    for (int n = onlyN ? onlyN : 1; n <= (onlyN ? onlyN : 16); ++n)
        for (auto const& mode : {"eventfd", "hot", "semi", "cold"})
        {
            if (!onlyMode.empty() && onlyMode != mode)
                continue;
            for (bool warm : {false, true})
            {
                if (runContend)
                    ContendPanel(mode, n, warm, samples);
                else if (runDispatch)
                    DispatchPanel(mode, n, warm, samples);
                else
                    Panel(mode, n, warm, samples);
            }
        }
}
