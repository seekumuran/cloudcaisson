#include "blackbox/storage/lsm/lsm_tree.hpp"

#include "blackbox/storage/lsm/memtable.hpp"
#include "blackbox/storage/lsm/sstable.hpp"
#include "blackbox/storage/storage_error.hpp"

#include "../checksum.hpp"
#include "iterators.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace blackbox::storage::lsm {

namespace {

constexpr std::uint64_t kManifestMagic = 0x464D'4D53'4C58'4242u;  // "BBXLSMMF"
const std::string kManifest = "MANIFEST";
const std::string kManifestTemp = "MANIFEST.tmp";

std::string file_name(std::uint64_t number, const char* suffix) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%06llu.%s", static_cast<unsigned long long>(number), suffix);
    return buffer;
}

/// Parses "<number>.sst" / "<number>.log".
bool parse_name(const std::string& name, std::uint64_t& number, std::string& suffix) {
    const auto dot = name.find('.');
    if (dot == std::string::npos || dot == 0) {
        return false;
    }
    const auto [end, ec] = std::from_chars(name.data(), name.data() + dot, number);
    if (ec != std::errc{} || end != name.data() + dot) {
        return false;
    }
    suffix = name.substr(dot + 1);
    return suffix == "sst" || suffix == "log";
}

void put_u32(std::vector<std::byte>& out, std::uint32_t value) {
    for (std::size_t i = 0; i < 4; ++i) {
        out.push_back(static_cast<std::byte>((value >> (8 * i)) & 0xFFu));
    }
}
void put_u64(std::vector<std::byte>& out, std::uint64_t value) {
    for (std::size_t i = 0; i < 8; ++i) {
        out.push_back(static_cast<std::byte>((value >> (8 * i)) & 0xFFu));
    }
}
void put_bytes(std::vector<std::byte>& out, Bytes bytes) {
    put_u32(out, static_cast<std::uint32_t>(bytes.size()));
    out.insert(out.end(), bytes.begin(), bytes.end());
}

/// Bounds-checked little-endian reader.
struct Reader {
    Bytes in;
    std::size_t pos{0};
    bool ok{true};

    std::uint64_t u64() {
        if (pos + 8 > in.size()) {
            ok = false;
            return 0;
        }
        pos += 8;
        return storage::detail::load_le64(in.subspan(pos - 8, 8));
    }
    std::uint32_t u32() {
        if (pos + 4 > in.size()) {
            ok = false;
            return 0;
        }
        pos += 4;
        return storage::detail::load_le32(in.subspan(pos - 4, 4));
    }
    std::vector<std::byte> bytes() {
        const std::size_t n = u32();
        if (!ok || pos + n > in.size()) {
            ok = false;
            return {};
        }
        pos += n;
        return {in.begin() + static_cast<std::ptrdiff_t>(pos - n), in.begin() + static_cast<std::ptrdiff_t>(pos)};
    }
};

std::error_code read_all(LogStorage& file, std::vector<std::byte>& out) {
    std::uint64_t size = 0;
    if (std::error_code ec = file.size(size)) {
        return ec;
    }
    out.resize(static_cast<std::size_t>(size));
    std::size_t read = 0;
    if (std::error_code ec = file.read_at(0, out, read)) {
        return ec;
    }
    return read == out.size() ? std::error_code{} : make_error_code(StorageErrc::short_read);
}

// Log record: u32 payload length, u32 CRC-32C of payload, payload =
// u64 sequence, u8 type, varint32 key length, key, varint32 value length, value.
std::vector<std::byte> encode_log_record(SequenceNumber sequence, ValueType type, Bytes key, Bytes value) {
    std::vector<std::byte> payload;
    put_u64(payload, sequence);
    payload.push_back(static_cast<std::byte>(type));
    put_varint32(payload, static_cast<std::uint32_t>(key.size()));
    payload.insert(payload.end(), key.begin(), key.end());
    put_varint32(payload, static_cast<std::uint32_t>(value.size()));
    payload.insert(payload.end(), value.begin(), value.end());
    std::vector<std::byte> record;
    put_u32(record, static_cast<std::uint32_t>(payload.size()));
    put_u32(record, storage::detail::crc32c(payload));
    record.insert(record.end(), payload.begin(), payload.end());
    return record;
}

