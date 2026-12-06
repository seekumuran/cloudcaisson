#pragma once

// Internal: the Thrift Compact Protocol, as used by Parquet for page headers and the footer.
//
// Encoding summary (thrift/doc/specs/thrift-compact-protocol.md):
//   * Integers are zigzag-encoded ULEB128 varints (i16, i32, i64). Bytes are raw.
//   * Binary/string: varint length, then the bytes.
//   * Field header: if 0 < id - last_id <= 15, one byte (delta << 4) | type; otherwise the type
//     byte followed by the zigzag varint field id. Booleans fold their value into the type
//     (1 = true, 2 = false). A struct ends with a STOP byte (0).
//   * List: if size < 15, one byte (size << 4) | element type; otherwise 0xF0 | element type
//     followed by a varint size. Struct elements carry no field header.
//   * Nested structs restart field-id deltas at 0 and restore the outer last id on exit.
//
// The reader is bounds-checked and depth-limited: any malformed input makes ok() false and
// every later read return zero values, so callers check ok() once per structure.

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace blackbox::storage::parquet::detail {

enum class CType : std::uint8_t {
    stop = 0,
    bool_true = 1,
    bool_false = 2,
    byte = 3,
    i16 = 4,
    i32 = 5,
    i64 = 6,
    dbl = 7,
    binary = 8,
    list = 9,
    set = 10,
    map = 11,
    structure = 12,
};

class CompactWriter {
public:
    explicit CompactWriter(std::vector<std::byte>& out) noexcept : out_(out) {}

    void begin_struct();
    void end_struct();

    void field_i32(std::int16_t id, std::int32_t value);
    void field_i64(std::int16_t id, std::int64_t value);
    void field_bool(std::int16_t id, bool value);
    void field_binary(std::int16_t id, std::span<const std::byte> value);
    void field_string(std::int16_t id, std::string_view value);
    /// Field header for a struct, then begin_struct(); close it with end_struct().
    void field_struct(std::int16_t id);
    /// Field header and list header; then write `size` elements with the list_* calls.
    void field_list(std::int16_t id, CType element, std::size_t size);

    void list_i32(std::int32_t value);
    void list_string(std::string_view value);
    /// Starts a struct element of a list; close it with end_struct().
    void list_struct() { begin_struct(); }

private:
    void field_header(std::int16_t id, CType type);
    void varint(std::uint64_t value);
    void zigzag(std::int64_t value);

    std::vector<std::byte>& out_;
    std::vector<std::int16_t> stack_;
    std::int16_t last_id_{0};
};

class CompactReader {
public:
    static constexpr int kMaxDepth = 64;

    explicit CompactReader(std::span<const std::byte> in) noexcept : in_(in) {}

    /// Enters a struct (the top-level one or a field/element whose type is structure).
    void begin_struct();
    /// Leaves the struct entered last. Call after next_field() returned false.
    void end_struct();
    /// Reads the next field header of the current struct. Returns false at STOP or on error.
    bool next_field(CType& type, std::int16_t& id);
    /// The value of a boolean field just returned by next_field().
    [[nodiscard]] bool field_bool() const noexcept { return bool_value_; }

    std::int32_t read_i32();
    std::int64_t read_i64();
    std::string read_string();
    std::vector<std::byte> read_binary();
    /// Reads a list header. `size` is bounded by the bytes left.
    void read_list(CType& element, std::size_t& size);
    /// Skips a value of `type` (whole structs and lists included).
    void skip(CType type);

    [[nodiscard]] bool ok() const noexcept { return ok_; }
    void fail() noexcept { ok_ = false; }
    /// Bytes consumed so far.
    [[nodiscard]] std::size_t position() const noexcept { return pos_; }

private:
    std::uint64_t varint();
    std::int64_t zigzag();
    std::uint8_t byte();
    void skip_depth(CType type, int depth);

    std::span<const std::byte> in_;
    std::size_t pos_{0};
    bool ok_{true};
    bool bool_value_{false};
    std::vector<std::int16_t> stack_;
    std::int16_t last_id_{0};
};

}  // namespace blackbox::storage::parquet::detail
