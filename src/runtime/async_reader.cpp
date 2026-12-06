// AsyncFileReader: overlapped (Windows) / pread (POSIX) chunked reads with a fixed queue depth.

#include "blackbox/runtime/async_reader.hpp"

#include <algorithm>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace blackbox::runtime {

// ------------------------------------------------------------------------------ error category

namespace {

class StreamCategory final : public std::error_category {
public:
    [[nodiscard]] const char* name() const noexcept override { return "bb-stream"; }
    [[nodiscard]] std::string message(int value) const override {
        switch (static_cast<StreamErrc>(value)) {
            case StreamErrc::end_of_stream: return "end of stream";
            case StreamErrc::stopped: return "streamer stopped";
            case StreamErrc::all_buffers_held: return "every staging buffer is leased";
            case StreamErrc::short_read: return "file ended before the required bytes";
            case StreamErrc::misaligned_request: return "direct I/O request is not aligned";
        }
        return "unknown stream error";
    }
};

}  // namespace

const std::error_category& stream_category() noexcept {
    static const StreamCategory category;
    return category;
}

std::error_code make_error_code(StreamErrc errc) noexcept { return {static_cast<int>(errc), stream_category()}; }

// ------------------------------------------------------------------------------------- common

namespace {

bool aligned(std::uint64_t value, std::uint64_t alignment) noexcept { return value % alignment == 0; }

std::error_code validate(std::span<const ReadRequest> requests, std::uint64_t alignment) noexcept {
    for (const ReadRequest& r : requests) {
        if (r.required > r.length || (r.length != 0 && r.destination == nullptr)) {
            return std::make_error_code(std::errc::invalid_argument);
        }
        if (!aligned(r.file_offset, alignment) || !aligned(r.length, alignment) ||
            !aligned(reinterpret_cast<std::uintptr_t>(r.destination), alignment)) {
            return StreamErrc::misaligned_request;
        }
    }
    return {};
}

void validate_options(const AsyncFileReader::Options& options) {
    if (options.queue_depth == 0 || options.queue_depth > 64) {
        throw std::invalid_argument("AsyncFileReader: queue_depth must be in [1, 64]");
    }
    if (options.max_chunk_bytes == 0 || options.max_chunk_bytes % AsyncFileReader::kDirectAlignment != 0 ||
        options.max_chunk_bytes > (1u << 30)) {
        throw std::invalid_argument("AsyncFileReader: max_chunk_bytes must be a multiple of 4096 up to 1 GiB");
    }
}

}  // namespace

AsyncFileReader::AsyncFileReader(AsyncFileReader&& other) noexcept
    : handle_(std::exchange(other.handle_, nullptr)),
      fd_(std::exchange(other.fd_, -1)),
      direct_(other.direct_),
      file_size_(other.file_size_),
      options_(other.options_),
      slots_(std::move(other.slots_)),
      bytes_read_(other.bytes_read_),
      chunks_(other.chunks_),
      peak_in_flight_(other.peak_in_flight_) {}

AsyncFileReader::~AsyncFileReader() { close(); }

#if defined(_WIN32)

// --------------------------------------------------------------------------------- Windows

static_assert(sizeof(OVERLAPPED) <= 64 && alignof(OVERLAPPED) <= 8, "OVERLAPPED storage too small");

AsyncFileReader AsyncFileReader::open(const std::filesystem::path& path, const Options& options) {
    validate_options(options);
    AsyncFileReader reader;
    reader.options_ = options;
    HANDLE h = INVALID_HANDLE_VALUE;
    if (options.direct) {
        h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                        FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, nullptr);
        reader.direct_ = h != INVALID_HANDLE_VALUE;
        if (h == INVALID_HANDLE_VALUE && GetLastError() != ERROR_INVALID_PARAMETER) {
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category(),
                                    "cannot open '" + path.string() + "'");
        }
    }
    if (h == INVALID_HANDLE_VALUE) {
        h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                        FILE_FLAG_OVERLAPPED | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category(),
                                    "cannot open '" + path.string() + "'");
        }
    }
    reader.handle_ = h;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size)) {
        const auto error = static_cast<int>(GetLastError());
        reader.close();
        throw std::system_error(error, std::system_category(), "cannot size '" + path.string() + "'");
    }
    reader.file_size_ = static_cast<std::uint64_t>(size.QuadPart);
    reader.slots_.resize(options.queue_depth);
    for (Slot& slot : reader.slots_) {
        slot.event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (slot.event == nullptr) {
            const auto error = static_cast<int>(GetLastError());
            reader.close();
            throw std::system_error(error, std::system_category(), "CreateEvent");
        }
    }
    return reader;
}

void AsyncFileReader::close() noexcept {
    for (Slot& slot : slots_) {
        if (slot.event != nullptr) {
            CloseHandle(static_cast<HANDLE>(slot.event));
            slot.event = nullptr;
        }
    }
    if (handle_ != nullptr) {
        CloseHandle(static_cast<HANDLE>(handle_));
        handle_ = nullptr;
    }
}

