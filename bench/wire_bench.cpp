#include "blackbox/wire/crc32c.hpp"
#include "blackbox/wire/frame.hpp"
#include "blackbox/wire/frame_decoder.hpp"

#include <benchmark/benchmark.h>

#include <algorithm>
#include <cstdint>
#include <vector>

namespace {

using namespace blackbox::wire;

std::vector<std::byte> pattern(std::size_t size) {
    std::vector<std::byte> data(size);
    for (std::size_t i = 0; i < size; ++i) {
        data[i] = static_cast<std::byte>((i * 131u + 7u) & 0xFFu);
    }
    return data;
}

FrameHeader header_for(std::uint64_t correlation) {
    FrameHeader header;
    header.stream_id = 1;
    header.correlation_id = correlation;
    return header;
}

void BM_Crc32c(benchmark::State& state) {
    const auto data = pattern(static_cast<std::size_t>(state.range(0)));
    for (auto _ : state) {
        benchmark::DoNotOptimize(crc32c(data));
    }
    state.SetBytesProcessed(static_cast<std::int64_t>(state.iterations()) * state.range(0));
    state.SetLabel(crc32c_hardware_accelerated() ? "sse4.2" : "portable");
}
BENCHMARK(BM_Crc32c)->Arg(64)->Arg(4096)->Arg(1 << 20);

void BM_Crc32cPortable(benchmark::State& state) {
    const auto data = pattern(static_cast<std::size_t>(state.range(0)));
    for (auto _ : state) {
        benchmark::DoNotOptimize(crc32c_extend_portable(0, data));
    }
    state.SetBytesProcessed(static_cast<std::int64_t>(state.iterations()) * state.range(0));
}
BENCHMARK(BM_Crc32cPortable)->Arg(64)->Arg(4096)->Arg(1 << 20);

void BM_EncodeFrameInto(benchmark::State& state) {
    const auto payload = pattern(static_cast<std::size_t>(state.range(0)));
    std::vector<std::byte> out(encoded_size(payload.size()));
    std::uint64_t correlation = 0;
    for (auto _ : state) {
        benchmark::DoNotOptimize(encode_frame_into(header_for(++correlation), payload, out));
    }
    state.SetBytesProcessed(static_cast<std::int64_t>(state.iterations()) * static_cast<std::int64_t>(out.size()));
}
BENCHMARK(BM_EncodeFrameInto)->Arg(0)->Arg(256)->Arg(64 << 10);

void BM_DecodeFrame(benchmark::State& state) {
    const auto payload = pattern(static_cast<std::size_t>(state.range(0)));
    const EncodedFrame frame = encode_frame(header_for(1), payload);
    for (auto _ : state) {
        benchmark::DoNotOptimize(decode_frame(frame.bytes.bytes()));
    }
    state.SetBytesProcessed(static_cast<std::int64_t>(state.iterations()) *
                            static_cast<std::int64_t>(frame.bytes.size()));
}
BENCHMARK(BM_DecodeFrame)->Arg(0)->Arg(256)->Arg(64 << 10);

// 1 MiB of 256-byte-payload frames delivered in 16 KiB chunks, as a socket would.
void BM_StreamDecoder(benchmark::State& state) {
    std::vector<std::byte> stream;
    const auto payload = pattern(256);
    while (stream.size() < (1u << 20)) {
        const EncodedFrame frame = encode_frame(header_for(stream.size()), payload);
        stream.insert(stream.end(), frame.bytes.bytes().begin(), frame.bytes.bytes().end());
    }
    std::vector<BufferSlice> chunks;
    const BufferSlice whole = BufferSlice::adopt(stream);
    for (std::size_t offset = 0; offset < whole.size(); offset += 16384) {
        chunks.push_back(whole.subslice(offset, std::min<std::size_t>(16384, whole.size() - offset)));
    }
    for (auto _ : state) {
        FrameDecoder decoder;
        std::size_t frames = 0;
        for (const BufferSlice& chunk : chunks) {
            decoder.feed(chunk);
            while (decoder.next().status == DecodeStatus::frame) {
                ++frames;
            }
        }
        benchmark::DoNotOptimize(frames);
    }
    state.SetBytesProcessed(static_cast<std::int64_t>(state.iterations()) * static_cast<std::int64_t>(stream.size()));
}
BENCHMARK(BM_StreamDecoder);

}  // namespace
