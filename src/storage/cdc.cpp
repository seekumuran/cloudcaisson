#include "blackbox/storage/cdc.hpp"

#include "checksum.hpp"

#include <algorithm>
#include <array>
#include <utility>

namespace blackbox::storage {

namespace {

constexpr std::array<std::byte, 4> kCdcMagic = {std::byte{'B'}, std::byte{'B'}, std::byte{'X'}, std::byte{'C'}};

// Event header offsets.
constexpr std::size_t kEventSize = 4;
constexpr std::size_t kEventChecksum = 8;
constexpr std::size_t kEventCount = 12;
constexpr std::size_t kEventTxn = 16;
constexpr std::size_t kEventCommit = 24;
constexpr std::size_t kEventEnd = 32;
// Change header offsets.
constexpr std::size_t kChangeKind = 0;
constexpr std::size_t kChangeSlot = 4;
constexpr std::size_t kChangeLsn = 8;
constexpr std::size_t kChangePage = 16;
constexpr std::size_t kChangeBefore = 24;
constexpr std::size_t kChangeAfter = 28;

/// Rough per-change memory cost beyond the images, for the buffering budget.
constexpr std::size_t kChangeOverhead = sizeof(RowChange);

RowChange change_of(LogRecord& record) {
    RowChange change;
    switch (record.type) {
        case LogRecordType::insert_tuple: change.kind = RowChangeKind::insert; break;
        case LogRecordType::update_tuple: change.kind = RowChangeKind::update; break;
        default: change.kind = RowChangeKind::erase; break;
    }
    change.lsn = record.lsn;
    change.page = record.page;
    change.slot = record.slot;
    change.before = std::move(record.before);
    change.after = std::move(record.after);
    return change;
}

bool all_zero(std::span<const std::byte> bytes) noexcept {
    return std::all_of(bytes.begin(), bytes.end(), [](std::byte b) { return b == std::byte{0}; });
}

std::size_t change_cost(const RowChange& change) noexcept {
    return kChangeOverhead + change.before.size() + change.after.size();
}

}  // namespace

const char* to_string(RowChangeKind kind) noexcept {
    switch (kind) {
        case RowChangeKind::insert: return "INSERT";
        case RowChangeKind::update: return "UPDATE";
        case RowChangeKind::erase: return "DELETE";
    }
    return "UNKNOWN";
}

// ----------------------------------------------------------------------------------------------
// Event encoding
// ----------------------------------------------------------------------------------------------

std::size_t cdc_event_size(const CommittedTransaction& event) noexcept {
    std::size_t size = kCdcEventHeaderSize;
    for (const RowChange& change : event.changes) {
        size += kCdcChangeHeaderSize + change.before.size() + change.after.size();
    }
    return size;
}

void encode_cdc_event(const CommittedTransaction& event, std::vector<std::byte>& out) {
    const std::size_t size = cdc_event_size(event);
    const std::size_t base = out.size();
    out.resize(base + size, std::byte{0});
    const std::span<std::byte> bytes = std::span(out).subspan(base, size);
    std::copy(kCdcMagic.begin(), kCdcMagic.end(), bytes.begin());
    detail::store_le32(bytes.subspan(kEventSize), static_cast<std::uint32_t>(size));
    detail::store_le32(bytes.subspan(kEventCount), static_cast<std::uint32_t>(event.changes.size()));
    detail::store_le64(bytes.subspan(kEventTxn), event.txn);
    detail::store_le64(bytes.subspan(kEventCommit), event.commit_lsn);
    detail::store_le64(bytes.subspan(kEventEnd), event.end_lsn);
    std::size_t at = kCdcEventHeaderSize;
    for (const RowChange& change : event.changes) {
        const std::span<std::byte> header = bytes.subspan(at, kCdcChangeHeaderSize);
        header[kChangeKind] = static_cast<std::byte>(change.kind);
        detail::store_le16(header.subspan(kChangeSlot), change.slot);
        detail::store_le64(header.subspan(kChangeLsn), change.lsn);
        detail::store_le64(header.subspan(kChangePage), change.page);
        detail::store_le32(header.subspan(kChangeBefore), static_cast<std::uint32_t>(change.before.size()));
        detail::store_le32(header.subspan(kChangeAfter), static_cast<std::uint32_t>(change.after.size()));
        at += kCdcChangeHeaderSize;
        std::copy(change.before.begin(), change.before.end(), bytes.begin() + static_cast<std::ptrdiff_t>(at));
        at += change.before.size();
        std::copy(change.after.begin(), change.after.end(), bytes.begin() + static_cast<std::ptrdiff_t>(at));
        at += change.after.size();
    }
    detail::store_le32(bytes.subspan(kEventChecksum), detail::crc32c(bytes.subspan(kEventCount)));
}

std::error_code decode_cdc_event(std::span<const std::byte> bytes, CommittedTransaction& out, std::size_t& consumed) {
    consumed = 0;
    if (bytes.size() < kCdcEventHeaderSize || !std::equal(kCdcMagic.begin(), kCdcMagic.end(), bytes.begin())) {
        return StorageErrc::log_corrupt;
    }
    const std::uint32_t size = detail::load_le32(bytes.subspan(kEventSize));
    if (size < kCdcEventHeaderSize || size > bytes.size()) {
        return StorageErrc::log_corrupt;
    }
    const std::span<const std::byte> event = bytes.first(size);
    if (detail::load_le32(event.subspan(kEventChecksum)) != detail::crc32c(event.subspan(kEventCount))) {
        return StorageErrc::log_corrupt;
    }
    const std::uint32_t count = detail::load_le32(event.subspan(kEventCount));
    if (count > (size - kCdcEventHeaderSize) / kCdcChangeHeaderSize) {
        return StorageErrc::log_corrupt;
    }
    CommittedTransaction decoded;
    decoded.txn = detail::load_le64(event.subspan(kEventTxn));
    decoded.commit_lsn = detail::load_le64(event.subspan(kEventCommit));
    decoded.end_lsn = detail::load_le64(event.subspan(kEventEnd));
    decoded.changes.reserve(count);
    std::size_t at = kCdcEventHeaderSize;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (size - at < kCdcChangeHeaderSize) {
            return StorageErrc::log_corrupt;
        }
        const std::span<const std::byte> header = event.subspan(at, kCdcChangeHeaderSize);
        const auto kind = static_cast<std::uint8_t>(header[kChangeKind]);
        if (kind < static_cast<std::uint8_t>(RowChangeKind::insert) ||
            kind > static_cast<std::uint8_t>(RowChangeKind::erase) ||
            !all_zero(header.subspan(1, kChangeSlot - 1)) || !all_zero(header.subspan(kChangeSlot + 2, 2))) {
            return StorageErrc::log_corrupt;
        }
        RowChange change;
        change.kind = static_cast<RowChangeKind>(kind);
        change.slot = detail::load_le16(header.subspan(kChangeSlot));
        change.lsn = detail::load_le64(header.subspan(kChangeLsn));
        change.page = detail::load_le64(header.subspan(kChangePage));
        const std::uint32_t before = detail::load_le32(header.subspan(kChangeBefore));
        const std::uint32_t after = detail::load_le32(header.subspan(kChangeAfter));
        at += kCdcChangeHeaderSize;
        if (before > size - at || after > size - at - before) {
            return StorageErrc::log_corrupt;
        }
        const auto images = event.subspan(at);
        change.before.assign(images.begin(), images.begin() + before);
        change.after.assign(images.begin() + before, images.begin() + before + after);
        at += std::size_t{before} + after;
        decoded.changes.push_back(std::move(change));
    }
    if (at != size) {
        return StorageErrc::log_corrupt;
    }
    out = std::move(decoded);
    consumed = size;
    return {};
}

