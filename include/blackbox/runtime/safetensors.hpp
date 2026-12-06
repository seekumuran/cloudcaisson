#pragma once

// bb-runtime safetensors: a zero-copy parser and tensor descriptors over memory-mapped weights.
//
// File layout (all integers little-endian):
//
//   [ N : u64 ][ header : N bytes of UTF-8 JSON ][ data section : the rest of the file ]
//
// The header is one JSON object. Each key is a tensor name mapping to
//
//   {"dtype": "F32", "shape": [d0, d1, ...], "data_offsets": [begin, end]}
//
// where [begin, end) is a byte range *relative to the start of the data section*. The optional
// key "__metadata__" maps to a flat object of string -> string (or null). Writers may pad the
// header with trailing spaces so the data section starts aligned.
//
// Zero-copy: SafetensorsView never copies weights or names. Each TensorDescriptor's `bytes` is a
// span straight into the caller's buffer (for SafetensorsFile, the read-only file mapping), and
// tensor names / metadata strings are string_views into the header bytes. Only a JSON string
// that contains escape sequences is decoded, once, into a small arena the view owns. Parsing a
// multi-gigabyte checkpoint therefore touches the 8-byte prefix and the header pages, nothing
// else; weight pages are faulted in by the OS when a tensor is actually read.
//
// Validation is strict and complete, so a descriptor that parses can be dereferenced safely:
//   * the length prefix must fit in the file and under ParseOptions::max_header_bytes;
//   * the header must be valid UTF-8 (no overlongs, surrogates or code points > U+10FFFF), start
//     with '{', be well-formed JSON with nothing but whitespace after the object, and contain no
//     duplicate tensor names, duplicate fields, unknown fields or missing fields;
//   * dtype must be a known spelling; shape entries and offsets must be non-negative integers
//     without sign, fraction, exponent or leading zeros, that fit in u64;
//   * element count x dtype width must not overflow, must be a whole number of bytes, and must
//     equal end - begin exactly;
//   * every range must lie inside the data section, and (by default, as the format requires)
//     the ranges must tile the data section exactly: sorted by offset they start at 0, each
//     begins where the previous ended, and the last ends at the end of the file — no overlap,
//     no hole, no trailing bytes. ParseOptions::require_contiguous = false relaxes this to "no
//     two non-empty tensors overlap" for files written by tools that pad between tensors.
//
// Every failure throws SafetensorsError carrying a SafetensorsErrc and the absolute file offset
// at which the problem was detected.

#include "blackbox/runtime/dtype.hpp"
#include "blackbox/runtime/mapped_file.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace blackbox::runtime {

enum class SafetensorsErrc {
    truncated = 1,        ///< Shorter than the 8-byte prefix, or the header runs past the end.
    header_too_large,     ///< N exceeds ParseOptions::max_header_bytes.
    header_not_utf8,
    header_malformed,     ///< JSON syntax error, or the header does not start with '{'.
    duplicate_key,        ///< A tensor name, metadata key or tensor field appears twice.
    unknown_field,        ///< A tensor object has a field other than dtype/shape/data_offsets.
    missing_field,
    invalid_dtype,
    invalid_shape,        ///< Not an array of u64, or the element count overflows.
    invalid_offsets,      ///< Not [begin, end] of u64, end < begin, or past the data section.
    size_mismatch,        ///< end - begin != element count x dtype width.
    partial_byte,         ///< A sub-byte tensor whose bit count is not a multiple of 8.
    overlapping_tensors,
    data_gap,             ///< A hole between tensors, or the first does not start at 0.
    trailing_bytes,       ///< Data past the last tensor.
    invalid_metadata,     ///< __metadata__ is not an object of string values (or null).
    tensor_not_found,
    dtype_mismatch,       ///< A typed accessor's T does not match the tensor's dtype.
    misaligned,           ///< A typed span was requested over an insufficiently aligned address.
    unsupported_host,     ///< Typed spans need a little-endian host.
    index_out_of_range,
    invalid_argument,     ///< Writer-side: bad tensor name, data length, duplicate, ...
};

