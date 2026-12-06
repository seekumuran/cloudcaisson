#pragma once

// The byte encoding of Raft messages carried as CloudCaisson-RPC stream messages.
//
//   u8  version (1)        u8  type
//   u64 from, to, term
//   u64 last_log_index, last_log_term       u8 vote_granted
//   u64 prev_log_index, prev_log_term, leader_commit
//   u8  success   u64 match_index, rejected_index, conflict_index, conflict_term
//   u32 entry count, entries { u64 term, u64 index, u8 type, u32 length, data }
//   u8  has_snapshot [ u64 last_index, u64 last_term, members, u32 length, data ]
//
// All integers little-endian. CloudCaisson-RPC frames already carry a CRC-32C, so the codec
// only validates structure: every length is bounded by the bytes present, enum values are
// known, and nothing trails the message.

#include "blackbox/control/raft.hpp"

#include <cstddef>
#include <span>
#include <system_error>
#include <vector>

namespace blackbox::control {

inline constexpr std::uint8_t kRaftWireVersion = 1;

[[nodiscard]] std::vector<std::byte> encode_message(const Message& message);
/// invalid_argument for anything malformed or of another version.
std::error_code decode_message(std::span<const std::byte> bytes, Message& out);

}  // namespace blackbox::control