// ----------------------------------------------------------------------------------------------
// CdcReader
// ----------------------------------------------------------------------------------------------

std::unique_ptr<CdcReader> CdcReader::open(LogManager& log, const CdcReaderOptions& options, std::error_code& ec) {
    ec.clear();
    if (options.read_chunk < kLogRecordHeaderSize) {
        ec = StorageErrc::invalid_argument;
        return nullptr;
    }
    const Lsn durable = log.durable_end();
    Lsn start = kFirstLsn;
    if (options.start_at_end) {
        start = durable;
    } else if (options.start_lsn != kInvalidLsn) {
        start = options.start_lsn;
    }
    if (start < kFirstLsn || start > durable) {
        ec = StorageErrc::invalid_lsn;
        return nullptr;
    }
    std::unique_ptr<CdcReader> reader(new CdcReader(log, options, start));
    if (start < durable) {
        // The start must be a record boundary: the record there must decode with its own LSN.
        LogRecord probe;
        if (std::error_code probe_ec = reader->read_record_at(start, durable, probe)) {
            ec = probe_ec == StorageErrc::log_corrupt ? make_error_code(StorageErrc::invalid_lsn) : probe_ec;
            return nullptr;
        }
    }
    return reader;
}

CdcReader::CdcReader(LogManager& log, const CdcReaderOptions& options, Lsn start)
    : log_(log),
      storage_(log.storage()),
      read_chunk_(options.read_chunk),
      max_buffered_(options.max_buffered_bytes),
      cursor_(start),
      window_start_(start) {}

