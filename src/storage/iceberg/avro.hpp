#pragma once

// Internal: Apache Avro binary encoding and Object Container Files (Avro spec 1.11), as Iceberg
// manifests and manifest lists use them.
//
// Binary encoding: int/long are zigzag varints; bytes/string are a long length + bytes;
// boolean is one byte; a union is the long branch index + the value; an array is blocks of
// (long count, items…), ended by a 0 count (a negative count is followed by the block's byte
// size). Records are their fields in schema order.
//
// Object container file:
//   "Obj" 0x01 | metadata map<bytes> (avro.schema, avro.codec, user keys) | 16-byte sync marker
//   then blocks of: long object count, long byte size, data, sync marker.
// Only the "null" codec is written or read.

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace blackbox::storage::iceberg::detail {

class AvroEncoder {
public:
    explicit AvroEncoder(std::vector<std::byte>& out) noexcept : out_(out) {}
    void write_long(std::int64_t value);
    void write_int(std::int32_t value) { write_long(value); }
    void write_bool(bool value) { out_.push_back(value ? std::byte{1} : std::byte{0}); }
    void write_bytes(std::span<const std::byte> value);
    void write_string(std::string_view value);
    void write_union(std::int64_t branch) { write_long(branch); }

private:
    std::vector<std::byte>& out_;
};

class AvroDecoder {
public:
    explicit AvroDecoder(std::span<const std::byte> in) noexcept : in_(in) {}
    std::int64_t read_long();
    std::int32_t read_int();
    bool read_bool();
    std::vector<std::byte> read_bytes();
    std::string read_string();
    /// Reads a union branch index; fails unless it is < `branches`.
    std::int64_t read_union(std::int64_t branches);
    /// Reads an array/map block header: the item count, 0 at the end. Handles negative counts.
    std::int64_t read_block();

    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] bool at_end() const noexcept { return pos_ == in_.size(); }
    /// Bytes consumed so far.
    [[nodiscard]] std::size_t position() const noexcept { return pos_; }
    void fail() noexcept { ok_ = false; }

private:
    std::span<const std::byte> in_;
    std::size_t pos_{0};
    bool ok_{true};
};

struct AvroFile {
    std::string schema;
    std::vector<std::pair<std::string, std::string>> metadata;  // user keys (avro.* excluded)
    std::vector<std::byte> data;  // every block's datum bytes, concatenated
    std::int64_t count{0};

    [[nodiscard]] const std::string* value(std::string_view key) const noexcept;
};

/// Writes an object container file holding `count` data already encoded in `data`.
void write_avro_file(std::string_view schema, const std::vector<std::pair<std::string, std::string>>& metadata,
                     std::span<const std::byte> data, std::int64_t count, std::vector<std::byte>& out);

/// Parses a container file. False on bad magic, metadata, codec, block layout or sync marker.
bool read_avro_file(std::span<const std::byte> file, AvroFile& out);

}  // namespace blackbox::storage::iceberg::detail
