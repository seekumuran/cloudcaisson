#include "blackbox/storage/log_manager.hpp"

#include "checksum.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace blackbox::storage {

namespace {

constexpr std::array<std::byte, 8> kLogMagic = {std::byte{'B'}, std::byte{'B'}, std::byte{'X'}, std::byte{'W'},
                                                std::byte{'A'}, std::byte{'L'}, std::byte{'0'}, std::byte{'1'}};
constexpr std::uint32_t kLogVersion = 1;
constexpr std::size_t kHeaderVersion = 8;
constexpr std::size_t kHeaderMaster = 16;
constexpr std::size_t kHeaderChecksum = 24;

}  // namespace

// ----------------------------------------------------------------------------------------------
// Open
// ----------------------------------------------------------------------------------------------

std::unique_ptr<LogManager> LogManager::open(LogStorage& storage, const LogManagerOptions& options,
                                             std::error_code& ec) {
    ec.clear();
    if (options.buffer_size < kLogRecordHeaderSize) {
        ec = StorageErrc::invalid_argument;
        return nullptr;
    }
    std::unique_ptr<LogManager> log(new LogManager(storage, options));
    if ((ec = log->load())) {
        log->failure_ = ec;  // keep the destructor from writing
        return nullptr;
    }
    return log;
}

LogManager::LogManager(LogStorage& storage, const LogManagerOptions& options)
    : storage_(storage), buffer_capacity_(options.buffer_size) {
    buffer_.reserve(buffer_capacity_);
    spare_.reserve(buffer_capacity_);
}

LogManager::~LogManager() {
    bool failed = false;
    {
        const std::lock_guard lock(append_mutex_);
        failed = static_cast<bool>(failure_);
    }
    if (!failed) {
        static_cast<void>(flush_all());
    }
}

std::error_code LogManager::read_at(std::uint64_t offset, std::span<std::byte> out) {
    std::size_t read = 0;
    if (std::error_code ec = storage_.read_at(offset, out, read)) {
        return ec;
    }
    return read == out.size() ? std::error_code{} : make_error_code(StorageErrc::short_read);
}

std::error_code LogManager::write_header(Lsn master) {
    std::array<std::byte, kLogHeaderSize> header{};
    std::copy(kLogMagic.begin(), kLogMagic.end(), header.begin());
    detail::store_le32(std::span(header).subspan(kHeaderVersion), kLogVersion);
    detail::store_le64(std::span(header).subspan(kHeaderMaster), master);
    detail::store_le32(std::span(header).subspan(kHeaderChecksum), detail::crc32c(std::span(header).first(kHeaderChecksum)));
    if (std::error_code ec = storage_.write_at(0, header)) {
        return ec;
    }
    return storage_.sync();
}

std::error_code LogManager::load() {
    std::uint64_t size = 0;
    if (std::error_code ec = storage_.size(size)) {
        return ec;
    }
    if (size == 0) {
        return write_header(kInvalidLsn);
    }
    if (size < kLogHeaderSize) {
        return StorageErrc::not_a_database;
    }
    std::array<std::byte, kLogHeaderSize> header{};
    if (std::error_code ec = read_at(0, header)) {
        return ec;
    }
    if (!std::equal(kLogMagic.begin(), kLogMagic.end(), header.begin())) {
        return StorageErrc::not_a_database;
    }
    if (detail::load_le32(std::span(header).subspan(kHeaderChecksum)) !=
        detail::crc32c(std::span(header).first(kHeaderChecksum))) {
        return StorageErrc::metadata_corrupt;
    }
    if (detail::load_le32(std::span(header).subspan(kHeaderVersion)) != kLogVersion) {
        return StorageErrc::unsupported_format;
    }
    master_ = detail::load_le64(std::span(header).subspan(kHeaderMaster));

    // Find the end of the valid log: the first record that does not decode is a torn tail.
    Lsn end = kFirstLsn;
    std::vector<std::byte> record;
    LogRecord decoded;
    while (end + kLogRecordHeaderSize <= size) {
        std::array<std::byte, 4> size_field{};
        if (std::error_code ec = read_at(end, size_field)) {
            return ec;
        }
        const std::uint32_t record_size = peek_log_record_size(size_field);
        if (record_size < kLogRecordHeaderSize || record_size > kMaxLogRecordSize || end + record_size > size) {
            break;
        }
        record.resize(record_size);
        if (std::error_code ec = read_at(end, record)) {
            return ec;
        }
        if (decode_log_record(record, end, decoded)) {
            break;
        }
        end += record_size;
    }
    if (end < size) {
        if (std::error_code ec = storage_.truncate(end)) {
            return ec;
        }
        if (std::error_code ec = storage_.sync()) {
            return ec;
        }
        truncated_tail_ = size - end;
    }
    if (master_ >= end || (master_ != kInvalidLsn && master_ < kFirstLsn)) {
        master_ = kInvalidLsn;  // cannot happen with set_master_checkpoint's ordering; be safe
    }
    next_lsn_ = end;
    buffer_start_ = end;
    durable_end_.store(end, std::memory_order_release);
    return {};
}