std::uint64_t CdcReader::lag_bytes() const noexcept {
    const Lsn durable = log_.durable_end();
    return durable > cursor_ ? durable - cursor_ : 0;
}

CdcStats CdcReader::stats() const noexcept {
    CdcStats stats = stats_;
    stats.buffered_bytes = buffered_bytes_;
    stats.open_transactions = open_.size();
    return stats;
}

bool CdcReader::wait(const std::atomic<bool>& cancel, std::chrono::milliseconds timeout) {
    return log_.wait_durable_beyond(cursor_, cancel, timeout);
}

std::error_code CdcReader::read_record_at(Lsn lsn, Lsn durable, LogRecord& out) {
    constexpr std::size_t kReadAhead = 4096;
    if (lsn < kFirstLsn || durable - lsn < kLogRecordHeaderSize) {
        return StorageErrc::log_corrupt;
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(std::min<Lsn>(kReadAhead, durable - lsn)));
    std::size_t read = 0;
    if (std::error_code ec = storage_.read_at(lsn, bytes, read)) {
        return ec;
    }
    if (read != bytes.size()) {
        return StorageErrc::short_read;
    }
    const std::uint32_t size = peek_log_record_size(bytes);
    if (size < kLogRecordHeaderSize || size > kMaxLogRecordSize || size > durable - lsn) {
        return StorageErrc::log_corrupt;
    }
    if (size > bytes.size()) {
        const std::size_t have = bytes.size();
        bytes.resize(size);
        if (std::error_code ec = storage_.read_at(lsn + have, std::span(bytes).subspan(have), read)) {
            return ec;
        }
        if (read != size - have) {
            return StorageErrc::short_read;
        }
    }
    return decode_log_record(std::span(bytes).first(size), lsn, out);
}

std::error_code CdcReader::fill(Lsn durable) {
    // Called when window_ holds fewer bytes past the cursor than the next record needs. Keeps
    // the unconsumed tail, then appends up to read_chunk_ more bytes (never past `durable`).
    if (window_pos_ != 0) {
        window_.erase(window_.begin(), window_.begin() + static_cast<std::ptrdiff_t>(window_pos_));
        window_start_ += window_pos_;
        window_pos_ = 0;
    }
    std::size_t need = 4;
    if (window_.size() >= 4) {
        need = std::max<std::size_t>(peek_log_record_size(window_), kLogRecordHeaderSize);
    }
    const Lsn have_end = window_start_ + window_.size();
    const std::size_t available = static_cast<std::size_t>(durable - have_end);
    const std::size_t want = std::min(available, std::max(read_chunk_, need - std::min(need, window_.size())));
    if (want == 0) {
        return StorageErrc::log_corrupt;
    }
    const std::size_t old = window_.size();
    window_.resize(old + want);
    std::size_t read = 0;
    if (std::error_code ec = storage_.read_at(have_end, std::span(window_).subspan(old), read)) {
        window_.resize(old);
        return ec;
    }
    if (read != want) {
        window_.resize(old);
        return StorageErrc::short_read;
    }
    return {};
}

std::error_code CdcReader::poll(std::vector<CommittedTransaction>& out, std::size_t max_transactions) {
    const Lsn durable = log_.durable_end();
    std::size_t emitted_count = 0;
    while (cursor_ < durable && emitted_count < max_transactions) {
        if (durable - cursor_ < kLogRecordHeaderSize) {
            return StorageErrc::log_corrupt;
        }
        if (window_.size() - window_pos_ < 4) {
            if (std::error_code ec = fill(durable)) {
                return ec;
            }
        }
        const std::uint32_t size = peek_log_record_size(std::span(window_).subspan(window_pos_));
        if (size < kLogRecordHeaderSize || size > kMaxLogRecordSize || size > durable - cursor_) {
            return StorageErrc::log_corrupt;
        }
        while (window_.size() - window_pos_ < size) {
            if (std::error_code ec = fill(durable)) {
                return ec;
            }
        }
        LogRecord record;
        if (std::error_code ec = decode_log_record(std::span(window_).subspan(window_pos_, size), cursor_, record)) {
            return ec;
        }
        window_pos_ += size;
        cursor_ += size;
        ++stats_.records_scanned;
        stats_.bytes_scanned += size;
        bool emitted = false;
        if (std::error_code ec = handle(record, durable, out, emitted)) {
            // The record is consumed only once it is handled, so a retry sees it again.
            window_pos_ -= size;
            cursor_ -= size;
            --stats_.records_scanned;
            stats_.bytes_scanned -= size;
            return ec;
        }
        if (emitted) {
            ++emitted_count;
        }
    }
    if (window_pos_ == window_.size()) {
        window_.clear();
        window_start_ = cursor_;
        window_pos_ = 0;
    }
    return {};
}