/// Replays records until the end or the first damaged one (a torn tail).
std::uint64_t replay_log(Bytes log, MemTable& memtable, SequenceNumber& last_sequence) {
    std::uint64_t records = 0;
    std::size_t pos = 0;
    while (pos + 8 <= log.size()) {
        const std::size_t length = storage::detail::load_le32(log.subspan(pos, 4));
        const std::uint32_t crc = storage::detail::load_le32(log.subspan(pos + 4, 4));
        if (pos + 8 + length > log.size()) {
            break;
        }
        const Bytes payload = log.subspan(pos + 8, length);
        if (storage::detail::crc32c(payload) != crc || payload.size() < 9) {
            break;
        }
        const SequenceNumber sequence = storage::detail::load_le64(payload.first(8));
        const auto type = static_cast<ValueType>(payload[8]);
        std::size_t at = 9;
        std::uint32_t key_size = 0;
        std::uint32_t value_size = 0;
        if (!get_varint32(payload, at, key_size) || at + key_size > payload.size()) {
            break;
        }
        const Bytes key = payload.subspan(at, key_size);
        at += key_size;
        if (!get_varint32(payload, at, value_size) || at + value_size != payload.size() ||
            (type != ValueType::value && type != ValueType::deletion)) {
            break;
        }
        memtable.add(sequence, type, key, payload.subspan(at, value_size));
        last_sequence = std::max(last_sequence, sequence);
        ++records;
        pos += 8 + length;
    }
    return records;
}

}  // namespace

// ----------------------------------------------------------------------------------------------
// Files and versions
// ----------------------------------------------------------------------------------------------

struct TableFile {
    std::uint64_t number{0};
    std::uint64_t size{0};
    std::uint64_t entries{0};
    std::vector<std::byte> smallest;  // internal keys
    std::vector<std::byte> largest;
    std::unique_ptr<TableReader> reader;
    FileSystem* fs{nullptr};
    std::atomic<bool> obsolete{false};

    TableFile() = default;
    TableFile(const TableFile&) = delete;
    TableFile& operator=(const TableFile&) = delete;
    /// The last reference to a replaced table deletes the file.
    ~TableFile() {
        reader.reset();
        if (obsolete.load() && fs != nullptr) {
            static_cast<void>(fs->remove(file_name(number, "sst")));
        }
    }

    [[nodiscard]] bool overlaps(Bytes low, Bytes high) const noexcept {
        return compare_user_keys(user_key_of(largest), low) >= 0 && compare_user_keys(user_key_of(smallest), high) <= 0;
    }
};

using FilePtr = std::shared_ptr<TableFile>;

/// Immutable once published. Level 0 is newest first; deeper levels are sorted by key.
struct Version {
    std::vector<std::vector<FilePtr>> levels;
};

struct Compaction {
    std::size_t level{0};
    std::vector<FilePtr> inputs;  // from `level`
    std::vector<FilePtr> next;    // overlapping files from level + 1
    bool bottommost{false};
};

// ----------------------------------------------------------------------------------------------
// Impl
// ----------------------------------------------------------------------------------------------

class LsmTree::Impl {
public:
    Impl(FileSystem& fs, const LsmOptions& options) : fs_(fs), options_(options) {}

    std::error_code open();
    void stop(bool crash);

    std::error_code write(ValueType type, Bytes key, Bytes value);
    std::error_code get(Bytes key, std::vector<std::byte>& value);
    std::error_code scan(Bytes from, Bytes to, const std::function<bool(Bytes, Bytes)>& visit);
    std::error_code flush();
    std::error_code wait_for_compactions();
    LsmStats stats();

private:
    // All "needs mutex_" helpers expect the lock held.
    std::error_code make_room(std::unique_lock<std::mutex>& lock, bool force);
    std::error_code new_log(std::uint64_t& number, std::shared_ptr<LogStorage>& file);
    void schedule(std::unique_lock<std::mutex>& lock);
    [[nodiscard]] bool has_work() const;
    void do_work(std::unique_lock<std::mutex>& lock);
    void flush_immutable(std::unique_lock<std::mutex>& lock);
    void run_compaction(std::unique_lock<std::mutex>& lock, Compaction compaction);
    [[nodiscard]] std::optional<Compaction> pick_compaction() const;
    [[nodiscard]] std::uint64_t level_budget(std::size_t level) const;
    /// `oldest_log`: logs below this number hold nothing unflushed and may be deleted.
    std::error_code write_manifest(const Version& version, std::uint64_t oldest_log);
    void background_loop();
    void wait_idle(std::unique_lock<std::mutex>& lock);
    std::uint64_t allocate_file_number();

    std::error_code build_table(std::uint64_t number, InternalIterator& source, FilePtr& out);
    std::error_code open_table(std::uint64_t number, FilePtr& out);
    std::error_code load_manifest(std::uint64_t& log_number);

    FileSystem& fs_;
    LsmOptions options_;