[[nodiscard]] const std::error_category& safetensors_category() noexcept;
[[nodiscard]] std::error_code make_error_code(SafetensorsErrc errc) noexcept;

/// Thrown by every parsing and access failure. offset() is the absolute file offset (prefix
/// included) where the problem was detected, or nullopt when it is not tied to a position.
class SafetensorsError : public std::system_error {
public:
    SafetensorsError(SafetensorsErrc errc, const std::string& what,
                     std::optional<std::uint64_t> offset = std::nullopt);

    [[nodiscard]] SafetensorsErrc errc() const noexcept { return errc_; }
    [[nodiscard]] std::optional<std::uint64_t> offset() const noexcept { return offset_; }

private:
    SafetensorsErrc errc_;
    std::optional<std::uint64_t> offset_;
};

struct ParseOptions {
    /// Upper bound on N. The reference implementation's limit (100 MB) by default; a header that
    /// claims more is rejected before a single header byte is read.
    std::uint64_t max_header_bytes = 100'000'000;
    /// Require the tensors to tile the data section exactly (the format's rule).
    bool require_contiguous = true;
};

/// One tensor: its metadata and a zero-copy view of its bytes.
struct TensorDescriptor {
    std::string_view name;
    DType dtype = DType::U8;
    std::vector<std::uint64_t> shape;   ///< Empty for a scalar.
    std::uint64_t data_begin = 0;       ///< Relative to the data section (as in the header).
    std::uint64_t data_end = 0;
    std::uint64_t file_offset = 0;      ///< Absolute: 8 + N + data_begin.
    std::span<const std::byte> bytes;   ///< Exactly data_end - data_begin bytes.

    [[nodiscard]] std::size_t rank() const noexcept { return shape.size(); }
    [[nodiscard]] bool is_scalar() const noexcept { return shape.empty(); }
    /// Product of the dimensions (1 for a scalar). Validated not to overflow at parse time.
    [[nodiscard]] std::uint64_t numel() const noexcept;
    [[nodiscard]] std::uint64_t nbytes() const noexcept { return data_end - data_begin; }
    /// Row-major (C-order) strides in elements; strides()[rank-1] == 1.
    [[nodiscard]] std::vector<std::uint64_t> strides() const;

    /// Row-major linear index of a multi-index. Throws index_out_of_range when the index has the
    /// wrong rank or any coordinate is past its dimension.
    [[nodiscard]] std::uint64_t flat_index(std::span<const std::uint64_t> index) const;
    [[nodiscard]] std::uint64_t flat_index(std::initializer_list<std::uint64_t> index) const {
        return flat_index(std::span<const std::uint64_t>(index.begin(), index.size()));
    }

    /// Zero-copy bytes of `count` consecutive outer (dim-0) slices starting at `first` — e.g.
    /// rows of an embedding table. Throws index_out_of_range for a scalar or a range past
    /// shape[0], and partial_byte when a slice boundary falls inside a byte (sub-byte dtypes).
    [[nodiscard]] std::span<const std::byte> outer_slice(std::uint64_t first, std::uint64_t count) const;

    /// The whole tensor as a span of T, aliasing the mapped bytes — no copy. Requires
    /// dtype_of_v<T> == dtype, a little-endian host, and bytes aligned for T (always true for
    /// files written by serialize_safetensors; a third-party file may not guarantee it).
    template <typename T>
    [[nodiscard]] std::span<const T> as() const {
        static_assert(!std::is_same_v<T, bool>, "BOOL bytes are not guaranteed to be 0/1; use at<bool>()");
        check_typed(dtype_of_v<T>, alignof(T));
        if (bytes.empty()) {
            return {};
        }
        return {static_cast<const T*>(static_cast<const void*>(bytes.data())), static_cast<std::size_t>(numel())};
    }