void CdcReader::forget(std::unordered_map<TxnId, OpenTxn>::iterator it) {
    buffered_bytes_ -= it->second.bytes;
    open_.erase(it);
}

void CdcReader::buffer_change(TxnId /*txn*/, OpenTxn& open, LogRecord& record) {
    RowChange change = change_of(record);
    const std::size_t cost = change_cost(change);
    open.changes.push_back(std::move(change));
    open.bytes += cost;
    buffered_bytes_ += cost;
    while (buffered_bytes_ > max_buffered_) {
        spill_largest();
    }
}

void CdcReader::spill_largest() {
    auto largest = open_.end();
    for (auto it = open_.begin(); it != open_.end(); ++it) {
        if (largest == open_.end() || it->second.bytes > largest->second.bytes) {
            largest = it;
        }
    }
    if (largest == open_.end() || largest->second.bytes == 0) {
        buffered_bytes_ = 0;  // nothing left to drop
        return;
    }
    buffered_bytes_ -= largest->second.bytes;
    largest->second.bytes = 0;
    largest->second.complete = false;
    std::vector<RowChange>().swap(largest->second.changes);
    ++stats_.spills;
}

std::error_code CdcReader::rebuild(const LogRecord& commit, Lsn durable, std::vector<RowChange>& out) {
    out.clear();
    Lsn at = commit.prev_lsn;
    Lsn upper = commit.lsn;
    while (at != kInvalidLsn) {
        if (at >= upper) {
            return StorageErrc::log_corrupt;  // chains only point backwards
        }
        LogRecord record;
        if (std::error_code ec = read_record_at(at, durable, record)) {
            return ec;
        }
        if (record.txn != commit.txn) {
            return StorageErrc::log_corrupt;
        }
        if (record.type == LogRecordType::begin) {
            break;
        }
        if (!is_tuple_operation(record.type)) {
            return StorageErrc::log_corrupt;  // a committed transaction holds only tuple records
        }
        upper = at;
        at = record.prev_lsn;
        out.push_back(change_of(record));
    }
    std::reverse(out.begin(), out.end());
    ++stats_.chain_rebuilds;
    return {};
}

std::error_code CdcReader::handle(LogRecord& record, Lsn durable, std::vector<CommittedTransaction>& out,
                                  bool& emitted) {
    emitted = false;
    const auto it = open_.find(record.txn);
    switch (record.type) {
        case LogRecordType::begin:
            if (it == open_.end()) {
                open_.emplace(record.txn, OpenTxn{});
            }
            return {};
        case LogRecordType::insert_tuple:
        case LogRecordType::update_tuple:
        case LogRecordType::delete_tuple:
            // Unknown transactions began before our start; their COMMIT rebuilds them.
            if (it != open_.end() && it->second.complete && !it->second.aborting) {
                buffer_change(record.txn, it->second, record);
            }
            return {};
        case LogRecordType::commit: {
            CommittedTransaction event;
            event.txn = record.txn;
            event.commit_lsn = record.lsn;
            event.end_lsn = cursor_;
            if (it != open_.end() && it->second.complete) {
                event.changes = std::move(it->second.changes);
            } else if (std::error_code ec = rebuild(record, durable, event.changes)) {
                return ec;
            }
            if (it != open_.end()) {
                forget(it);
            }
            stats_.changes_emitted += event.changes.size();
            ++stats_.transactions_emitted;
            out.push_back(std::move(event));
            emitted = true;
            return {};
        }
        case LogRecordType::abort:
            ++stats_.transactions_discarded;
            if (it != open_.end()) {
                forget(it);
            }
            return {};
        case LogRecordType::clr:
            // Rollback without an ABORT record (crash recovery of a loser): drop its changes now.
            if (it != open_.end() && !it->second.aborting) {
                it->second.aborting = true;
                buffered_bytes_ -= it->second.bytes;
                it->second.bytes = 0;
                std::vector<RowChange>().swap(it->second.changes);
            }
            return {};
        case LogRecordType::end:
            // A committed transaction was already forgotten at COMMIT, so this is a loser.
            if (it != open_.end()) {
                ++stats_.transactions_discarded;
                forget(it);
            }
            return {};
        case LogRecordType::checkpoint:
            return {};
    }
    return StorageErrc::log_corrupt;
}