// ----------------------------------------------------------------------------------------------
// Append and flush
// ----------------------------------------------------------------------------------------------

std::error_code LogManager::append(LogRecord& record) {
    const std::size_t size = record.encoded_size();
    if (size > kMaxLogRecordSize) {
        return StorageErrc::invalid_argument;
    }
    for (;;) {
        std::unique_lock lock(append_mutex_);
        if (failure_) {
            return failure_;
        }
        if (!buffer_.empty() && buffer_.size() + size > buffer_capacity_) {
            const Lsn end = next_lsn_;
            lock.unlock();
            if (std::error_code ec = flush_until(end)) {
                return ec;
            }
            continue;
        }
        record.lsn = next_lsn_;
        record.encode(buffer_);
        next_lsn_ += size;
        records_.fetch_add(1, std::memory_order_relaxed);
        bytes_.fetch_add(size, std::memory_order_relaxed);
        return {};
    }
}

std::error_code LogManager::flush(Lsn lsn) {
    if (lsn < kFirstLsn || lsn >= next_lsn()) {
        return StorageErrc::invalid_lsn;
    }
    return flush_until(lsn + 1);
}

std::error_code LogManager::flush_all() { return flush_until(next_lsn()); }

bool LogManager::become_flusher(Lsn end, std::error_code& done) {
    std::unique_lock lock(flush_mutex_);
    for (;;) {
        if (durable_end_.load(std::memory_order_acquire) >= end) {
            done.clear();
            return false;  // covered by someone else's flush: group commit
        }
        {
            const std::lock_guard append_lock(append_mutex_);
            if (failure_) {
                done = failure_;
                return false;
            }
        }
        if (!flushing_) {
            flushing_ = true;
            return true;
        }
        flush_done_.wait(lock);
    }
}

void LogManager::release_flusher() {
    {
        const std::lock_guard lock(flush_mutex_);
        flushing_ = false;
    }
    flush_done_.notify_all();
}

std::error_code LogManager::flush_until(Lsn end) {
    if (durable_end_.load(std::memory_order_acquire) >= end) {
        return {};
    }
    flush_requests_.fetch_add(1, std::memory_order_relaxed);
    std::error_code done;
    if (!become_flusher(end, done)) {
        return done;
    }
    Lsn start = kInvalidLsn;
    std::error_code ec;
    {
        const std::lock_guard lock(append_mutex_);
        ec = failure_;
        if (!ec) {
            spare_.clear();
            spare_.swap(buffer_);
            start = buffer_start_;
            buffer_start_ = next_lsn_;
        }
    }
    if (!ec && !spare_.empty()) {
        ec = storage_.write_at(start, spare_);
    }
    if (!ec) {
        ec = storage_.sync();
    }
    if (ec) {
        {
            const std::lock_guard lock(append_mutex_);
            if (!failure_) {
                failure_ = ec;
            }
        }
        release_flusher();
        return ec;
    }
    durable_end_.store(start + spare_.size(), std::memory_order_seq_cst);
    flushes_.fetch_add(1, std::memory_order_relaxed);
    if (tail_waiters_.load(std::memory_order_seq_cst) != 0) {
        notify_tail_waiters();
    }
    release_flusher();
    return {};
}

// ----------------------------------------------------------------------------------------------
// Reading, checkpoints, crash simulation
// ----------------------------------------------------------------------------------------------