    mutable std::mutex mutex_;
    std::condition_variable work_cv_;  // wakes the background thread
    std::condition_variable done_cv_;  // wakes stalled writers and waiters
    std::shared_ptr<MemTable> mem_;
    std::shared_ptr<MemTable> imm_;
    std::shared_ptr<const Version> version_;
    SequenceNumber last_sequence_{0};
    std::uint64_t next_file_{1};
    std::uint64_t log_number_{0};
    std::uint64_t imm_log_number_{0};
    std::shared_ptr<LogStorage> log_;
    std::uint64_t log_offset_{0};
    std::error_code background_error_;
    bool busy_{false};
    bool shutting_down_{false};
    std::atomic<bool> crashed_{false};
    std::vector<std::vector<std::byte>> compact_pointer_;
    std::thread background_;
    LsmStats stats_;
};

std::uint64_t LsmTree::Impl::allocate_file_number() {
    const std::lock_guard lock(mutex_);
    return next_file_++;
}

std::uint64_t LsmTree::Impl::level_budget(std::size_t level) const {
    std::uint64_t budget = options_.level1_bytes;
    for (std::size_t i = 1; i < level; ++i) {
        budget *= options_.level_multiplier;
    }
    return budget;
}

std::error_code LsmTree::Impl::open_table(std::uint64_t number, FilePtr& out) {
    std::shared_ptr<LogStorage> file;
    if (std::error_code ec = fs_.open(file_name(number, "sst"), false, file)) {
        return ec;
    }
    auto table = std::make_shared<TableFile>();
    if (std::error_code ec = TableReader::open(file, table->reader)) {
        return ec;
    }
    table->number = number;
    table->fs = &fs_;
    out = std::move(table);
    return {};
}

std::error_code LsmTree::Impl::build_table(std::uint64_t number, InternalIterator& source, FilePtr& out) {
    std::shared_ptr<LogStorage> file;
    if (std::error_code ec = fs_.open(file_name(number, "sst"), true, file)) {
        return ec;
    }
    if (std::error_code ec = file->truncate(0)) {
        return ec;
    }
    TableBuilder builder(*file, TableOptions{options_.block_size, options_.bloom_bits_per_key});
    for (source.seek_to_first(); source.valid(); source.next()) {
        if (std::error_code ec = builder.add(source.key(), source.value())) {
            return ec;
        }
    }
    if (std::error_code ec = source.status()) {
        return ec;
    }
    TableInfo info;
    if (std::error_code ec = builder.finish(info)) {
        return ec;
    }
    auto table = std::make_shared<TableFile>();
    if (std::error_code ec = TableReader::open(file, table->reader)) {
        return ec;
    }
    table->number = number;
    table->size = info.file_size;
    table->entries = info.entries;
    table->smallest = std::move(info.smallest);
    table->largest = std::move(info.largest);
    table->fs = &fs_;
    out = std::move(table);
    return {};
}

// ----------------------------------------------------------------------------------------------
// Manifest
// ----------------------------------------------------------------------------------------------

std::error_code LsmTree::Impl::write_manifest(const Version& version, std::uint64_t oldest_log) {
    std::vector<std::byte> out;
    put_u64(out, kManifestMagic);
    put_u64(out, next_file_);
    put_u64(out, last_sequence_);
    put_u64(out, oldest_log);
    put_u32(out, static_cast<std::uint32_t>(version.levels.size()));
    for (const auto& level : version.levels) {
        put_u32(out, static_cast<std::uint32_t>(level.size()));
        for (const FilePtr& file : level) {
            put_u64(out, file->number);
            put_u64(out, file->size);
            put_u64(out, file->entries);
            put_bytes(out, file->smallest);
            put_bytes(out, file->largest);
        }
    }
    put_u32(out, storage::detail::crc32c(out));

    {
        std::shared_ptr<LogStorage> file;
        if (std::error_code ec = fs_.open(kManifestTemp, true, file)) {
            return ec;
        }
        if (std::error_code ec = file->truncate(0)) {
            return ec;
        }
        if (std::error_code ec = file->write_at(0, out)) {
            return ec;
        }
        if (std::error_code ec = file->sync()) {
            return ec;
        }
    }  // closed before the rename
    return fs_.rename(kManifestTemp, kManifest);
}

