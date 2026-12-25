// Isolate WebSocket 4-byte XOR payload unmasking, UTF-8 validation, and masked frame
// parsing from socket/kernel cost. Uses an in-memory scripted transport so measurements
// reflect pure userspace SIMD/parser throughput.
//
#include <benchmark/benchmark.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <new>
#include <string>
#include <string_view>
#include <vector>

#include "coop/io/uring.h"
#include "coop/ws/connection.h"
#include "coop/ws/detail/connection_impl.hpp"
#include "coop/ws/detail/simd_ws.h"

namespace
{

void BM_Ws_XorMask(benchmark::State& state)
{
    size_t const payloadLen = static_cast<size_t>(state.range(0));
    size_t const maskOffset = static_cast<size_t>(state.range(1));
    constexpr uint8_t kMask[4] = {0x37, 0xfa, 0x21, 0x3d};

    std::vector<uint8_t> buf(payloadLen + 16, 0x5Au);
    uint8_t* ptr = buf.data() + (maskOffset & 3);

    size_t phase = maskOffset;
    for (auto _ : state)
    {
        phase = coop::ws::detail::XorMask4(ptr, payloadLen, kMask, phase);
        benchmark::DoNotOptimize(phase);
        benchmark::DoNotOptimize(ptr);
        benchmark::ClobberMemory();
    }
    state.SetBytesProcessed(state.iterations() * static_cast<int64_t>(payloadLen));
}

BENCHMARK(BM_Ws_XorMask)
    ->Args({64, 0})
    ->Args({256, 1})
    ->Args({1024, 2})
    ->Args({16384, 3})
    ->Args({65536, 0});

void BM_Ws_IsValidUtf8(benchmark::State& state)
{
    bool const multiByte = state.range(0) != 0;
    size_t const targetLen = static_cast<size_t>(state.range(1));

    std::string text;
    text.reserve(targetLen + 16);
    while (text.size() < targetLen)
    {
        if (multiByte)
        {
            text.append("status=ok \xe2\x82\xac\xc2\xa2\xf0\x9f\x8c\x8d ");
        }
        else
        {
            text.append("{\"type\":\"heartbeat\",\"seq\":123456,\"ok\":true}");
        }
    }
    text.resize(multiByte ? text.size() : targetLen);

    for (auto _ : state)
    {
        bool valid = coop::ws::detail::IsValidUtf8(text.data(), text.size());
        benchmark::DoNotOptimize(valid);
    }
    state.SetBytesProcessed(state.iterations() * static_cast<int64_t>(text.size()));
}

BENCHMARK(BM_Ws_IsValidUtf8)
    ->Args({0, 123})
    ->Args({1, 123})
    ->Args({0, 4096})
    ->Args({1, 4096});

struct LoopingMaskedTransport
{
    std::string_view wire;
    size_t position{0};
    coop::io::Descriptor* descriptor{nullptr};

    coop::io::Descriptor& Descriptor() { return *descriptor; }

    int Recv(void* destination, size_t capacity, int, coop::time::Interval)
    {
        if (position == wire.size())
        {
            position = 0;
        }
        size_t const n = std::min(capacity, wire.size() - position);
        std::memcpy(destination, wire.data() + position, n);
        position += n;
        return static_cast<int>(n);
    }

    int Send(const void*, size_t size, coop::time::Interval)
    {
        return static_cast<int>(size);
    }
};

std::string MakeMaskedWireFrame(size_t payloadSize)
{
    std::string frame;
    frame.reserve(payloadSize + 14);
    frame.push_back(static_cast<char>(0x82)); // FIN | Binary
    if (payloadSize <= 125)
    {
        frame.push_back(static_cast<char>(0x80 | payloadSize));
    }
    else if (payloadSize <= 65535)
    {
        frame.push_back(static_cast<char>(0x80 | 126));
        frame.push_back(static_cast<char>((payloadSize >> 8) & 0xff));
        frame.push_back(static_cast<char>(payloadSize & 0xff));
    }
    else
    {
        frame.push_back(static_cast<char>(0x80 | 127));
        for (int i = 7; i >= 0; --i)
        {
            frame.push_back(static_cast<char>((payloadSize >> (8 * i)) & 0xff));
        }
    }

    constexpr uint8_t kMask[4] = {0x12, 0x34, 0x56, 0x78};
    frame.append(reinterpret_cast<char const*>(kMask), 4);
    for (size_t i = 0; i < payloadSize; ++i)
    {
        frame.push_back(static_cast<char>(static_cast<uint8_t>(i) ^ kMask[i & 3]));
    }
    return frame;
}

void BM_Ws_ParseMaskedFrame(benchmark::State& state)
{
    size_t const payloadSize = static_cast<size_t>(state.range(0));
    std::string const wire = MakeMaskedWireFrame(payloadSize);
    size_t const recvBufSize = std::max<size_t>(4096, wire.size());

    coop::io::Uring ring;
    coop::io::Descriptor descriptor(coop::io::borrowed, -1, &ring);

    using WsConn = coop::ws::Connection<LoopingMaskedTransport>;
    std::vector<std::byte> storage(sizeof(WsConn) + WsConn::ExtraBytes(recvBufSize, 64));
    auto* ws = new (storage.data()) WsConn(
        LoopingMaskedTransport{wire, 0, &descriptor}, nullptr, recvBufSize, 64);

    for (auto _ : state)
    {
        size_t delivered = 0;
        while (auto* f = ws->NextFrame())
        {
            benchmark::DoNotOptimize(f->data);
            delivered += f->size;
            if (f->complete)
            {
                break;
            }
        }
        if (delivered != payloadSize)
        {
            state.SkipWithError("unexpected payload length");
            break;
        }
    }

    state.SetBytesProcessed(state.iterations() * static_cast<int64_t>(payloadSize));
    ws->~WsConn();
}

BENCHMARK(BM_Ws_ParseMaskedFrame)
    ->Arg(64)
    ->Arg(1024)
    ->Arg(16384)
    ->Arg(65536);

} // namespace

BENCHMARK_MAIN();