    /// Like as<T>() but returns nullopt instead of throwing.
    template <typename T>
    [[nodiscard]] std::optional<std::span<const T>> try_as() const noexcept {
        static_assert(!std::is_same_v<T, bool>, "BOOL bytes are not guaranteed to be 0/1; use at<bool>()");
        if (typed_problem(dtype_of_v<T>, alignof(T)).has_value()) {
            return std::nullopt;
        }
        if (bytes.empty()) {
            return std::span<const T>{};
        }
        return std::span<const T>{static_cast<const T*>(static_cast<const void*>(bytes.data())),
                                  static_cast<std::size_t>(numel())};
    }

    /// One element, decoded from little-endian with no alignment requirement and on any host.
    template <typename T>
    [[nodiscard]] T at(std::span<const std::uint64_t> index) const {
        if (dtype != dtype_of_v<T>) {
            throw_dtype_mismatch(dtype_of_v<T>);
        }
        const std::uint64_t offset = flat_index(index) * sizeof(T);
        if constexpr (std::is_same_v<T, bool>) {
            return bytes[static_cast<std::size_t>(offset)] != std::byte{0};
        } else {
            using Bits = std::conditional_t<sizeof(T) == 1, std::uint8_t,
                         std::conditional_t<sizeof(T) == 2, std::uint16_t,
                         std::conditional_t<sizeof(T) == 4, std::uint32_t, std::uint64_t>>>;
            Bits raw = 0;
            for (std::size_t i = 0; i < sizeof(T); ++i) {
                const auto byte = std::to_integer<Bits>(bytes[static_cast<std::size_t>(offset) + i]);
                raw = static_cast<Bits>(raw | static_cast<Bits>(byte << (8 * i)));
            }
            return std::bit_cast<T>(raw);
        }
    }
    template <typename T>
    [[nodiscard]] T at(std::initializer_list<std::uint64_t> index) const {
        return at<T>(std::span<const std::uint64_t>(index.begin(), index.size()));
    }

private:
    [[nodiscard]] std::optional<SafetensorsErrc> typed_problem(DType want, std::size_t alignment) const noexcept;
    void check_typed(DType want, std::size_t alignment) const;
    [[noreturn]] void throw_dtype_mismatch(DType want) const;
};

/// A parsed safetensors image over bytes the caller keeps alive. Move-only: descriptors hold
/// string_views into an arena the view owns.
class SafetensorsView {
public:
    using MetadataEntry = std::pair<std::string_view, std::string_view>;

    /// Parses `file` (the complete file image). Throws SafetensorsError.
    [[nodiscard]] static SafetensorsView parse(std::span<const std::byte> file, const ParseOptions& options = {});
    /// Parsing a temporary buffer would leave every descriptor dangling: refuse at compile time.
    static SafetensorsView parse(std::vector<std::byte>&& file, const ParseOptions& options = {}) = delete;

    SafetensorsView(SafetensorsView&&) noexcept = default;
    SafetensorsView& operator=(SafetensorsView&&) noexcept = default;
    SafetensorsView(const SafetensorsView&) = delete;
    SafetensorsView& operator=(const SafetensorsView&) = delete;
    ~SafetensorsView() = default;

    /// N, the header length from the prefix (padding included).
    [[nodiscard]] std::uint64_t header_size() const noexcept { return header_.size(); }
    /// Absolute offset of the data section: 8 + N.
    [[nodiscard]] std::uint64_t data_offset() const noexcept { return 8 + header_.size(); }
    /// The raw header text (padding included).
    [[nodiscard]] std::string_view header_json() const noexcept { return header_; }
    [[nodiscard]] std::span<const std::byte> data() const noexcept { return data_; }

    /// All tensors in data-offset order (ties: shorter first, then by name).
    [[nodiscard]] std::span<const TensorDescriptor> tensors() const noexcept { return tensors_; }
    [[nodiscard]] std::size_t size() const noexcept { return tensors_.size(); }
    [[nodiscard]] bool empty() const noexcept { return tensors_.empty(); }