std::error_code LsmTree::Impl::load_manifest(std::uint64_t& log_number) {
    std::vector<std::byte> bytes;
    {
        std::shared_ptr<LogStorage> file;
        if (std::error_code ec = fs_.open(kManifest, false, file)) {
            return ec;
        }
        if (std::error_code ec = read_all(*file, bytes)) {
            return ec;
        }
    }
    if (bytes.size() < 4 ||
        storage::detail::load_le32(Bytes(bytes).last(4)) != storage::detail::crc32c(Bytes(bytes).first(bytes.size() - 4))) {
        return StorageErrc::metadata_corrupt;
    }
    Reader in{Bytes(bytes).first(bytes.size() - 4)};
    if (in.u64() != kManifestMagic) {
        return StorageErrc::not_a_database;
    }
    next_file_ = in.u64();
    last_sequence_ = in.u64();
    log_number = in.u64();
    const std::size_t levels = in.u32();
    if (!in.ok || levels != options_.max_levels) {
        return in.ok ? make_error_code(StorageErrc::unsupported_format) : make_error_code(StorageErrc::metadata_corrupt);
    }
    auto version = std::make_shared<Version>();
    version->levels.resize(levels);
    for (std::size_t level = 0; level < levels; ++level) {
        const std::size_t count = in.u32();
        for (std::size_t i = 0; in.ok && i < count; ++i) {
            const std::uint64_t number = in.u64();
            const std::uint64_t size = in.u64();
            const std::uint64_t entries = in.u64();
            std::vector<std::byte> smallest = in.bytes();
            std::vector<std::byte> largest = in.bytes();
            if (!in.ok) {
                break;
            }
            FilePtr file;
            if (std::error_code ec = open_table(number, file)) {
                return ec;
            }
            file->size = size;
            file->entries = entries;
            file->smallest = std::move(smallest);
            file->largest = std::move(largest);
            version->levels[level].push_back(std::move(file));
        }
    }
    if (!in.ok || in.pos != in.in.size()) {
        return StorageErrc::metadata_corrupt;
    }
    version_ = std::move(version);
    return {};
}

// ----------------------------------------------------------------------------------------------
// Open / close
// ----------------------------------------------------------------------------------------------

std::error_code LsmTree::Impl::new_log(std::uint64_t& number, std::shared_ptr<LogStorage>& file) {
    number = next_file_++;
    if (std::error_code ec = fs_.open(file_name(number, "log"), true, file)) {
        return ec;
    }
    return file->truncate(0);
}

std::error_code LsmTree::Impl::open() {
    if (options_.max_levels < 2 || options_.l0_compaction_trigger == 0 ||
        options_.l0_stop_writes < options_.l0_compaction_trigger || options_.level_multiplier < 2 ||
        options_.memtable_bytes == 0 || options_.target_file_bytes == 0) {
        return StorageErrc::invalid_argument;
    }
    compact_pointer_.resize(options_.max_levels);
    std::uint64_t log_number = 0;
    if (fs_.exists(kManifest)) {
        if (std::error_code ec = load_manifest(log_number)) {
            return ec;
        }
    } else {
        auto version = std::make_shared<Version>();
        version->levels.resize(options_.max_levels);
        version_ = std::move(version);
    }

    // Delete what a crash left behind; collect the logs that still hold unflushed writes.
    std::vector<std::string> names;
    if (std::error_code ec = fs_.list(names)) {
        return ec;
    }
    std::vector<std::uint64_t> live;
    for (const auto& level : version_->levels) {
        for (const FilePtr& file : level) {
            live.push_back(file->number);
        }
    }
    std::vector<std::uint64_t> logs;
    for (const std::string& name : names) {
        std::uint64_t number = 0;
        std::string suffix;
        if (name == kManifestTemp) {
            static_cast<void>(fs_.remove(name));
            continue;
        }
        if (!parse_name(name, number, suffix)) {
            continue;
        }
        next_file_ = std::max(next_file_, number + 1);
        if (suffix == "sst" && std::find(live.begin(), live.end(), number) == live.end()) {
            static_cast<void>(fs_.remove(name));  // an unfinished flush or compaction output
            ++stats_.orphans_removed;
        } else if (suffix == "log") {
            if (number < log_number) {
                static_cast<void>(fs_.remove(name));
            } else {
                logs.push_back(number);
            }
        }
    }
    std::sort(logs.begin(), logs.end());

    MemTable recovered;
    for (const std::uint64_t number : logs) {
        std::shared_ptr<LogStorage> file;
        if (std::error_code ec = fs_.open(file_name(number, "log"), false, file)) {
            return ec;
        }
        std::vector<std::byte> bytes;
        if (std::error_code ec = read_all(*file, bytes)) {
            return ec;
        }
        stats_.recovered_records += replay_log(bytes, recovered, last_sequence_);
    }
    if (recovered.entries() > 0) {
        FilePtr table;
        const auto iterator = recovered.iterator();
        if (std::error_code ec = build_table(next_file_++, *iterator, table)) {
            return ec;
        }
        auto version = std::make_shared<Version>(*version_);
        version->levels[0].insert(version->levels[0].begin(), std::move(table));
        version_ = std::move(version);
        ++stats_.flushes;
    }
    mem_ = std::make_shared<MemTable>();
    if (std::error_code ec = new_log(log_number_, log_)) {
        return ec;
    }
    if (std::error_code ec = write_manifest(*version_, log_number_)) {
        return ec;
    }
    for (const std::uint64_t number : logs) {
        static_cast<void>(fs_.remove(file_name(number, "log")));
    }
    if (options_.background) {
        background_ = std::thread([this] { background_loop(); });
    }
    return {};
}