std::error_code LogManager::read(Lsn lsn, LogRecord& out, Lsn* next) {
    {
        const std::lock_guard lock(append_mutex_);
        if (failure_) {
            return failure_;
        }
        if (lsn < kFirstLsn || lsn >= next_lsn_) {
            return StorageErrc::invalid_lsn;
        }
    }
    if (lsn >= durable_end_.load(std::memory_order_acquire)) {
        if (std::error_code ec = flush_until(lsn + 1)) {
            return ec;
        }
    }
    // Read ahead (never past the durable end) so most records take a single storage read.
    constexpr std::size_t kReadAhead = 4096;
    const Lsn durable = durable_end_.load(std::memory_order_acquire);
    std::vector<std::byte> bytes(static_cast<std::size_t>(std::min<Lsn>(kReadAhead, durable - lsn)));
    if (bytes.size() < 4) {
        return StorageErrc::log_corrupt;
    }
    if (std::error_code ec = read_at(lsn, bytes)) {
        return ec;
    }
    const std::uint32_t size = peek_log_record_size(bytes);
    if (size < kLogRecordHeaderSize || size > kMaxLogRecordSize || lsn + size > durable) {
        return StorageErrc::log_corrupt;
    }
    if (size > bytes.size()) {
        const std::size_t have = bytes.size();
        bytes.resize(size);
        if (std::error_code ec = read_at(lsn + have, std::span(bytes).subspan(have))) {
            return ec;
        }
    }
    if (std::error_code ec = decode_log_record(std::span(bytes).first(size), lsn, out)) {
        return ec;
    }
    if (next != nullptr) {
        *next = lsn + size;
    }
    return {};
}

Lsn LogManager::next_lsn() const {
    const std::lock_guard lock(append_mutex_);
    return next_lsn_;
}

Lsn LogManager::master_checkpoint() const {
    const std::lock_guard lock(flush_mutex_);
    return master_;
}

std::error_code LogManager::set_master_checkpoint(Lsn lsn) {
    if (lsn != kInvalidLsn && lsn >= durable_end_.load(std::memory_order_acquire)) {
        return StorageErrc::invalid_lsn;  // the checkpoint record itself must be durable first
    }
    // Take the flusher role so header writes never interleave with a flush's sync.
    std::error_code done;
    if (!become_flusher(~Lsn{0}, done)) {
        return done;
    }
    std::error_code ec = write_header(lsn);
    if (ec) {
        const std::lock_guard lock(append_mutex_);
        failure_ = ec;
    } else {
        const std::lock_guard lock(flush_mutex_);
        master_ = lsn;
    }
    release_flusher();
    return ec;
}

void LogManager::simulate_crash() {
    const std::lock_guard lock(append_mutex_);
    failure_ = StorageErrc::simulated_crash;
    buffer_.clear();
}

std::error_code LogManager::Barrier::before_page_write(PageId /*page*/, ConstPageSpan data) {
    const Lsn page_lsn = detail::load_le64(data.first(8));
    if (page_lsn == kInvalidLsn || page_lsn < log_.durable_end()) {
        return {};
    }
    return log_.flush(page_lsn);
}

bool LogManager::wait_durable_beyond(Lsn lsn, const std::atomic<bool>& cancel, std::chrono::milliseconds timeout) {
    if (durable_end_.load(std::memory_order_acquire) > lsn) {
        return true;
    }
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::unique_lock lock(tail_mutex_);
    tail_waiters_.fetch_add(1, std::memory_order_seq_cst);
    bool beyond = false;
    for (;;) {
        beyond = durable_end_.load(std::memory_order_seq_cst) > lsn;
        if (beyond || cancel.load(std::memory_order_acquire)) {
            break;
        }
        if (tail_cv_.wait_until(lock, deadline) == std::cv_status::timeout) {
            beyond = durable_end_.load(std::memory_order_seq_cst) > lsn;
            break;
        }
    }
    tail_waiters_.fetch_sub(1, std::memory_order_seq_cst);
    return beyond;
}

void LogManager::notify_tail_waiters() {
    {
        // Taking the mutex orders this notify after any waiter's predicate check.
        const std::lock_guard lock(tail_mutex_);
    }
    tail_cv_.notify_all();
}

LogStats LogManager::stats() const {
    LogStats stats;
    stats.records = records_.load(std::memory_order_relaxed);
    stats.bytes = bytes_.load(std::memory_order_relaxed);
    stats.flushes = flushes_.load(std::memory_order_relaxed);
    stats.flush_requests = flush_requests_.load(std::memory_order_relaxed);
    stats.truncated_tail = truncated_tail_;
    return stats;
}

}  // namespace blackbox::storage