    /// O(log n) lookup by exact name; nullptr when absent.
    [[nodiscard]] const TensorDescriptor* find(std::string_view name) const noexcept;
    [[nodiscard]] bool contains(std::string_view name) const noexcept { return find(name) != nullptr; }
    /// Like find() but throws tensor_not_found.
    [[nodiscard]] const TensorDescriptor& at(std::string_view name) const;
    [[nodiscard]] const TensorDescriptor& operator[](std::string_view name) const { return at(name); }

    /// __metadata__ entries sorted by key (empty when absent or null).
    [[nodiscard]] std::span<const MetadataEntry> metadata() const noexcept { return metadata_; }
    [[nodiscard]] std::optional<std::string_view> metadata_value(std::string_view key) const noexcept;
    /// True when the header had a "__metadata__" key (object or null).
    [[nodiscard]] bool has_metadata() const noexcept { return has_metadata_; }

    /// Sum of nbytes() over all tensors.
    [[nodiscard]] std::uint64_t total_tensor_bytes() const noexcept;

private:
    SafetensorsView() = default;
    friend class SafetensorsParser;

    std::string_view header_;
    std::span<const std::byte> data_;
    std::vector<TensorDescriptor> tensors_;
    std::vector<std::uint32_t> by_name_;        ///< Indices into tensors_, sorted by name.
    std::vector<MetadataEntry> metadata_;
    bool has_metadata_ = false;
    std::vector<std::unique_ptr<char[]>> arena_;  ///< Decoded escaped strings; stable addresses.
};

/// A safetensors file mapped read-only, with its parsed view. The mapping outlives every span and
/// string_view the view hands out for as long as this object lives (moves included).
class SafetensorsFile {
public:
    [[nodiscard]] static SafetensorsFile open(const std::filesystem::path& path, const ParseOptions& options = {});

    [[nodiscard]] const SafetensorsView& view() const noexcept { return view_; }
    [[nodiscard]] const SafetensorsView* operator->() const noexcept { return &view_; }
    [[nodiscard]] const MappedFile& mapping() const noexcept { return mapping_; }

    /// Asks the OS to start paging in one tensor's bytes (e.g. before a layer runs).
    void prefetch(const TensorDescriptor& tensor) const noexcept;

private:
    SafetensorsFile(MappedFile mapping, SafetensorsView view) noexcept
        : mapping_(std::move(mapping)), view_(std::move(view)) {}

    MappedFile mapping_;    // Declared first: destroyed after view_.
    SafetensorsView view_;
};

// ------------------------------------------------------------------------------------- writing

/// A tensor to serialize. `data` must hold exactly numel x dtype width / 8 bytes, little-endian.
struct TensorSource {
    std::string name;
    DType dtype = DType::U8;
    std::vector<std::uint64_t> shape;
    std::span<const std::byte> data;
};

/// Serializes tensors into a complete safetensors image. Tensors are laid out by descending dtype
/// width (then name), and the header is space-padded so the data section starts on an 8-byte
/// boundary — so every whole-byte tensor is naturally aligned in a mapped file and as<T>() works.
/// Throws SafetensorsError(invalid_argument) for empty / duplicate / non-UTF-8 / reserved names,
/// non-UTF-8 metadata, or a data length that does not match the shape.
[[nodiscard]] std::vector<std::byte> serialize_safetensors(
    std::span<const TensorSource> tensors,
    std::span<const std::pair<std::string, std::string>> metadata = {});

/// serialize_safetensors() written to `path` (truncating). Throws std::system_error on I/O failure.
void save_safetensors(const std::filesystem::path& path, std::span<const TensorSource> tensors,
                      std::span<const std::pair<std::string, std::string>> metadata = {});

}  // namespace blackbox::runtime

template <>
struct std::is_error_code_enum<blackbox::runtime::SafetensorsErrc> : std::true_type {};