void LsmTree::Impl::stop(bool crash) {
    {
        const std::lock_guard lock(mutex_);
        shutting_down_ = true;
        if (crash) {
            crashed_.store(true);
        }
    }
    work_cv_.notify_all();
    done_cv_.notify_all();
    if (background_.joinable()) {
        background_.join();
    }
}

// ----------------------------------------------------------------------------------------------
// Writes
// ----------------------------------------------------------------------------------------------

std::error_code LsmTree::Impl::make_room(std::unique_lock<std::mutex>& lock, bool force) {
    for (;;) {
        if (crashed_.load()) {
            return StorageErrc::simulated_crash;
        }
        if (background_error_) {
            return background_error_;
        }
        if (version_->levels[0].size() >= options_.l0_stop_writes) {
            ++stats_.write_stalls;
            schedule(lock);
            if (options_.background) {
                done_cv_.wait(lock);
            }
            continue;
        }
        if (mem_->entries() == 0 || (!force && mem_->approximate_bytes() < options_.memtable_bytes)) {
            return {};  // never turn an empty memtable into a table
        }
        if (imm_ != nullptr) {
            ++stats_.write_stalls;
            schedule(lock);
            if (options_.background) {
                done_cv_.wait(lock);
            }
            continue;
        }
        std::uint64_t number = 0;
        std::shared_ptr<LogStorage> file;
        if (std::error_code ec = new_log(number, file)) {
            background_error_ = ec;
            return ec;
        }
        imm_ = std::move(mem_);
        imm_log_number_ = log_number_;
        mem_ = std::make_shared<MemTable>();
        log_ = std::move(file);
        log_number_ = number;
        log_offset_ = 0;
        schedule(lock);
        return {};
    }
}

std::error_code LsmTree::Impl::write(ValueType type, Bytes key, Bytes value) {
    std::unique_lock lock(mutex_);
    if (std::error_code ec = make_room(lock, false)) {
        return ec;
    }
    const SequenceNumber sequence = last_sequence_ + 1;
    const auto record = encode_log_record(sequence, type, key, value);
    std::error_code ec = log_->write_at(log_offset_, record);
    if (!ec && options_.sync_writes) {
        ec = log_->sync();
    }
    if (ec) {
        background_error_ = ec;  // the log may now end in a torn record; stop accepting writes
        return ec;
    }
    log_offset_ += record.size();
    mem_->add(sequence, type, key, value);
    last_sequence_ = sequence;
    stats_.user_bytes += key.size() + value.size();
    return {};
}

// ----------------------------------------------------------------------------------------------
// Background work
// ----------------------------------------------------------------------------------------------

bool LsmTree::Impl::has_work() const { return imm_ != nullptr || pick_compaction().has_value(); }

void LsmTree::Impl::schedule(std::unique_lock<std::mutex>& lock) {
    if (options_.background) {
        work_cv_.notify_one();
        return;
    }
    // Inline mode: the calling thread does the work, one item at a time.
    while (!crashed_.load() && !background_error_ && has_work()) {
        if (busy_) {
            done_cv_.wait(lock);
            continue;
        }
        busy_ = true;
        do_work(lock);
        busy_ = false;
        done_cv_.notify_all();
    }
}

void LsmTree::Impl::background_loop() {
    std::unique_lock lock(mutex_);
    for (;;) {
        work_cv_.wait(lock, [this] { return shutting_down_ || (!background_error_ && has_work()); });
        if (shutting_down_) {
            break;
        }
        busy_ = true;
        do_work(lock);
        busy_ = false;
        done_cv_.notify_all();
    }
    done_cv_.notify_all();
}

void LsmTree::Impl::do_work(std::unique_lock<std::mutex>& lock) {
    if (imm_ != nullptr) {
        flush_immutable(lock);
    } else if (auto compaction = pick_compaction()) {
        run_compaction(lock, std::move(*compaction));
    }
}

void LsmTree::Impl::flush_immutable(std::unique_lock<std::mutex>& lock) {
    const std::shared_ptr<MemTable> imm = imm_;
    const std::uint64_t number = next_file_++;
    lock.unlock();
    FilePtr table;
    const auto iterator = imm->iterator();
    const std::error_code built = build_table(number, *iterator, table);
    lock.lock();
    if (crashed_.load()) {
        return;  // the half-made table is an orphan; open() deletes it
    }
    if (built) {
        background_error_ = built;
        return;
    }
    auto version = std::make_shared<Version>(*version_);
    version->levels[0].insert(version->levels[0].begin(), table);
    if (std::error_code ec = write_manifest(*version, log_number_)) {  // imm's log is now obsolete
        background_error_ = ec;
        return;
    }
    version_ = std::move(version);
    imm_.reset();
    static_cast<void>(fs_.remove(file_name(imm_log_number_, "log")));
    ++stats_.flushes;
    stats_.flush_bytes += table->size;
}

