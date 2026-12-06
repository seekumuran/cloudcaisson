// AsyncFileReader: direct overlapped reads land the right bytes, keep several chunks in flight,
// enforce direct-I/O alignment, and distinguish harmless reads past EOF from short reads.

#include "blackbox/runtime/async_reader.hpp"
#include "blackbox/runtime/pinned_memory.hpp"

#include "runtime_test_util.hpp"

#include <gtest/gtest.h>

#include <fstream>
#include <stdexcept>

namespace {

using namespace blackbox::runtime;
using bbrt_test::ScratchDir;

std::byte byte_at(std::uint64_t i) { return static_cast<std::byte>((i * 2654435761u) >> 24); }

void write_pattern(const std::filesystem::path& path, std::uint64_t size) {
    std::vector<std::byte> bytes(size);
    for (std::uint64_t i = 0; i < size; ++i) {
        bytes[i] = byte_at(i);
    }
    std::ofstream out(path, std::ios::binary);
    out.write(static_cast<const char*>(static_cast<const void*>(bytes.data())), static_cast<std::streamsize>(size));
}

TEST(RuntimeAsyncReader, DirectReadsLandTheRightBytesWithManyChunksInFlight) {
    const ScratchDir dir("aio");
    write_pattern(dir / "f.bin", 256 * 1024 + 100);
    AsyncFileReader::Options options;
    options.queue_depth = 8;
    options.max_chunk_bytes = 4096;
    AsyncFileReader reader = AsyncFileReader::open(dir / "f.bin", options);
#if defined(_WIN32)
    EXPECT_TRUE(reader.direct()) << "NTFS supports FILE_FLAG_NO_BUFFERING";
#endif
    EXPECT_EQ(reader.file_size(), 256u * 1024 + 100);
    PinnedRegion buffer = PinnedRegion::reserve(300 * 1024, PinPolicy::best_effort);

    // Two requests in one batch, the second running past end-of-file.
    const std::uint64_t tail_offset = 256 * 1024;
    const std::vector<ReadRequest> batch = {
        {8192, 128 * 1024, 128 * 1024, buffer.data()},
        {tail_offset, 8192, 100, buffer.data() + 200 * 1024},
    };
    ASSERT_FALSE(reader.read(batch));
    for (std::uint64_t i = 0; i < 128 * 1024; ++i) {
        ASSERT_EQ(buffer.data()[i], byte_at(8192 + i)) << i;
    }
    for (std::uint64_t i = 0; i < 100; ++i) {
        ASSERT_EQ(buffer.data()[200 * 1024 + i], byte_at(tail_offset + i)) << i;
    }
    EXPECT_EQ(reader.chunks_submitted(), 32u + 2u);
    EXPECT_GT(reader.peak_in_flight(), 1u);  // Real overlap, not one read at a time.
    EXPECT_LE(reader.peak_in_flight(), 8u);
    EXPECT_EQ(reader.bytes_read(), 128u * 1024 + 100);
}

TEST(RuntimeAsyncReader, ShortReadsAndMisalignmentAreErrors) {
    const ScratchDir dir("aio-err");
    write_pattern(dir / "f.bin", 10'000);
    AsyncFileReader reader = AsyncFileReader::open(dir / "f.bin", {});
    PinnedRegion buffer = PinnedRegion::reserve(64 * 1024, PinPolicy::best_effort);

    const ReadRequest past_eof{8192, 8192, 8192, buffer.data()};
    EXPECT_EQ(reader.read({&past_eof, 1}), make_error_code(StreamErrc::short_read));
    const ReadRequest beyond{16384, 4096, 0, buffer.data()};
    EXPECT_FALSE(reader.read({&beyond, 1}));  // Nothing required: reading nothing is fine.

    const ReadRequest bad_required{0, 4096, 4097, buffer.data()};
    EXPECT_EQ(reader.read({&bad_required, 1}), std::make_error_code(std::errc::invalid_argument));
    if (reader.direct()) {
        const ReadRequest odd_offset{100, 4096, 0, buffer.data()};
        EXPECT_EQ(reader.read({&odd_offset, 1}), make_error_code(StreamErrc::misaligned_request));
        const ReadRequest odd_length{0, 1000, 0, buffer.data()};
        EXPECT_EQ(reader.read({&odd_length, 1}), make_error_code(StreamErrc::misaligned_request));
        const ReadRequest odd_buffer{0, 4096, 0, buffer.data() + 8};
        EXPECT_EQ(reader.read({&odd_buffer, 1}), make_error_code(StreamErrc::misaligned_request));
    }

    AsyncFileReader::Options buffered;
    buffered.direct = false;
    AsyncFileReader plain = AsyncFileReader::open(dir / "f.bin", buffered);
    EXPECT_FALSE(plain.direct());
    EXPECT_EQ(plain.alignment(), 1u);
    const ReadRequest unaligned{7, 993, 993, buffer.data() + 3};
    ASSERT_FALSE(plain.read({&unaligned, 1}));
    EXPECT_EQ(buffer.data()[3], byte_at(7));
    EXPECT_EQ(buffer.data()[3 + 992], byte_at(999));
}

TEST(RuntimeAsyncReader, RejectsBadOptionsAndMissingFiles) {
    const ScratchDir dir("aio-open");
    write_pattern(dir / "f.bin", 10);
    AsyncFileReader::Options o;
    o.queue_depth = 0;
    EXPECT_THROW((void)AsyncFileReader::open(dir / "f.bin", o), std::invalid_argument);
    o = {};
    o.max_chunk_bytes = 1000;
    EXPECT_THROW((void)AsyncFileReader::open(dir / "f.bin", o), std::invalid_argument);
    EXPECT_THROW((void)AsyncFileReader::open(dir / "missing.bin", {}), std::system_error);
}

}  // namespace