std::error_code AsyncFileReader::read(std::span<const ReadRequest> requests) noexcept {
    if (std::error_code ec = validate(requests, alignment())) {
        return ec;
    }
    HANDLE file = static_cast<HANDLE>(handle_);
    const auto depth = static_cast<std::uint32_t>(slots_.size());
    std::uint32_t head = 0;     // Oldest chunk in flight.
    std::uint32_t in_flight = 0;
    std::error_code first_error;

    // Results of chunks that failed at submission are recorded per slot and reported on completion.
    std::error_code submit_errors[64];

    const auto complete_oldest = [&]() noexcept {
        Slot& slot = slots_[head];
        std::error_code& submit_error = submit_errors[head];
        DWORD transferred = 0;
        if (slot.busy) {
            auto* overlapped = static_cast<OVERLAPPED*>(static_cast<void*>(slot.overlapped));
            if (!GetOverlappedResult(file, overlapped, &transferred, TRUE)) {
                const DWORD error = GetLastError();
                if (error != ERROR_HANDLE_EOF && !first_error) {
                    first_error = std::error_code(static_cast<int>(error), std::system_category());
                }
                transferred = 0;
            }
            slot.busy = false;
        } else if (submit_error && !first_error) {
            first_error = submit_error;
        }
        submit_error.clear();
        if (transferred < slot.required && !first_error) {
            first_error = StreamErrc::short_read;
        }
        bytes_read_ += transferred;
        head = (head + 1) % depth;
        --in_flight;
    };

    for (const ReadRequest& request : requests) {
        for (std::uint64_t done = 0; done < request.length && !first_error;) {
            if (in_flight == depth) {
                complete_oldest();
                if (first_error) {
                    break;
                }
            }
            const std::uint64_t length = std::min(options_.max_chunk_bytes, request.length - done);
            const std::uint32_t index = (head + in_flight) % depth;
            Slot& slot = slots_[index];
            slot.required = request.required > done ? std::min(length, request.required - done) : 0;
            const std::uint64_t offset = request.file_offset + done;
            auto* overlapped = new (slot.overlapped) OVERLAPPED{};
            overlapped->Offset = static_cast<DWORD>(offset & 0xFFFF'FFFFu);
            overlapped->OffsetHigh = static_cast<DWORD>(offset >> 32);
            overlapped->hEvent = static_cast<HANDLE>(slot.event);
            // ReadFile resets hEvent itself when it starts the operation.
            const BOOL started = ReadFile(file, request.destination + done, static_cast<DWORD>(length), nullptr, overlapped);
            const DWORD error = started ? ERROR_SUCCESS : GetLastError();
            if (started || error == ERROR_IO_PENDING) {
                slot.busy = true;
            } else if (error == ERROR_HANDLE_EOF) {
                slot.busy = false;  // Entirely past the end: zero bytes (fine unless required).
            } else {
                slot.busy = false;
                submit_errors[index] = std::error_code(static_cast<int>(error), std::system_category());
            }
            ++chunks_;
            ++in_flight;
            peak_in_flight_ = std::max(peak_in_flight_, in_flight);
            done += length;
        }
        if (first_error) {
            break;
        }
    }
    while (in_flight != 0) {
        complete_oldest();
    }
    return first_error;
}

#else

// ----------------------------------------------------------------------------------- POSIX

AsyncFileReader AsyncFileReader::open(const std::filesystem::path& path, const Options& options) {
    validate_options(options);
    AsyncFileReader reader;
    reader.options_ = options;
    int fd = -1;
#if defined(O_DIRECT)
    if (options.direct) {
        fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECT);
        reader.direct_ = fd >= 0;
    }
#endif
    if (fd < 0) {
        fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            throw std::system_error(errno, std::generic_category(), "cannot open '" + path.string() + "'");
        }
    }
    reader.fd_ = fd;
    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        const int error = errno;
        reader.close();
        throw std::system_error(error, std::generic_category(), "cannot size '" + path.string() + "'");
    }
    reader.file_size_ = static_cast<std::uint64_t>(st.st_size);
    reader.slots_.resize(options.queue_depth);
    return reader;
}

void AsyncFileReader::close() noexcept {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

std::error_code AsyncFileReader::read(std::span<const ReadRequest> requests) noexcept {
    if (std::error_code ec = validate(requests, alignment())) {
        return ec;
    }
    for (const ReadRequest& request : requests) {
        for (std::uint64_t done = 0; done < request.length;) {
            const std::uint64_t length = std::min(options_.max_chunk_bytes, request.length - done);
            const std::uint64_t required = request.required > done ? std::min(length, request.required - done) : 0;
            std::uint64_t got = 0;
            while (got < length) {
                const ssize_t n = ::pread(fd_, request.destination + done + got, static_cast<std::size_t>(length - got),
                                          static_cast<off_t>(request.file_offset + done + got));
                if (n < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    return {errno, std::generic_category()};
                }
                if (n == 0) {
                    break;  // End of file.
                }
                got += static_cast<std::uint64_t>(n);
            }
            ++chunks_;
            peak_in_flight_ = 1;
            bytes_read_ += got;
            if (got < required) {
                return StreamErrc::short_read;
            }
            done += length;
        }
    }
    return {};
}

#endif

}  // namespace blackbox::runtime