std::optional<Compaction> LsmTree::Impl::pick_compaction() const {
    const Version& v = *version_;
    double best = 1.0;
    std::optional<std::size_t> level;
    const double l0 = static_cast<double>(v.levels[0].size()) / static_cast<double>(options_.l0_compaction_trigger);
    if (l0 >= best) {
        best = l0;
        level = 0;
    }
    for (std::size_t i = 1; i + 1 < v.levels.size(); ++i) {
        std::uint64_t bytes = 0;
        for (const FilePtr& file : v.levels[i]) {
            bytes += file->size;
        }
        const double score = static_cast<double>(bytes) / static_cast<double>(level_budget(i));
        if (score > best) {
            best = score;
            level = i;
        }
    }
    if (!level) {
        return std::nullopt;
    }
    Compaction c;
    c.level = *level;
    if (c.level == 0) {
        c.inputs = v.levels[0];
    } else {
        // Round-robin: the first file after where this level's last compaction stopped.
        const auto& files = v.levels[c.level];
        const auto& pointer = compact_pointer_[c.level];
        auto it = std::find_if(files.begin(), files.end(), [&](const FilePtr& f) {
            return pointer.empty() || compare_internal_keys(f->largest, pointer) > 0;
        });
        c.inputs.push_back(it == files.end() ? files.front() : *it);
    }
    std::vector<std::byte> low(user_key_of(c.inputs.front()->smallest).begin(), user_key_of(c.inputs.front()->smallest).end());
    std::vector<std::byte> high(user_key_of(c.inputs.front()->largest).begin(), user_key_of(c.inputs.front()->largest).end());
    for (const FilePtr& file : c.inputs) {
        if (compare_user_keys(user_key_of(file->smallest), low) < 0) {
            low.assign(user_key_of(file->smallest).begin(), user_key_of(file->smallest).end());
        }
        if (compare_user_keys(user_key_of(file->largest), high) > 0) {
            high.assign(user_key_of(file->largest).begin(), user_key_of(file->largest).end());
        }
    }
    for (const FilePtr& file : v.levels[c.level + 1]) {
        if (file->overlaps(low, high)) {
            c.next.push_back(file);
        }
    }
    // The merge consumes the whole of every next-level file, which can reach past the inputs'
    // range; tombstones from that overhang must also be checked against deeper levels, or a
    // dropped tombstone resurrects an older value below (found by the model test once GCC's
    // argument evaluation order gave it a different workload).
    for (const FilePtr& file : c.next) {
        if (compare_user_keys(user_key_of(file->smallest), low) < 0) {
            low.assign(user_key_of(file->smallest).begin(), user_key_of(file->smallest).end());
        }
        if (compare_user_keys(user_key_of(file->largest), high) > 0) {
            high.assign(user_key_of(file->largest).begin(), user_key_of(file->largest).end());
        }
    }
    c.bottommost = true;
    for (std::size_t deeper = c.level + 2; deeper < v.levels.size() && c.bottommost; ++deeper) {
        for (const FilePtr& file : v.levels[deeper]) {
            if (file->overlaps(low, high)) {
                c.bottommost = false;
                break;
            }
        }
    }
    return c;
}

