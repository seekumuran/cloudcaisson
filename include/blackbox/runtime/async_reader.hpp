#pragma once

// bb-runtime block readers: how the weight streamer pulls bytes off the SSD.
//
// BlockReader::read() takes a batch of (file offset, length, destination) requests and returns
// when all of them have landed. AsyncFileReader implements it with real asynchronous I/O:
//
//   * Windows: the file is opened with FILE_FLAG_OVERLAPPED and, by default,
//     FILE_FLAG_NO_BUFFERING — direct I/O that DMAs from the NVMe device straight into the
//     caller's (pinned) buffer, bypassing the page cache, so streaming a 100 GB checkpoint
//     neither copies it twice nor evicts everything else from RAM. Requests are cut into
//     chunks of at most max_chunk_bytes and kept queue_depth-deep in flight (one OVERLAPPED +
//     event per queue slot, created up front), so the device sees parallel reads.
//   * POSIX: O_DIRECT when direct I/O is requested and supported, and a pool of queue_depth
//     threads created at open() that issue pread() concurrently, so the same queue_depth
//     chunks are in flight at once (portable to Linux and macOS without io_uring or libaio).
//
// Direct I/O imposes alignment: every request's offset, length and destination address must
// be multiples of alignment() (4096 in direct mode, which covers 512-byte and 4 KiB sectors).
// A request may run past end-of-file; `required` says how many leading bytes must actually be
// read, and a shorter read fails with StreamErrc::short_read.
//
// No allocation after open(); read() is noexcept. One AsyncFileReader serves one thread at a
// time (the streamer's loader thread).

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <system_error>
#include <vector>

namespace blackbox::runtime {

enum class StreamErrc {
    end_of_stream = 1,    ///< The schedule is exhausted.
    stopped,              ///< stop() was called (or the streamer is shutting down).
    all_buffers_held,     ///< next() would wait forever: every staging buffer is leased.
    short_read,           ///< The file ended before a request's required bytes.
    misaligned_request,   ///< Direct I/O request not aligned to the reader's alignment.
};

[[nodiscard]] const std::error_category& stream_category() noexcept;
[[nodiscard]] std::error_code make_error_code(StreamErrc errc) noexcept;

struct ReadRequest {
    std::uint64_t file_offset = 0;
    std::uint64_t length = 0;     ///< Bytes to request (aligned in direct mode).
    std::uint64_t required = 0;   ///< Leading bytes that must be read (<= length).
    std::byte* destination = nullptr;
};

class BlockReader {
public:
    BlockReader() = default;
    BlockReader(const BlockReader&) = delete;
    BlockReader& operator=(const BlockReader&) = delete;
    virtual ~BlockReader() = default;

    /// Reads every request; returns the first error (all I/O has finished either way).
    [[nodiscard]] virtual std::error_code read(std::span<const ReadRequest> requests) noexcept = 0;
    /// Required alignment of offsets, lengths and destinations (1 = none).
    [[nodiscard]] virtual std::uint64_t alignment() const noexcept = 0;
};

class AsyncFileReader final : public BlockReader {
public:
    struct Options {
        bool direct = true;                          ///< Bypass the page cache if the OS allows.
        std::uint32_t queue_depth = 8;               ///< Chunks in flight at once.
        std::uint64_t max_chunk_bytes = 1u << 20;    ///< Multiple of 4096.
    };

    /// Throws std::system_error if the file cannot be opened, std::invalid_argument for bad
    /// options. Falls back to buffered I/O when the file system refuses direct I/O.
    [[nodiscard]] static AsyncFileReader open(const std::filesystem::path& path, const Options& options);

    AsyncFileReader(AsyncFileReader&& other) noexcept;
    AsyncFileReader& operator=(AsyncFileReader&&) = delete;
    ~AsyncFileReader() override;

    [[nodiscard]] std::error_code read(std::span<const ReadRequest> requests) noexcept override;
    [[nodiscard]] std::uint64_t alignment() const noexcept override { return direct_ ? kDirectAlignment : 1; }

    [[nodiscard]] bool direct() const noexcept { return direct_; }
    [[nodiscard]] std::uint64_t file_size() const noexcept { return file_size_; }
    [[nodiscard]] std::uint64_t bytes_read() const noexcept { return bytes_read_; }
    [[nodiscard]] std::uint64_t chunks_submitted() const noexcept { return chunks_; }
    /// The most chunks that were ever in flight at once.
    [[nodiscard]] std::uint32_t peak_in_flight() const noexcept { return peak_in_flight_; }

    static constexpr std::uint64_t kDirectAlignment = 4096;

private:
    AsyncFileReader() = default;

    struct Slot {
        void* event = nullptr;          ///< Windows: manual-reset event handle.
        std::uint64_t required = 0;     ///< Bytes of this chunk that must arrive.
        bool busy = false;
        alignas(8) unsigned char overlapped[64]{};  ///< Windows OVERLAPPED storage.
    };

    void close() noexcept;

    struct PosixWorkers;  ///< POSIX: the pread() thread pool and its task table (null on Windows).

    void* handle_ = nullptr;    ///< Windows HANDLE.
    int fd_ = -1;               ///< POSIX descriptor.
    bool direct_ = false;
    std::uint64_t file_size_ = 0;
    Options options_{};
    std::vector<Slot> slots_;
    std::uint64_t bytes_read_ = 0;
    std::uint64_t chunks_ = 0;
    std::uint32_t peak_in_flight_ = 0;
    std::unique_ptr<PosixWorkers> workers_;
};

}  // namespace blackbox::runtime

template <>
struct std::is_error_code_enum<blackbox::runtime::StreamErrc> : std::true_type {};
