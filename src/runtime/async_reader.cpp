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

#include <condition_variable>
#include <mutex>
#include <thread>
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
      peak_in_flight_(other.peak_in_flight_),
      workers_(std::move(other.workers_)) {}

AsyncFileReader::~AsyncFileReader() { close(); }

#if defined(_WIN32)

// --------------------------------------------------------------------------------- Windows

/// Unused on Windows (overlapped I/O needs no threads); defined so the member can be destroyed.
struct AsyncFileReader::PosixWorkers {};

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

/// queue_depth threads, each taking one queued chunk at a time and pread()ing it. The task
/// table has one entry per queue slot and is allocated once, at open(); read() only moves
/// entries between states under the mutex, so it allocates nothing.
struct AsyncFileReader::PosixWorkers {
    enum class State : std::uint8_t { free, queued, running, done };
    struct Task {
        State state{State::free};
        std::byte* destination{nullptr};
        std::uint64_t offset{0};
        std::uint64_t length{0};
        std::uint64_t got{0};
        int error{0};
    };

    int fd{-1};
    std::mutex mutex;
    std::condition_variable work;  ///< A task was queued, or stop was set.
    std::condition_variable done;  ///< A task finished.
    std::vector<Task> tasks;
    bool stop{false};
    std::vector<std::thread> threads;

    PosixWorkers(int descriptor, std::uint32_t depth) : fd(descriptor), tasks(depth) {
        threads.reserve(depth);
        for (std::uint32_t i = 0; i < depth; ++i) {
            threads.emplace_back([this] { run(); });
        }
    }
    PosixWorkers(const PosixWorkers&) = delete;
    PosixWorkers& operator=(const PosixWorkers&) = delete;
    ~PosixWorkers() {
        {
            const std::lock_guard lock(mutex);
            stop = true;
        }
        work.notify_all();
        for (std::thread& t : threads) {
            t.join();
        }
    }

    void run() {
        std::unique_lock lock(mutex);
        for (;;) {
            Task* task = nullptr;
            work.wait(lock, [&] {
                for (Task& t : tasks) {
                    if (t.state == State::queued) {
                        task = &t;
                        return true;
                    }
                }
                return stop;
            });
            if (task == nullptr) {
                return;  // stop, with nothing left queued
            }
            task->state = State::running;
            std::byte* const destination = task->destination;
            const std::uint64_t offset = task->offset;
            const std::uint64_t length = task->length;
            lock.unlock();

            std::uint64_t got = 0;
            int error = 0;
            while (got < length) {
                const ssize_t n = ::pread(fd, destination + got, length - got, static_cast<off_t>(offset + got));
                if (n < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    error = errno;
                    break;
                }
                if (n == 0) {
                    break;  // End of file.
                }
                got += static_cast<std::uint64_t>(n);
            }

            lock.lock();
            task->got = got;
            task->error = error;
            task->state = State::done;
            done.notify_one();
        }
    }
};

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
    reader.workers_ = std::make_unique<PosixWorkers>(fd, options.queue_depth);
    return reader;
}

void AsyncFileReader::close() noexcept {
    workers_.reset();  // joins the threads before their descriptor goes away
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

std::error_code AsyncFileReader::read(std::span<const ReadRequest> requests) noexcept {
    if (std::error_code ec = validate(requests, alignment())) {
        return ec;
    }
    PosixWorkers& w = *workers_;
    using State = PosixWorkers::State;
    std::error_code first_error;
    std::uint32_t in_flight = 0;
    // Bytes of each slot's chunk that must arrive (the slot's `required`).
    std::unique_lock lock(w.mutex);

    // Accounts for one finished chunk and frees its slot. Called with the mutex held.
    const auto harvest = [&](std::size_t slot) {
        PosixWorkers::Task& task = w.tasks[slot];
        bytes_read_ += task.got;
        if (!first_error) {
            if (task.error != 0) {
                first_error = {task.error, std::generic_category()};
            } else if (task.got < slots_[slot].required) {
                first_error = StreamErrc::short_read;
            }
        }
        task.state = State::free;
        --in_flight;
    };
    // Waits until a slot is free (harvesting finished chunks) and returns it.
    const auto acquire = [&]() -> std::size_t {
        for (;;) {
            for (std::size_t i = 0; i < w.tasks.size(); ++i) {
                if (w.tasks[i].state == State::done) {
                    harvest(i);
                }
                if (w.tasks[i].state == State::free) {
                    return i;
                }
            }
            w.done.wait(lock);
        }
    };

    for (const ReadRequest& request : requests) {
        for (std::uint64_t done = 0; done < request.length && !first_error;) {
            const std::uint64_t length = std::min(options_.max_chunk_bytes, request.length - done);
            const std::size_t slot = acquire();
            if (first_error) {
                break;  // a harvested chunk failed: submit nothing more
            }
            PosixWorkers::Task& task = w.tasks[slot];
            task.destination = request.destination + done;
            task.offset = request.file_offset + done;
            task.length = length;
            task.got = 0;
            task.error = 0;
            task.state = State::queued;
            slots_[slot].required = request.required > done ? std::min(length, request.required - done) : 0;
            ++chunks_;
            ++in_flight;
            peak_in_flight_ = std::max(peak_in_flight_, in_flight);
            w.work.notify_one();
            done += length;
        }
    }
    // Drain: workers write into the caller's buffers, so nothing may still run on return.
    while (in_flight > 0) {
        bool harvested = false;
        for (std::size_t i = 0; i < w.tasks.size(); ++i) {
            if (w.tasks[i].state == State::done) {
                harvest(i);
                harvested = true;
            }
        }
        if (!harvested) {
            w.done.wait(lock);
        }
    }
    return first_error;
}

#endif

}  // namespace blackbox::runtime
