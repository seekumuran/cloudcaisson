#include "blackbox/saga/saga_log.hpp"

#include "blackbox/chaos/fail_point.hpp"

#include "record_file.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <utility>

namespace blackbox::saga {

namespace {

constexpr detail::Magic kMagic = {std::byte{'B'}, std::byte{'B'}, std::byte{'X'}, std::byte{'S'},
                                  std::byte{'A'}, std::byte{'G'}, std::byte{'A'}, std::byte{'1'}};

enum class RecordType : std::uint8_t {
    events = 1,
    checkpoint = 2,
};

std::string file_name(std::uint64_t generation) {
    std::array<char, 40> buffer{};
    const int n = std::snprintf(buffer.data(), buffer.size(), "saga-%020llu.log",
                                static_cast<unsigned long long>(generation));
    return std::string(buffer.data(), static_cast<std::size_t>(n));
}

bool parse_generation(const std::string& name, std::uint64_t& out) {
    if (name.size() != 29 || !name.starts_with("saga-") || !name.ends_with(".log")) {
        return false;
    }
    const char* first = name.data() + 5;
    const char* last = first + 20;
    const auto [ptr, ec] = std::from_chars(first, last, out);
    return ec == std::errc{} && ptr == last;
}

std::vector<std::byte> checkpoint_record(const SagaMap& sagas, const SagaHistories* histories) {
    std::vector<std::byte> body;
    detail::ByteWriter w(body);
    w.u8(static_cast<std::uint8_t>(RecordType::checkpoint));
    w.u32(static_cast<std::uint32_t>(sagas.size()));
    for (const auto& [id, saga] : sagas) {
        encode_instance(saga, body);
    }
    std::uint32_t kept = 0;
    if (histories != nullptr) {
        for (const auto& [id, events] : *histories) {
            if (sagas.contains(id)) {
                ++kept;
            }
        }
    }
    w.u32(kept);
    if (histories != nullptr) {
        for (const auto& [id, events] : *histories) {
            if (!sagas.contains(id)) {
                continue;  // a forgotten saga's history goes with it
            }
            w.str(id);
            w.u32(static_cast<std::uint32_t>(events.size()));
            for (const SagaEvent& e : events) {
                encode_event(e, body);
            }
        }
    }
    std::vector<std::byte> out;
    detail::frame_record(out, body);
    return out;
}

/// Applies one record body to `state` (and `histories`), all or nothing. False if malformed
/// or inconsistent.
bool apply_record(std::span<const std::byte> body, SagaMap& state, SagaHistories* histories, std::uint64_t& events) {
    detail::ByteReader r(body);
    const std::uint8_t type = r.u8();
    const std::uint32_t count = r.u32();
    if (!r.ok()) {
        return false;
    }
    std::span<const std::byte> rest = body.subspan(r.position());
    if (type == static_cast<std::uint8_t>(RecordType::checkpoint)) {
        SagaMap next;
        for (std::uint32_t i = 0; i < count; ++i) {
            SagaInstance saga;
            if (!decode_instance(rest, saga)) {
                return false;
            }
            std::string id = saga.id;
            if (!next.emplace(std::move(id), std::move(saga)).second) {
                return false;
            }
        }
        detail::ByteReader hr(rest);
        const std::uint32_t history_count = hr.u32();
        if (!hr.ok()) {
            return false;
        }
        rest = rest.subspan(hr.position());
        SagaHistories next_histories;
        for (std::uint32_t i = 0; i < history_count; ++i) {
            detail::ByteReader ir(rest);
            std::string id;
            if (!ir.str(id)) {
                return false;
            }
            const std::uint32_t n = ir.u32();
            if (!ir.ok() || !next.contains(id) || n > ir.remaining()) {
                return false;
            }
            rest = rest.subspan(ir.position());
            std::vector<SagaEvent> list(n);
            for (SagaEvent& e : list) {
                if (!decode_event(rest, e)) {
                    return false;
                }
            }
            if (!next_histories.emplace(std::move(id), std::move(list)).second) {
                return false;
            }
        }
        if (!rest.empty()) {
            return false;
        }
        state = std::move(next);
        if (histories != nullptr) {
            *histories = std::move(next_histories);
        }
        return true;
    }
    if (type != static_cast<std::uint8_t>(RecordType::events) || count == 0) {
        return false;
    }
    std::vector<SagaEvent> batch;
    for (std::uint32_t i = 0; i < count; ++i) {
        SagaEvent e;
        if (!decode_event(rest, e)) {
            return false;
        }
        batch.push_back(std::move(e));
    }
    if (!rest.empty()) {
        return false;
    }
    // Apply to copies of the touched sagas, then commit them together.
    SagaMap touched;
    for (const SagaEvent& e : batch) {
        auto it = touched.find(e.saga_id);
        if (it == touched.end()) {
            const auto existing = state.find(e.saga_id);
            if (e.type == EventType::saga_started && existing != state.end()) {
                return false;
            }
            it = touched.emplace(e.saga_id, existing == state.end() ? SagaInstance{} : existing->second).first;
        }
        if (apply_event(it->second, e)) {
            return false;
        }
    }
    for (auto& [id, saga] : touched) {
        state.insert_or_assign(id, std::move(saga));
    }
    if (histories != nullptr) {
        for (SagaEvent& e : batch) {
            std::vector<SagaEvent>& list = (*histories)[e.saga_id];
            list.push_back(std::move(e));
        }
    }
    events += count;
    return true;
}

}  // namespace

SagaLog::~SagaLog() = default;

std::error_code SagaLog::open(storage::lsm::FileSystem& fs, const SagaLogOptions& options, std::unique_ptr<SagaLog>& out,
                              SagaMap& recovered, SagaHistories* histories) {
    std::vector<std::string> names;
    if (std::error_code ec = fs.list(names)) {
        return ec;
    }
    std::vector<std::uint64_t> generations;
    for (const std::string& name : names) {
        std::uint64_t generation = 0;
        if (name.starts_with("saga-") && name.ends_with(".log.tmp")) {
            static_cast<void>(fs.remove(name));  // an unfinished checkpoint
        } else if (parse_generation(name, generation)) {
            generations.push_back(generation);
        }
    }
    std::sort(generations.begin(), generations.end());

    std::unique_ptr<SagaLog> log(new SagaLog(fs, options));
    if (generations.empty()) {
        if (std::error_code ec = log->create_generation(1, checkpoint_record({}, nullptr))) {
            return ec;
        }
        recovered.clear();
        if (histories != nullptr) {
            histories->clear();
        }
        out = std::move(log);
        return {};
    }
    const std::uint64_t generation = generations.back();
    if (std::error_code ec = fs.open(file_name(generation), false, log->file_)) {
        return ec;
    }
    std::uint64_t size = 0;
    if (std::error_code ec = log->file_->size(size)) {
        return ec;
    }
    if (!detail::header_matches(*log->file_, size, detail::file_header(kMagic, generation))) {
        return SagaErrc::log_corrupt;  // never fall back to an empty log: that would forget sagas
    }
    for (const std::uint64_t older : generations) {
        if (older != generation) {
            static_cast<void>(fs.remove(file_name(older)));  // superseded by a finished checkpoint
        }
    }

    SagaMap state;
    SagaHistories recovered_histories;
    SagaHistories* const history_sink = histories != nullptr ? &recovered_histories : nullptr;
    std::uint64_t events = 0;
    std::uint64_t end = 0;
    std::uint64_t base = 0;
    detail::ScanResult result{};
    const auto apply = [&](std::span<const std::byte> body) {
        if (base == 0) {
            base = detail::kFileHeaderSize + detail::kRecordHeaderSize + body.size();  // the checkpoint
        }
        return apply_record(body, state, history_sink, events);
    };
    if (std::error_code ec = detail::scan_records(*log->file_, size, apply, end, result)) {
        return ec;
    }
    if (result == detail::ScanResult::rejected) {
        return SagaErrc::log_corrupt;  // checksummed, so written whole: not a torn write
    }
    if (end < size) {
        if (std::error_code ec = detail::truncate_tail(*log->file_, end)) {
            return ec;
        }
        log->stats_.truncated_tail = size - end;
    }
    log->offset_ = end;
    log->base_ = base == 0 ? end : base;
    log->stats_.generation = generation;
    log->stats_.file_bytes = end;
    log->stats_.replayed_events = events;
    recovered = std::move(state);
    if (histories != nullptr) {
        *histories = std::move(recovered_histories);
    }
    out = std::move(log);
    return {};
}

std::error_code SagaLog::create_generation(std::uint64_t generation, const std::vector<std::byte>& records) {
    const std::string final_name = file_name(generation);
    const std::string temp_name = final_name + ".tmp";
    std::uint64_t written = 0;
    {
        std::shared_ptr<storage::LogStorage> temp;
        if (std::error_code ec = fs_.open(temp_name, true, temp)) {
            return ec;
        }
        std::vector<std::byte> bytes = detail::file_header(kMagic, generation);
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
        written = bytes.size();
    }  // closed before the rename
    if (std::error_code ec = chaos::fail_point("saga.log.checkpoint.before_rename")) {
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
    offset_ = written;
    base_ = written;
    stats_.generation = generation;
    stats_.file_bytes = offset_;
    return {};
}

std::error_code SagaLog::append(std::span<const SagaEvent> events) {
    if (failure_) {
        return failure_;
    }
    if (events.empty()) {
        return {};
    }
    std::vector<std::byte> body;
    detail::ByteWriter w(body);
    w.u8(static_cast<std::uint8_t>(RecordType::events));
    w.u32(static_cast<std::uint32_t>(events.size()));
    for (const SagaEvent& e : events) {
        encode_event(e, body);
    }
    if (body.size() > detail::kMaxRecordBody) {
        return SagaErrc::invalid_argument;
    }
    std::vector<std::byte> record;
    detail::frame_record(record, body);
    if (std::error_code ec = chaos::fail_point("saga.log.before_write")) {
        failure_ = ec;
        return ec;
    }
    if (std::error_code ec = file_->write_at(offset_, record)) {
        failure_ = ec;
        return ec;
    }
    if (std::error_code ec = chaos::fail_point("saga.log.before_sync")) {
        failure_ = ec;
        return ec;
    }
    if (std::error_code ec = file_->sync()) {
        failure_ = ec;
        return ec;
    }
    if (std::error_code ec = chaos::fail_point("saga.log.after_sync")) {
        failure_ = ec;
        return ec;
    }
    offset_ += record.size();
    ++stats_.syncs;
    ++stats_.records;
    stats_.events += events.size();
    stats_.file_bytes = offset_;
    return {};
}

std::error_code SagaLog::checkpoint(const SagaMap& sagas, const SagaHistories* histories) {
    if (failure_) {
        return failure_;
    }
    const std::vector<std::byte> record = checkpoint_record(sagas, histories);
    if (record.size() > detail::kMaxRecordBody + detail::kRecordHeaderSize) {
        return SagaErrc::invalid_argument;
    }
    if (std::error_code ec = create_generation(stats_.generation + 1, record)) {
        failure_ = ec;
        return ec;
    }
    ++stats_.checkpoints;
    return {};
}

}  // namespace blackbox::saga