void LsmTree::Impl::run_compaction(std::unique_lock<std::mutex>& lock, Compaction c) {
    lock.unlock();
    std::vector<std::unique_ptr<InternalIterator>> children;
    for (const auto* group : {&c.inputs, &c.next}) {
        for (const FilePtr& file : *group) {
            children.push_back(file->reader->iterator());
        }
    }
    detail::MergingIterator merged(std::move(children));

    std::vector<FilePtr> outputs;
    std::shared_ptr<LogStorage> out_file;
    std::optional<TableBuilder> builder;
    std::uint64_t out_number = 0;
    std::error_code error;
    const auto finish_output = [&] {
        TableInfo info;
        if (std::error_code ec = builder->finish(info)) {
            return ec;
        }
        builder.reset();
        FilePtr table = std::make_shared<TableFile>();
        if (std::error_code ec = TableReader::open(out_file, table->reader)) {
            return ec;
        }
        table->number = out_number;
        table->size = info.file_size;
        table->entries = info.entries;
        table->smallest = std::move(info.smallest);
        table->largest = std::move(info.largest);
        table->fs = &fs_;
        outputs.push_back(std::move(table));
        out_file.reset();
        return std::error_code{};
    };

    std::vector<std::byte> last_user;
    bool has_last = false;
    for (merged.seek_to_first(); merged.valid() && !error; merged.next()) {
        if (crashed_.load()) {
            break;  // abandon below, with the mutex re-taken; outputs become orphans
        }
        const Bytes key = merged.key();
        const Bytes user = user_key_of(key);
        if (has_last && compare_user_keys(user, last_user) == 0) {
            continue;  // an older version: no snapshot can need it once the new version is installed
        }
        last_user.assign(user.begin(), user.end());
        has_last = true;
        if (type_of(key) == ValueType::deletion && c.bottommost) {
            continue;  // nothing deeper for the tombstone to hide
        }
        if (!builder) {
            out_number = allocate_file_number();
            if ((error = fs_.open(file_name(out_number, "sst"), true, out_file))) {
                break;
            }
            if ((error = out_file->truncate(0))) {
                break;
            }
            builder.emplace(*out_file, TableOptions{options_.block_size, options_.bloom_bits_per_key});
        }
        if ((error = builder->add(key, merged.value()))) {
            break;
        }
        if (builder->estimated_size() >= options_.target_file_bytes) {
            error = finish_output();
        }
    }
    if (crashed_.load()) {
        lock.lock();
        return;  // write nothing more after "power loss"
    }
    if (!error) {
        error = merged.status();
    }
    if (!error && builder) {
        error = finish_output();
    }

    lock.lock();
    if (crashed_.load()) {
        return;
    }
    if (error) {
        background_error_ = error;
        return;
    }
    auto version = std::make_shared<Version>(*version_);
    const auto drop = [](std::vector<FilePtr>& level, const std::vector<FilePtr>& gone) {
        std::erase_if(level, [&](const FilePtr& f) { return std::find(gone.begin(), gone.end(), f) != gone.end(); });
    };
    drop(version->levels[c.level], c.inputs);
    drop(version->levels[c.level + 1], c.next);
    auto& target = version->levels[c.level + 1];
    target.insert(target.end(), outputs.begin(), outputs.end());
    std::sort(target.begin(), target.end(),
              [](const FilePtr& a, const FilePtr& b) { return compare_internal_keys(a->smallest, b->smallest) < 0; });
    // A memtable that went immutable while we compacted is not flushed yet: its log must
    // survive this manifest, or a crash now would lose its writes.
    if (std::error_code ec = write_manifest(*version, imm_ != nullptr ? imm_log_number_ : log_number_)) {
        background_error_ = ec;
        return;
    }
    version_ = std::move(version);
    for (const auto* group : {&c.inputs, &c.next}) {
        for (const FilePtr& file : *group) {
            file->obsolete.store(true);  // deleted when the last snapshot using it lets go
        }
    }
    if (c.level > 0) {
        compact_pointer_[c.level] = c.inputs.back()->largest;
    }
    ++stats_.compactions;
    for (const FilePtr& file : outputs) {
        stats_.compaction_bytes += file->size;
    }
}

void LsmTree::Impl::wait_idle(std::unique_lock<std::mutex>& lock) {
    schedule(lock);
    if (options_.background) {
        done_cv_.wait(lock, [this] {
            return crashed_.load() || shutting_down_ || static_cast<bool>(background_error_) || (!busy_ && !has_work());
        });
    }
}

std::error_code LsmTree::Impl::flush() {
    std::unique_lock lock(mutex_);
    if (std::error_code ec = make_room(lock, true)) {
        return ec;
    }
    for (;;) {
        if (crashed_.load()) {
            return StorageErrc::simulated_crash;
        }
        if (background_error_) {
            return background_error_;
        }
        if (imm_ == nullptr) {
            return {};
        }
        schedule(lock);
        if (options_.background && imm_ != nullptr) {
            done_cv_.wait(lock);
        }
    }
}

std::error_code LsmTree::Impl::wait_for_compactions() {
    std::unique_lock lock(mutex_);
    wait_idle(lock);
    if (crashed_.load()) {
        return StorageErrc::simulated_crash;
    }
    return background_error_;
}

// ----------------------------------------------------------------------------------------------
// Reads
// ----------------------------------------------------------------------------------------------

std::error_code LsmTree::Impl::get(Bytes key, std::vector<std::byte>& value) {
    std::shared_ptr<MemTable> mem;
    std::shared_ptr<MemTable> imm;
    std::shared_ptr<const Version> version;
    SequenceNumber snapshot = 0;
    {
        const std::lock_guard lock(mutex_);
        mem = mem_;
        imm = imm_;
        version = version_;
        snapshot = last_sequence_;
    }
    const std::error_code missing = StorageErrc::key_not_found;
    for (const MemTable* table : {mem.get(), imm.get()}) {
        if (table == nullptr) {
            continue;
        }
        switch (table->get(key, snapshot, value)) {
            case MemTable::Lookup::found: return {};
            case MemTable::Lookup::deleted: return missing;
            case MemTable::Lookup::not_found: break;
        }
    }
    const auto probe = [&](const FilePtr& file, std::error_code& result) {
        MemTable::Lookup lookup = MemTable::Lookup::not_found;
        if ((result = file->reader->get(key, snapshot, lookup, value))) {
            return true;
        }
        if (lookup == MemTable::Lookup::found) {
            return true;
        }
        if (lookup == MemTable::Lookup::deleted) {
            result = missing;
            return true;
        }
        return false;
    };
    std::error_code result;
    for (const FilePtr& file : version->levels[0]) {  // newest first
        if (file->overlaps(key, key) && probe(file, result)) {
            return result;
        }
    }
    for (std::size_t level = 1; level < version->levels.size(); ++level) {
        const auto& files = version->levels[level];
        const auto it = std::lower_bound(files.begin(), files.end(), key, [](const FilePtr& f, Bytes k) {
            return compare_user_keys(user_key_of(f->largest), k) < 0;
        });
        if (it != files.end() && (*it)->overlaps(key, key) && probe(*it, result)) {
            return result;
        }
    }
    return missing;
}

