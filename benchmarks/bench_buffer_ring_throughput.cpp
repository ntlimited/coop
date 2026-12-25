// Buffer-ring multishot recv throughput & memory comparison across:
//   - classic       : one-shot caller-owned private recv buffer per connection
//   - armed-classic : multishot ArmedHandle over a standard provided-buffer ring
//   - armed-inc     : multishot ArmedHandle over an IOU_PBUF_RING_INC incremental ring (Linux 6.12+)
//   - armed-bundle  : multishot ArmedHandle with IORING_RECVSEND_BUNDLE (Linux 6.10+) on 32/64 KiB bursts
//
// Run pinned and warm: taskset -c the process and discard the first post-build run.

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "coop/cooperator.h"
#include "coop/cooperator_configuration.h"
#include "coop/coordinator.h"
#include "coop/self.h"
#include "coop/thread.h"

#include "coop/io/armed_handle.h"
#include "coop/io/buffer_ring.h"
#include "coop/io/descriptor.h"
#include "coop/io/handle.h"
#include "coop/io/recv.h"
#include "coop/io/send.h"
#include "coop/io/uring.h"

namespace
{

constexpr int kDefaultSlotSize = 4096;
constexpr uint16_t kGroup = 13;

enum class RecvMode
{
    ClassicOneShot,
    ArmedClassic,
    ArmedIncremental,
    ArmedBundle,
};

int PoolBufs(int conns, int msgSize, int slotSize)
{
    int slotsPerMsg = std::max(1, (msgSize + slotSize - 1) / slotSize);
    return conns * slotsPerMsg + 64;
}

long RssKib()
{
    FILE* f = fopen("/proc/self/statm", "r");
    if (!f) return -1;
    long total = 0, resident = 0;
    if (fscanf(f, "%ld %ld", &total, &resident) != 2) resident = -1;
    fclose(f);
    long pageKib = sysconf(_SC_PAGESIZE) / 1024;
    return resident < 0 ? -1 : resident * pageKib;
}

struct Conn
{
    int server;
    int client;
};

std::vector<Conn> MakeConns(int n)
{
    std::vector<Conn> conns;
    conns.reserve(n);
    for (int i = 0; i < n; i++)
    {
        int sv[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) { perror("socketpair"); exit(1); }
        conns.push_back({sv[0], sv[1]});
    }
    return conns;
}

bool ReadN(int fd, char* buf, int n)
{
    int got = 0;
    while (got < n)
    {
        ssize_t r = ::read(fd, buf + got, n - got);
        if (r <= 0) return false;
        got += int(r);
    }
    return true;
}

bool WriteN(int fd, const char* buf, int n)
{
    int put = 0;
    while (put < n)
    {
        ssize_t w = ::write(fd, buf + put, n - put);
        if (w <= 0) return false;
        put += int(w);
    }
    return true;
}

void EchoClassic(int fd, int bufBytes)
{
    coop::io::Descriptor d(coop::io::borrowed, fd, coop::GetUring());
    std::vector<char> buf(size_t(std::max(bufBytes, kDefaultSlotSize)));
    for (;;)
    {
        int n = coop::io::Recv(d, buf.data(), buf.size());
        if (n <= 0) break;
        if (coop::io::SendAll(d, buf.data(), n) <= 0) break;
    }
}

void EchoArmed(
    coop::Context* ctx,
    int fd,
    coop::io::BufferRing* br,
    bool bundle,
    std::atomic<bool>* featureActive)
{
    coop::io::Descriptor d(coop::io::borrowed, fd, coop::GetUring());
    coop::Coordinator coord;
    coop::io::ArmedHandle ah(ctx, d, br, &coord, bundle);
    ah.Arm();
    bool recorded = false;
    for (;;)
    {
        coop::io::ArmedHandle::Chunk c;
        int n = ah.Next(&c);
        if (n == -ENOBUFS)
        {
            ah.Arm();
            continue;
        }
        if (n <= 0) break;
        if (!recorded && featureActive)
        {
            recorded = true;
            featureActive->store(bundle ? ah.BundleEnabled() : br->IsIncremental(),
                                 std::memory_order_relaxed);
        }
        if (coop::io::SendAll(d, c.data, n) <= 0) break;
    }
}

struct Result
{
    double rtPerSec{0.0};
    double mibPerSec{0.0};
    long   rssDeltaKib{0};
    double rssPerConnKib{0.0};
    int    survivors{0};
    int    conns{0};
    bool   featureActive{false};
};

long MeasureIdleRss(
    coop::Context* ctx, bool armed, int conns, int privateBufSize, coop::io::BufferRing* br, bool bundle)
{
    long base = RssKib();
    auto cs = MakeConns(conns);

    if (!armed)
    {
        std::vector<coop::io::Descriptor*> ds;
        std::vector<coop::Coordinator*> cos;
        std::vector<coop::io::Handle*> hs;
        std::vector<char*> bufs;
        for (auto& c : cs)
        {
            auto* d = new coop::io::Descriptor(coop::io::borrowed, c.server, coop::GetUring());
            auto* co = new coop::Coordinator();
            auto* h = new coop::io::Handle(ctx, *d, co);
            char* b = new char[privateBufSize];
            memset(b, 0, privateBufSize);
            coop::io::Recv(*h, b, privateBufSize);
            ds.push_back(d); cos.push_back(co); hs.push_back(h); bufs.push_back(b);
        }
        coop::GetUring()->Poll();
        long after = RssKib();
        for (auto* h : hs) delete h;
        for (auto* co : cos) delete co;
        for (auto* d : ds) delete d;
        for (auto* b : bufs) delete[] b;
        for (auto& c : cs) { close(c.server); close(c.client); }
        return after - base;
    }

    std::vector<coop::io::Descriptor*> ds;
    std::vector<coop::Coordinator*> cos;
    std::vector<coop::io::ArmedHandle*> hs;
    for (auto& c : cs)
    {
        auto* d = new coop::io::Descriptor(coop::io::borrowed, c.server, coop::GetUring());
        auto* co = new coop::Coordinator();
        auto* h = new coop::io::ArmedHandle(ctx, *d, br, co, bundle);
        h->Arm();
        ds.push_back(d); cos.push_back(co); hs.push_back(h);
    }
    coop::GetUring()->Poll();
    long after = RssKib();
    for (auto* h : hs) delete h;
    for (auto* co : cos) delete co;
    for (auto* d : ds) delete d;
    for (auto& c : cs) { close(c.server); close(c.client); }
    return after - base;
}

Result RunMode(
    RecvMode mode,
    int conns,
    int msgSize,
    int slotSize,
    int driverThreads,
    int durationMs,
    bool measureRss = true)
{
    bool const armed = (mode != RecvMode::ClassicOneShot);
    bool const incremental = (mode == RecvMode::ArmedIncremental);
    bool const bundle = (mode == RecvMode::ArmedBundle);

    coop::CooperatorConfiguration cfg;
    cfg.uring.entries = 4096;
    cfg.uring.registeredSlots = 0;
    if (armed)
    {
        cfg.uring.bufferRingEntries = PoolBufs(conns, msgSize, slotSize);
        cfg.uring.bufferRingBufSize = slotSize;
        cfg.uring.bufferRingGroup = kGroup;
        cfg.uring.bufferRingIncremental = incremental;
    }

    coop::Cooperator cooperator(cfg);
    coop::Thread thread(&cooperator);

    auto conns_v = std::make_shared<std::vector<Conn>>();
    auto rss = std::make_shared<long>(0);
    auto featureActive = std::make_shared<std::atomic<bool>>(false);

    cooperator.SubmitSync([&](coop::Context* ctx)
    {
        coop::io::BufferRing* br = armed ? coop::GetUring()->GetBufferRing() : nullptr;
        if (armed && !br)
        {
            fprintf(stderr, "buffer ring not registered -- kernel lacks pbuf-ring support?\n");
            exit(1);
        }
        if (incremental && br)
        {
            featureActive->store(br->IsIncremental(), std::memory_order_relaxed);
        }

        if (measureRss)
        {
            *rss = MeasureIdleRss(
                ctx, armed, conns, std::max(msgSize, slotSize), br, bundle);
        }

        *conns_v = MakeConns(conns);
        for (auto& c : *conns_v)
        {
            int fd = c.server;
            if (armed)
            {
                coop::Spawn([fd, br, bundle, featureActive](coop::Context* h) {
                    h->Detach();
                    EchoArmed(h, fd, br, bundle, featureActive.get());
                });
            }
            else
            {
                coop::Spawn([fd, msgSize](coop::Context* h) {
                    h->Detach();
                    EchoClassic(fd, msgSize);
                });
            }
        }
    });

    struct timeval tv{0, 500 * 1000};   // 500 ms
    for (auto& c : *conns_v) setsockopt(c.client, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    std::atomic<uint64_t> totalRt{0};
    std::atomic<int> survivors{0};
    std::vector<std::thread> drivers;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(durationMs);
    auto t0 = std::chrono::steady_clock::now();

    for (int t = 0; t < driverThreads; t++)
    {
        drivers.emplace_back([&, t]()
        {
            std::vector<char> msg(msgSize, char('a' + t % 26));
            std::vector<char> rbuf(msgSize);
            uint64_t local = 0;
            std::vector<int> live;
            for (int i = t; i < conns; i += driverThreads) live.push_back((*conns_v)[i].client);

            size_t const maxWave = msgSize >= 16384 ? 2 : live.size();
            while (!live.empty() && std::chrono::steady_clock::now() < deadline)
            {
                std::vector<int> stillLive;
                stillLive.reserve(live.size());
                for (size_t base = 0; base < live.size(); base += std::max<size_t>(1, maxWave))
                {
                    size_t const end = std::min(live.size(), base + std::max<size_t>(1, maxWave));
                    std::vector<int> sent;
                    sent.reserve(end - base);
                    for (size_t k = base; k < end; ++k)
                    {
                        if (WriteN(live[k], msg.data(), msgSize)) sent.push_back(live[k]);
                    }
                    for (int fd : sent)
                    {
                        if (ReadN(fd, rbuf.data(), msgSize)) { local++; stillLive.push_back(fd); }
                    }
                }
                live.swap(stillLive);
            }
            totalRt.fetch_add(local, std::memory_order_relaxed);
            survivors.fetch_add(int(live.size()), std::memory_order_relaxed);
        });
    }

    for (auto& d : drivers) d.join();
    auto t1 = std::chrono::steady_clock::now();
    double secs = std::chrono::duration<double>(t1 - t0).count();

    for (auto& c : *conns_v) close(c.client);
    cooperator.SubmitSync([&](coop::Context*) { });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    cooperator.Shutdown();
    for (auto& c : *conns_v) close(c.server);

    Result r;
    r.rtPerSec = double(totalRt.load()) / secs;
    r.mibPerSec = (r.rtPerSec * double(msgSize)) / (1024.0 * 1024.0);
    r.rssDeltaKib = *rss;
    r.rssPerConnKib = double(*rss) / conns;
    r.survivors = survivors.load();
    r.conns = conns;
    r.featureActive = featureActive->load(std::memory_order_relaxed);
    return r;
}

} // namespace

int main(int argc, char** argv)
{
    int conns         = argc > 1 ? atoi(argv[1]) : 256;
    int msgSize       = argc > 2 ? atoi(argv[2]) : 64;
    int driverThreads = argc > 3 ? atoi(argv[3]) : 4;
    int durationMs    = argc > 4 ? atoi(argv[4]) : 1500;

    printf("=== 1. Small-packet A/B/C: Classic vs Armed-Classic vs Armed-Incremental ===\n");
    printf("    conns=%d msg=%dB drivers=%d window=%dms (pool=%d x %dB)\n",
        conns, msgSize, driverThreads, durationMs,
        PoolBufs(conns, msgSize, kDefaultSlotSize), kDefaultSlotSize);

    Result classic = RunMode(
        RecvMode::ClassicOneShot, conns, msgSize, kDefaultSlotSize, driverThreads, durationMs);
    Result armedClassic = RunMode(
        RecvMode::ArmedClassic, conns, msgSize, kDefaultSlotSize, driverThreads, durationMs);
    Result armedInc = RunMode(
        RecvMode::ArmedIncremental, conns, msgSize, kDefaultSlotSize, driverThreads, durationMs);

    printf("\n  classic (one-shot recv, private buffers):\n");
    printf("    throughput : %.0f rt/s (%.1f MiB/s, %d/%d survived)\n",
        classic.rtPerSec, classic.mibPerSec, classic.survivors, classic.conns);
    printf("    idle recv  : +%ld KiB for %d armed (%.3f KiB/conn)\n",
        classic.rssDeltaKib, conns, classic.rssPerConnKib);

    printf("\n  armed-classic (multishot recv, 1 CQE = 1 slot):\n");
    printf("    throughput : %.0f rt/s (%.1f MiB/s, x%.2f vs classic, %d/%d survived)\n",
        armedClassic.rtPerSec, armedClassic.mibPerSec,
        classic.rtPerSec > 0 ? armedClassic.rtPerSec / classic.rtPerSec : 0.0,
        armedClassic.survivors, armedClassic.conns);
    printf("    idle recv  : +%ld KiB for %d armed (%.3f KiB/conn)\n",
        armedClassic.rssDeltaKib, conns, armedClassic.rssPerConnKib);

    printf("\n  armed-incremental (IOU_PBUF_RING_INC, %s):\n",
        armedInc.featureActive ? "active [Linux 6.12+]" : "fallback->classic [kernel < 6.12]");
    printf("    throughput : %.0f rt/s (%.1f MiB/s, x%.2f vs armed-classic, %d/%d survived)\n",
        armedInc.rtPerSec, armedInc.mibPerSec,
        armedClassic.rtPerSec > 0 ? armedInc.rtPerSec / armedClassic.rtPerSec : 0.0,
        armedInc.survivors, armedInc.conns);

    int burstConns = std::min(conns, 64);
    for (int burstSize : {32 * 1024, 64 * 1024})
    {
        printf("\n=== 2. Large-burst multishot (%d KiB over %dB slots, conns=%d) ===\n",
            burstSize / 1024, kDefaultSlotSize, burstConns);
        Result burstClassic = RunMode(
            RecvMode::ArmedClassic, burstConns, burstSize, kDefaultSlotSize,
            driverThreads, durationMs, /*measureRss=*/false);
        Result burstBundle = RunMode(
            RecvMode::ArmedBundle, burstConns, burstSize, kDefaultSlotSize,
            driverThreads, durationMs, /*measureRss=*/false);

        printf("  armed-classic : %.0f rt/s (%.1f MiB/s, %d/%d survived)\n",
            burstClassic.rtPerSec, burstClassic.mibPerSec,
            burstClassic.survivors, burstClassic.conns);
        printf("  armed-bundle  : %.0f rt/s (%.1f MiB/s, x%.2f vs armed-classic, %s, %d/%d survived)\n",
            burstBundle.rtPerSec, burstBundle.mibPerSec,
            burstClassic.rtPerSec > 0 ? burstBundle.rtPerSec / burstClassic.rtPerSec : 0.0,
            burstBundle.featureActive ? "IORING_RECVSEND_BUNDLE active" : "fallback [kernel < 6.10]",
            burstBundle.survivors, burstBundle.conns);
    }

    return 0;
}
