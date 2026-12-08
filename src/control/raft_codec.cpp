#include "blackbox/control/raft_codec.hpp"

#include "codec.hpp"

#include <utility>

namespace blackbox::control {

std::vector<std::byte> encode_message(const Message& m) {
    std::vector<std::byte> out;
    detail::ByteWriter w(out);
    w.u8(kRaftWireVersion);
    w.u8(static_cast<std::uint8_t>(m.type));
    w.u64(m.from);
    w.u64(m.to);
    w.u64(m.term);
    w.u64(m.last_log_index);
    w.u64(m.last_log_term);
    w.u8(m.vote_granted ? 1 : 0);
    w.u64(m.prev_log_index);
    w.u64(m.prev_log_term);
    w.u64(m.leader_commit);
    w.u8(m.success ? 1 : 0);
    w.u64(m.match_index);
    w.u64(m.rejected_index);
    w.u64(m.conflict_index);
    w.u64(m.conflict_term);
    w.u32(static_cast<std::uint32_t>(m.entries.size()));
    for (const LogEntry& e : m.entries) {
        w.entry(e);
    }
    w.u8(m.snapshot ? 1 : 0);
    if (m.snapshot) {
        w.snapshot(*m.snapshot);
    }
    return out;
}

std::error_code decode_message(std::span<const std::byte> bytes, Message& out) {
    detail::ByteReader r(bytes);
    Message m;
    if (r.u8() != kRaftWireVersion) {
        return ControlErrc::invalid_argument;
    }
    const std::uint8_t type = r.u8();
    if (type > static_cast<std::uint8_t>(MessageType::install_snapshot_response)) {
        return ControlErrc::invalid_argument;
    }
    m.type = static_cast<MessageType>(type);
    m.from = r.u64();
    m.to = r.u64();
    m.term = r.u64();
    m.last_log_index = r.u64();
    m.last_log_term = r.u64();
    const std::uint8_t granted = r.u8();
    m.prev_log_index = r.u64();
    m.prev_log_term = r.u64();
    m.leader_commit = r.u64();
    const std::uint8_t success = r.u8();
    m.match_index = r.u64();
    m.rejected_index = r.u64();
    m.conflict_index = r.u64();
    m.conflict_term = r.u64();
    if (granted > 1 || success > 1) {
        return ControlErrc::invalid_argument;
    }
    m.vote_granted = granted == 1;
    m.success = success == 1;
    const std::uint32_t count = r.u32();
    if (!r.ok() || count > r.remaining()) {
        return ControlErrc::invalid_argument;
    }
    m.entries.resize(count);
    for (LogEntry& e : m.entries) {
        if (!r.entry(e)) {
            return ControlErrc::invalid_argument;
        }
    }
    const std::uint8_t has_snapshot = r.u8();
    if (has_snapshot > 1) {
        return ControlErrc::invalid_argument;
    }
    if (has_snapshot == 1) {
        Snapshot snapshot;
        if (!r.snapshot(snapshot)) {
            return ControlErrc::invalid_argument;
        }
        m.snapshot = std::move(snapshot);
    }
    if (!r.ok() || !r.at_end()) {
        return ControlErrc::invalid_argument;
    }
    out = std::move(m);
    return {};
}

}  // namespace blackbox::control
