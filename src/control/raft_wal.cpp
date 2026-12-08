#include "blackbox/control/raft_wal.hpp"

#include "blackbox/chaos/fail_point.hpp"

#include "codec.hpp"

#include "blackbox/wire/crc32c.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <optional>
#include <utility>

namespace blackbox::control {

namespace {

constexpr std::array<std::byte, 8> kMagic = {std::byte{'B'}, std::byte{'B'}, std::byte{'X'}, std::byte{'R'},
                                             std::byte{'A'}, std::byte{'F'}, std::byte{'T'}, std::byte{'1'}};
constexpr std::size_t kHeaderSize = 24;
constexpr std::size_t kRecordHeader = 8;
constexpr std::uint32_t kMaxRecord = 256u << 20;

enum class RecordType : std::uint8_t {
    batch = 1,             ///< One whole Ready: atomic under a torn tail.
    snapshot_compact = 2,  ///< A local compaction.
};

constexpr std::uint8_t kHasHardState = 1;
constexpr std::uint8_t kHasSnapshot = 2;

std::string file_name(std::uint64_t generation) {
    std::array<char, 40> buffer{};
    const int n = std::snprintf(buffer.data(), buffer.size(), "raft-%020llu.wal",
                                static_cast<unsigned long long>(generation));
    return std::string(buffer.data(), static_cast<std::size_t>(n));
}

bool parse_generation(const std::string& name, std::uint64_t& out) {
    if (name.size() != 29 || !name.starts_with("raft-") || !name.ends_with(".wal")) {
        return false;
    }
    const char* first = name.data() + 5;
    const char* last = first + 20;
    const auto [ptr, ec] = std::from_chars(first, last, out);
    return ec == std::errc{} && ptr == last;
}

std::vector<std::byte> header(std::uint64_t generation) {
    std::vector<std::byte> out(kMagic.begin(), kMagic.end());
    detail::ByteWriter w(out);
    w.u64(generation);
    w.u32(wire::crc32c(std::span(out).first(16)));
    w.u32(0);
    return out;
}

/// Appends one framed record built by `fill`.
template <typename Fill>
void record(std::vector<std::byte>& out, RecordType type, Fill fill) {
    std::vector<std::byte> body;
    detail::ByteWriter w(body);
    w.u8(static_cast<std::uint8_t>(type));
    fill(w);
    detail::ByteWriter frame(out);
    frame.u32(static_cast<std::uint32_t>(body.size()));
    frame.u32(wire::crc32c(body));
    out.insert(out.end(), body.begin(), body.end());
}

/// One batch record: [hard state] [snapshot (replaces the log)] [entries (replace from their
/// first index)]. Being a single checksummed record, it is recovered whole or not at all.
void batch_record(std::vector<std::byte>& out, const std::optional<HardState>& hs,
                  const std::optional<Snapshot>& snapshot, std::span<const LogEntry> entries) {
    record(out, RecordType::batch, [&](detail::ByteWriter& w) {
        w.u8(static_cast<std::uint8_t>((hs ? kHasHardState : 0) | (snapshot ? kHasSnapshot : 0)));
        if (hs) {
            w.u64(hs->term);
            w.u64(hs->voted_for);
            w.u64(hs->commit);
        }
        if (snapshot) {
            w.snapshot(*snapshot);
        }
        w.u32(static_cast<std::uint32_t>(entries.size()));
        for (const LogEntry& e : entries) {
            w.entry(e);
        }
    });
}

void compact_record(std::vector<std::byte>& out, const Snapshot& snapshot) {
    record(out, RecordType::snapshot_compact, [&](detail::ByteWriter& w) { w.snapshot(snapshot); });
}

/// Replaces `state`'s entries from entries.front().index on. False if they do not attach.
bool attach(PersistentState& state, std::vector<LogEntry> entries) {
    if (entries.empty()) {
        return true;
    }
    const Index base = state.snapshot ? state.snapshot->meta.last_index : 0;
    const Index first = entries.front().index;
    if (first <= base || first > base + state.entries.size() + 1) {
        return false;
    }
    for (std::size_t i = 1; i < entries.size(); ++i) {
        if (entries[i].index != first + i) {
            return false;
        }
    }
    state.entries.resize(static_cast<std::size_t>(first - base - 1));
    for (LogEntry& e : entries) {
        state.entries.push_back(std::move(e));
    }
    return true;
}

/// Applies one decoded record body to `state`. False if it is malformed or inconsistent.
bool apply_record(std::span<const std::byte> body, PersistentState& state) {
    detail::ByteReader r(body);
    const auto type = static_cast<RecordType>(r.u8());
    if (type == RecordType::batch) {
        const std::uint8_t flags = r.u8();
        if ((flags & ~(kHasHardState | kHasSnapshot)) != 0) {
            return false;
        }
        if ((flags & kHasHardState) != 0) {
            state.hard_state.term = r.u64();
            state.hard_state.voted_for = r.u64();
            state.hard_state.commit = r.u64();
        }
        if ((flags & kHasSnapshot) != 0) {
            Snapshot snapshot;
            if (!r.snapshot(snapshot)) {
                return false;
            }
            state.snapshot = std::move(snapshot);
            state.entries.clear();
        }
        const std::uint32_t count = r.u32();
        if (!r.ok() || count > r.remaining()) {
            return false;
        }
        std::vector<LogEntry> entries(count);
        for (LogEntry& e : entries) {
            if (!r.entry(e)) {
                return false;
            }
        }
        if (!attach(state, std::move(entries))) {
            return false;
        }
    } else if (type == RecordType::snapshot_compact) {
        Snapshot snapshot;
        if (!r.snapshot(snapshot)) {
            return false;
        }
        const Index index = snapshot.meta.last_index;
        std::erase_if(state.entries, [&](const LogEntry& e) { return e.index <= index; });
        state.snapshot = std::move(snapshot);
    } else {
        return false;
    }
    return r.ok() && r.at_end();
}

std::error_code read_exact(storage::LogStorage& file, std::uint64_t offset, std::span<std::byte> out) {
    std::size_t read = 0;
    if (std::error_code ec = file.read_at(offset, out, read)) {
        return ec;
    }
    return read == out.size() ? std::error_code{} : make_error_code(storage::StorageErrc::short_read);
}

}  // namespace

RaftWal::~RaftWal() = default;

std::error_code RaftWal::open(storage::lsm::FileSystem& fs, const RaftWalOptions& options,
                              std::unique_ptr<RaftWal>& out, PersistentState& recovered) {
    std::vector<std::string> names;
    if (std::error_code ec = fs.list(names)) {
        return ec;
    }
    std::vector<std::uint64_t> generations;
    for (const std::string& name : names) {
        std::uint64_t generation = 0;
        if (name.ends_with(".wal.tmp")) {
            static_cast<void>(fs.remove(name));  // an unfinished rewrite
        } else if (parse_generation(name, generation)) {
            generations.push_back(generation);
        }
    }
    std::sort(generations.begin(), generations.end());

    std::unique_ptr<RaftWal> wal(new RaftWal(fs, options));
    if (generations.empty()) {
        if (std::error_code ec = wal->create_generation(1, {})) {
            return ec;
        }
        recovered = PersistentState{};
        out = std::move(wal);
        return {};
    }
    const std::uint64_t generation = generations.back();
    if (std::error_code ec = fs.open(file_name(generation), false, wal->file_)) {
        return ec;
    }
    std::uint64_t size = 0;
    if (std::error_code ec = wal->file_->size(size)) {
        return ec;
    }
    std::array<std::byte, kHeaderSize> head{};
    if (size < kHeaderSize || read_exact(*wal->file_, 0, head) ||
        !std::equal(head.begin(), head.end(), header(generation).begin())) {
        return ControlErrc::invalid_state;  // never fall back silently: that could lose votes
    }
    for (const std::uint64_t older : generations) {
        if (older != generation) {
            static_cast<void>(fs.remove(file_name(older)));  // superseded by a finished rewrite
        }
    }

    // Replay up to the first torn or corrupt record.
    std::uint64_t offset = kHeaderSize;
    PersistentState state;
    std::vector<std::byte> body;
    while (size - offset >= kRecordHeader) {
        std::array<std::byte, kRecordHeader> frame{};
        if (std::error_code ec = read_exact(*wal->file_, offset, frame)) {
            return ec;
        }
        detail::ByteReader r(frame);
        const std::uint32_t length = r.u32();
        const std::uint32_t crc = r.u32();
        if (length == 0 || length > kMaxRecord || length > size - offset - kRecordHeader) {
            break;
        }
        body.resize(length);
        if (std::error_code ec = read_exact(*wal->file_, offset + kRecordHeader, body)) {
            return ec;
        }
        PersistentState next = state;
        if (wire::crc32c(body) != crc || !apply_record(body, next)) {
            break;
        }
        state = std::move(next);
        offset += kRecordHeader + length;
    }
    if (offset < size) {
        if (std::error_code ec = wal->file_->truncate(offset)) {
            return ec;
        }
        if (std::error_code ec = wal->file_->sync()) {
            return ec;
        }
        wal->stats_.truncated_tail = size - offset;
    }
    wal->offset_ = offset;
    wal->state_ = state;
    wal->stats_.generation = generation;
    wal->stats_.file_bytes = offset;
    recovered = std::move(state);
    out = std::move(wal);
    return {};
}

std::error_code RaftWal::create_generation(std::uint64_t generation, const std::vector<std::byte>& records) {
    const std::string final_name = file_name(generation);
    const std::string temp_name = final_name + ".tmp";
    {
        std::shared_ptr<storage::LogStorage> temp;
        if (std::error_code ec = fs_.open(temp_name, true, temp)) {
            return ec;
        }
        std::vector<std::byte> bytes = header(generation);
        bytes.insert(bytes.end(), records.begin(), records.end());
        if (std::error_code ec = temp->truncate(0)) {
            return ec;
        }
        if (std::error_code ec = temp->write_at(0, bytes)) {
            return ec;
        }
        if (std::error_code ec = temp->sync()) {
            return ec;
        }
        ++stats_.syncs;
        offset_ = bytes.size();
    }  // closed before the rename
    if (std::error_code ec = chaos::fail_point("raft.wal.rewrite.before_rename")) {
        return ec;
    }
    if (std::error_code ec = fs_.rename(temp_name, final_name)) {
        return ec;
    }
    const std::uint64_t old = stats_.generation;
    file_.reset();
    if (std::error_code ec = fs_.open(final_name, false, file_)) {
        return ec;
    }
    if (old != 0) {
        static_cast<void>(fs_.remove(file_name(old)));
    }
    stats_.generation = generation;
    stats_.file_bytes = offset_;
    return {};
}

std::error_code RaftWal::append(const std::vector<std::byte>& records) {
    if (failure_) {
        return failure_;
    }
    if (records.empty()) {
        return {};
    }
    if (std::error_code ec = chaos::fail_point("raft.wal.before_write")) {
        failure_ = ec;
        return ec;
    }
    if (std::error_code ec = file_->write_at(offset_, records)) {
        failure_ = ec;
        return ec;
    }
    if (std::error_code ec = chaos::fail_point("raft.wal.before_sync")) {
        failure_ = ec;
        return ec;
    }
    if (std::error_code ec = file_->sync()) {
        failure_ = ec;
        return ec;
    }
    if (std::error_code ec = chaos::fail_point("raft.wal.after_sync")) {
        failure_ = ec;
        return ec;
    }
    offset_ += records.size();
    ++stats_.syncs;
    stats_.file_bytes = offset_;
    return {};
}

std::error_code RaftWal::save(const Ready& ready) {
    if (!ready.hard_state && !ready.snapshot && ready.entries.empty()) {
        return failure_;
    }
    PersistentState next = state_;
    if (ready.hard_state) {
        next.hard_state = *ready.hard_state;
    }
    if (ready.snapshot) {
        next.snapshot = *ready.snapshot;
        next.entries.clear();
    }
    if (!attach(next, ready.entries)) {
        return ControlErrc::invalid_argument;
    }
    std::vector<std::byte> records;
    batch_record(records, ready.hard_state, ready.snapshot, ready.entries);
    ++stats_.records;
    if (std::error_code ec = append(records)) {
        return ec;
    }
    state_ = std::move(next);
    return maybe_rewrite();
}

std::error_code RaftWal::save_snapshot(const Snapshot& snapshot) {
    std::vector<std::byte> records;
    compact_record(records, snapshot);
    ++stats_.records;
    if (std::error_code ec = append(records)) {
        return ec;
    }
    std::erase_if(state_.entries, [&](const LogEntry& e) { return e.index <= snapshot.meta.last_index; });
    state_.snapshot = snapshot;
    return maybe_rewrite();
}

std::error_code RaftWal::maybe_rewrite() {
    if (offset_ < options_.rewrite_bytes) {
        return {};
    }
    std::vector<std::byte> records;
    batch_record(records, state_.hard_state, state_.snapshot, state_.entries);
    if (records.size() * 2 > offset_) {
        return {};  // mostly live data: rewriting would not shrink it much
    }
    if (std::error_code ec = create_generation(stats_.generation + 1, records)) {
        failure_ = ec;
        return ec;
    }
    ++stats_.rewrites;
    return {};
}

}  // namespace blackbox::control