// ----------------------------------------------------------------------------------------------
// CdcEngine
// ----------------------------------------------------------------------------------------------

std::unique_ptr<CdcEngine> CdcEngine::start(LogManager& log, CdcSink sink, const CdcEngineOptions& options,
                                            std::error_code& ec) {
    ec.clear();
    if (!sink || options.batch_transactions == 0 || options.idle_wait.count() <= 0) {
        ec = StorageErrc::invalid_argument;
        return nullptr;
    }
    auto reader = CdcReader::open(log, options.reader, ec);
    if (ec) {
        return nullptr;
    }
    std::unique_ptr<CdcEngine> engine(new CdcEngine(log, std::move(reader), std::move(sink), options));
    engine->thread_ = std::thread([raw = engine.get()] { raw->run(); });
    return engine;
}

CdcEngine::CdcEngine(LogManager& log, std::unique_ptr<CdcReader> reader, CdcSink sink, const CdcEngineOptions& options)
    : log_(log),
      reader_(std::move(reader)),
      sink_(std::move(sink)),
      batch_(options.batch_transactions),
      idle_wait_(options.idle_wait),
      position_(reader_->position()),
      stats_(reader_->stats()) {}

CdcEngine::~CdcEngine() { stop(); }

void CdcEngine::stop() {
    stop_.store(true, std::memory_order_release);
    log_.notify_tail_waiters();
    if (thread_.joinable()) {
        thread_.join();
    }
}

Lsn CdcEngine::position() const {
    const std::lock_guard lock(mutex_);
    return position_;
}

std::error_code CdcEngine::error() const {
    const std::lock_guard lock(mutex_);
    return error_;
}

CdcStats CdcEngine::stats() const {
    const std::lock_guard lock(mutex_);
    return stats_;
}

std::uint64_t CdcEngine::lag_bytes() const {
    const Lsn durable = log_.durable_end();
    const Lsn position = this->position();
    return durable > position ? durable - position : 0;
}

bool CdcEngine::wait_for_position(Lsn lsn, std::chrono::milliseconds timeout) const {
    std::unique_lock lock(mutex_);
    progress_.wait_for(lock, timeout, [&] { return position_ >= lsn || !running_; });
    return position_ >= lsn;
}

void CdcEngine::run() {
    std::vector<CommittedTransaction> batch;
    std::error_code failure;
    while (!stop_.load(std::memory_order_acquire) && !failure) {
        batch.clear();
        const std::error_code poll_ec = reader_->poll(batch, batch_);
        bool delivered_all = true;
        for (const CommittedTransaction& txn : batch) {
            if (stop_.load(std::memory_order_acquire)) {
                delivered_all = false;
                const std::lock_guard lock(mutex_);
                position_ = txn.commit_lsn;  // undelivered: a restart from here re-emits it
                break;
            }
            if (std::error_code ec = sink_(txn)) {
                failure = ec;
                delivered_all = false;
                const std::lock_guard lock(mutex_);
                position_ = txn.commit_lsn;
                break;
            }
            {
                const std::lock_guard lock(mutex_);
                position_ = txn.end_lsn;
            }
            progress_.notify_all();
        }
        if (poll_ec && !failure) {
            failure = poll_ec;
        }
        {
            const std::lock_guard lock(mutex_);
            if (delivered_all && !poll_ec) {
                position_ = reader_->position();
            }
            stats_ = reader_->stats();
            if (failure) {
                error_ = failure;
            }
        }
        progress_.notify_all();
        if (!failure && batch.size() < batch_) {
            reader_->wait(stop_, idle_wait_);
        }
    }
    {
        const std::lock_guard lock(mutex_);
        running_ = false;
    }
    progress_.notify_all();
}

}  // namespace blackbox::storage