std::error_code LsmTree::Impl::scan(Bytes from, Bytes to, const std::function<bool(Bytes, Bytes)>& visit) {
    std::shared_ptr<MemTable> mem;
    std::shared_ptr<MemTable> imm;
    std::shared_ptr<const Version> version;
    SequenceNumber snapshot = 0;
    {
        const std::lock_guard lock(mutex_);
        mem = mem_;
        imm = imm_;
        version = version_;
        snapshot = last_sequence_;
    }
    std::vector<std::unique_ptr<InternalIterator>> children;
    children.push_back(mem->iterator());
    if (imm != nullptr) {
        children.push_back(imm->iterator());
    }
    for (const FilePtr& file : version->levels[0]) {
        children.push_back(file->reader->iterator());
    }
    for (std::size_t level = 1; level < version->levels.size(); ++level) {
        std::vector<detail::LevelFile> files;
        for (const FilePtr& file : version->levels[level]) {
            files.push_back(detail::LevelFile{file, file->reader.get(), file->largest});
        }
        if (!files.empty()) {
            children.push_back(std::make_unique<detail::LevelIterator>(std::move(files)));
        }
    }
    detail::MergingIterator merged(std::move(children));
    std::vector<std::byte> last_user;
    bool has_last = false;
    for (merged.seek(make_internal_key(from, kMaxSequence, ValueType::value)); merged.valid(); merged.next()) {
        const Bytes key = merged.key();
        if (sequence_of(key) > snapshot) {
            continue;  // written after the scan started
        }
        const Bytes user = user_key_of(key);
        if (compare_user_keys(user, to) > 0) {
            break;
        }
        if (has_last && compare_user_keys(user, last_user) == 0) {
            continue;  // an older version
        }
        last_user.assign(user.begin(), user.end());
        has_last = true;
        if (type_of(key) == ValueType::deletion) {
            continue;
        }
        if (!visit(user, merged.value())) {
            break;
        }
    }
    return merged.status();
}

LsmStats LsmTree::Impl::stats() {
    const std::lock_guard lock(mutex_);
    LsmStats s = stats_;
    for (const auto& level : version_->levels) {
        s.files_per_level.push_back(level.size());
        std::uint64_t bytes = 0;
        for (const FilePtr& file : level) {
            bytes += file->size;
            s.bloom_rejections += file->reader->bloom_rejections();
            s.block_reads += file->reader->block_reads();
        }
        s.bytes_per_level.push_back(bytes);
    }
    return s;
}

// ----------------------------------------------------------------------------------------------
// Public wrapper
// ----------------------------------------------------------------------------------------------

std::error_code LsmTree::open(FileSystem& fs, const LsmOptions& options, std::unique_ptr<LsmTree>& out) {
    auto impl = std::make_unique<Impl>(fs, options);
    if (std::error_code ec = impl->open()) {
        impl->stop(/*crash=*/true);
        return ec;
    }
    out.reset(new LsmTree(std::move(impl)));
    return {};
}

LsmTree::LsmTree(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
LsmTree::~LsmTree() { impl_->stop(/*crash=*/false); }

std::error_code LsmTree::put(Bytes key, Bytes value) { return impl_->write(ValueType::value, key, value); }
std::error_code LsmTree::erase(Bytes key) { return impl_->write(ValueType::deletion, key, {}); }
std::error_code LsmTree::get(Bytes key, std::vector<std::byte>& value) { return impl_->get(key, value); }
std::error_code LsmTree::scan(Bytes from, Bytes to, const std::function<bool(Bytes, Bytes)>& visit) {
    return impl_->scan(from, to, visit);
}
std::error_code LsmTree::flush() { return impl_->flush(); }
std::error_code LsmTree::wait_for_compactions() { return impl_->wait_for_compactions(); }
LsmStats LsmTree::stats() { return impl_->stats(); }
void LsmTree::simulate_crash() { impl_->stop(/*crash=*/true); }

}  // namespace blackbox::storage::lsm
