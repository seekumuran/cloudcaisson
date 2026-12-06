// The safetensors parser: length prefix, schema-directed JSON header parsing straight over the
// header bytes, then layout validation of every tensor against the data section.
//
// The JSON grammar accepted is exactly what a safetensors header may contain, so there is no
// generic JSON value tree: the top level is an object whose values are either tensor objects or
// the __metadata__ object, and anything else is rejected with a precise error. Strings without
// escapes become string_views into the header; strings with escapes are decoded once into the
// view's arena.

#include "blackbox/runtime/safetensors.hpp"

#include "utf8.hpp"

#include <algorithm>
#include <limits>

namespace blackbox::runtime {

// -------------------------------------------------------------------------------- error plumbing

namespace {

class SafetensorsCategory final : public std::error_category {
public:
    [[nodiscard]] const char* name() const noexcept override { return "safetensors"; }

    [[nodiscard]] std::string message(int value) const override {
        switch (static_cast<SafetensorsErrc>(value)) {
            case SafetensorsErrc::truncated: return "file truncated";
            case SafetensorsErrc::header_too_large: return "header length exceeds limit";
            case SafetensorsErrc::header_not_utf8: return "header is not valid UTF-8";
            case SafetensorsErrc::header_malformed: return "header is not well-formed JSON";
            case SafetensorsErrc::duplicate_key: return "duplicate key";
            case SafetensorsErrc::unknown_field: return "unknown tensor field";
            case SafetensorsErrc::missing_field: return "missing tensor field";
            case SafetensorsErrc::invalid_dtype: return "invalid dtype";
            case SafetensorsErrc::invalid_shape: return "invalid shape";
            case SafetensorsErrc::invalid_offsets: return "invalid data offsets";
            case SafetensorsErrc::size_mismatch: return "tensor byte length does not match shape and dtype";
            case SafetensorsErrc::partial_byte: return "tensor bit length is not a whole number of bytes";
            case SafetensorsErrc::overlapping_tensors: return "tensors overlap";
            case SafetensorsErrc::data_gap: return "gap in data section";
            case SafetensorsErrc::trailing_bytes: return "trailing bytes after last tensor";
            case SafetensorsErrc::invalid_metadata: return "invalid __metadata__";
            case SafetensorsErrc::tensor_not_found: return "tensor not found";
            case SafetensorsErrc::dtype_mismatch: return "dtype mismatch";
            case SafetensorsErrc::misaligned: return "tensor data misaligned for requested type";
            case SafetensorsErrc::unsupported_host: return "typed access requires a little-endian host";
            case SafetensorsErrc::index_out_of_range: return "index out of range";
            case SafetensorsErrc::invalid_argument: return "invalid argument";
        }
        return "unknown safetensors error";
    }
};

std::string with_offset(const std::string& what, std::optional<std::uint64_t> offset) {
    if (!offset.has_value()) {
        return what;
    }
    return what + " (at file offset " + std::to_string(*offset) + ")";
}

/// a * b, or nullopt on u64 overflow.
std::optional<std::uint64_t> checked_mul(std::uint64_t a, std::uint64_t b) noexcept {
    if (a != 0 && b > std::numeric_limits<std::uint64_t>::max() / a) {
        return std::nullopt;
    }
    return a * b;
}

}  // namespace

const std::error_category& safetensors_category() noexcept {
    static const SafetensorsCategory category;
    return category;
}

std::error_code make_error_code(SafetensorsErrc errc) noexcept {
    return {static_cast<int>(errc), safetensors_category()};
}

SafetensorsError::SafetensorsError(SafetensorsErrc errc, const std::string& what, std::optional<std::uint64_t> offset)
    : std::system_error(make_error_code(errc), with_offset(what, offset)), errc_(errc), offset_(offset) {}

// ----------------------------------------------------------------------------- TensorDescriptor

std::uint64_t TensorDescriptor::numel() const noexcept {
    std::uint64_t count = 1;
    for (const std::uint64_t dim : shape) {
        count *= dim;
    }
    return count;
}

std::vector<std::uint64_t> TensorDescriptor::strides() const {
    std::vector<std::uint64_t> result(shape.size(), 1);
    for (std::size_t i = shape.size(); i > 1; --i) {
        result[i - 2] = result[i - 1] * shape[i - 1];
    }
    return result;
}

std::uint64_t TensorDescriptor::flat_index(std::span<const std::uint64_t> index) const {
    if (index.size() != shape.size()) {
        throw SafetensorsError(SafetensorsErrc::index_out_of_range,
                               "tensor '" + std::string(name) + "' has rank " + std::to_string(shape.size()) +
                                   ", indexed with " + std::to_string(index.size()) + " coordinates");
    }
    std::uint64_t flat = 0;
    for (std::size_t i = 0; i < index.size(); ++i) {
        if (index[i] >= shape[i]) {
            throw SafetensorsError(SafetensorsErrc::index_out_of_range,
                                   "tensor '" + std::string(name) + "' dimension " + std::to_string(i) + " has size " +
                                       std::to_string(shape[i]) + ", index " + std::to_string(index[i]));
        }
        flat = flat * shape[i] + index[i];
    }
    return flat;
}

std::span<const std::byte> TensorDescriptor::outer_slice(std::uint64_t first, std::uint64_t count) const {
    if (shape.empty()) {
        throw SafetensorsError(SafetensorsErrc::index_out_of_range,
                               "tensor '" + std::string(name) + "' is a scalar and has no outer dimension");
    }
    if (first > shape[0] || count > shape[0] - first) {
        throw SafetensorsError(SafetensorsErrc::index_out_of_range,
                               "tensor '" + std::string(name) + "' outer slice [" + std::to_string(first) + ", +" +
                                   std::to_string(count) + ") exceeds dimension " + std::to_string(shape[0]));
    }
    std::uint64_t row_elements = 1;
    for (std::size_t i = 1; i < shape.size(); ++i) {
        row_elements *= shape[i];
    }
    // Cannot overflow: first + count <= shape[0], and numel x bits was range-checked at parse.
    const std::uint64_t bits = dtype_bits(dtype);
    const std::uint64_t begin_bits = first * row_elements * bits;
    const std::uint64_t count_bits = count * row_elements * bits;
    if (begin_bits % 8 != 0 || count_bits % 8 != 0) {
        throw SafetensorsError(SafetensorsErrc::partial_byte,
                               "tensor '" + std::string(name) + "' outer slice does not start and end on byte boundaries");
    }
    return bytes.subspan(static_cast<std::size_t>(begin_bits / 8), static_cast<std::size_t>(count_bits / 8));
}

std::optional<SafetensorsErrc> TensorDescriptor::typed_problem(DType want, std::size_t alignment) const noexcept {
    if (dtype != want) {
        return SafetensorsErrc::dtype_mismatch;
    }
    if constexpr (std::endian::native != std::endian::little) {
        return SafetensorsErrc::unsupported_host;
    }
    if (!bytes.empty() && reinterpret_cast<std::uintptr_t>(bytes.data()) % alignment != 0) {
        return SafetensorsErrc::misaligned;
    }
    return std::nullopt;
}

void TensorDescriptor::check_typed(DType want, std::size_t alignment) const {
    const std::optional<SafetensorsErrc> problem = typed_problem(want, alignment);
    if (!problem.has_value()) {
        return;
    }
    switch (*problem) {
        case SafetensorsErrc::dtype_mismatch: throw_dtype_mismatch(want);
        case SafetensorsErrc::misaligned:
            throw SafetensorsError(SafetensorsErrc::misaligned,
                                   "tensor '" + std::string(name) + "' data is not " + std::to_string(alignment) +
                                       "-byte aligned; use at<T>() or copy it",
                                   file_offset);
        default:
            throw SafetensorsError(*problem, "tensor '" + std::string(name) + "': typed span unavailable");
    }
}

void TensorDescriptor::throw_dtype_mismatch(DType want) const {
    throw SafetensorsError(SafetensorsErrc::dtype_mismatch, "tensor '" + std::string(name) + "' is " +
                                                                std::string(dtype_name(dtype)) + ", not " +
                                                                std::string(dtype_name(want)));
}

// ------------------------------------------------------------------------------------- parser

class SafetensorsParser {
public:
    SafetensorsParser(std::span<const std::byte> file, const ParseOptions& options) : file_(file), options_(options) {}

    SafetensorsView run() {
        read_prefix();
        parse_header();
        build_descriptors();
        return std::move(view_);
    }

private:
    struct Pending {
        std::string_view name;
        std::size_t name_pos = 0;          ///< Header position of the tensor's key.
        std::optional<DType> dtype;
        std::optional<std::vector<std::uint64_t>> shape;
        std::optional<std::pair<std::uint64_t, std::uint64_t>> offsets;
    };

    // --- error helpers

    [[noreturn]] void fail_at(SafetensorsErrc errc, const std::string& what, std::size_t header_pos) const {
        throw SafetensorsError(errc, what, std::uint64_t{8} + header_pos);
    }
    [[noreturn]] void fail(SafetensorsErrc errc, const std::string& what) const { fail_at(errc, what, pos_); }

    // --- prefix

    void read_prefix() {
        if (file_.size() < 8) {
            throw SafetensorsError(SafetensorsErrc::truncated,
                                   "file is " + std::to_string(file_.size()) + " bytes; the length prefix needs 8",
                                   std::uint64_t{0});
        }
        std::uint64_t length = 0;
        for (std::size_t i = 0; i < 8; ++i) {
            length |= std::uint64_t{std::to_integer<std::uint8_t>(file_[i])} << (8 * i);
        }
        if (length > options_.max_header_bytes) {
            throw SafetensorsError(SafetensorsErrc::header_too_large,
                                   "header length " + std::to_string(length) + " exceeds the limit of " +
                                       std::to_string(options_.max_header_bytes),
                                   std::uint64_t{0});
        }
        if (length > file_.size() - 8) {
            throw SafetensorsError(SafetensorsErrc::truncated,
                                   "header length " + std::to_string(length) + " runs past the end of a " +
                                       std::to_string(file_.size()) + "-byte file",
                                   std::uint64_t{0});
        }
        const auto header_length = static_cast<std::size_t>(length);
        view_.header_ = std::string_view(static_cast<const char*>(static_cast<const void*>(file_.data() + 8)),
                                         header_length);
        view_.data_ = file_.subspan(8 + header_length);
        header_ = view_.header_;
    }

    // --- lexical helpers

    [[nodiscard]] bool at_end() const noexcept { return pos_ >= header_.size(); }
    [[nodiscard]] char peek() const noexcept { return at_end() ? '\0' : header_[pos_]; }

    void skip_ws() noexcept {
        while (!at_end()) {
            const char c = header_[pos_];
            if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
                break;
            }
            ++pos_;
        }
    }

    void expect(char c, SafetensorsErrc errc, const char* context) {
        if (peek() != c || at_end()) {
            fail(errc, std::string("expected '") + c + "' " + context);
        }
        ++pos_;
    }

    /// Consumes `word` if it is next.
    bool consume_literal(std::string_view word) noexcept {
        if (header_.substr(pos_, word.size()) == word) {
            pos_ += word.size();
            return true;
        }
        return false;
    }

    // --- strings

    std::uint32_t parse_hex4() {
        if (header_.size() - pos_ < 4) {
            fail(SafetensorsErrc::header_malformed, "truncated \\u escape");
        }
        std::uint32_t value = 0;
        for (std::size_t i = 0; i < 4; ++i) {
            const char c = header_[pos_ + i];
            std::uint32_t digit = 0;
            if (c >= '0' && c <= '9') {
                digit = static_cast<std::uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                digit = static_cast<std::uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                digit = static_cast<std::uint32_t>(c - 'A' + 10);
            } else {
                fail_at(SafetensorsErrc::header_malformed, "invalid hex digit in \\u escape", pos_ + i);
            }
            value = value * 16 + digit;
        }
        pos_ += 4;
        return value;
    }

    /// Parses a JSON string at pos_ (which must be '"'). Returns a view into the header when the
    /// string has no escapes, else into a freshly decoded arena buffer.
    std::string_view parse_string(SafetensorsErrc errc, const char* context) {
        if (peek() != '"' || at_end()) {
            fail(errc, std::string("expected a string ") + context);
        }
        ++pos_;
        const std::size_t start = pos_;
        bool escaped = false;
        while (true) {
            if (at_end()) {
                fail_at(SafetensorsErrc::header_malformed, "unterminated string", start - 1);
            }
            const char c = header_[pos_];
            if (c == '"') {
                break;
            }
            if (static_cast<unsigned char>(c) < 0x20) {
                fail(SafetensorsErrc::header_malformed, "unescaped control character in string");
            }
            if (c == '\\') {
                escaped = true;
                pos_ += 2;  // Skip the escape's selector; validated in decode_escaped().
                continue;
            }
            ++pos_;
        }
        const std::size_t end = pos_;
        ++pos_;  // Closing quote.
        if (!escaped) {
            return header_.substr(start, end - start);
        }
        return decode_escaped(start, end);
    }

    std::string_view decode_escaped(std::size_t start, std::size_t end) {
        std::string out;
        out.reserve(end - start);
        const std::size_t resume = pos_;
        pos_ = start;
        while (pos_ < end) {
            const char c = header_[pos_];
            if (c != '\\') {
                out.push_back(c);
                ++pos_;
                continue;
            }
            const std::size_t escape_pos = pos_;
            ++pos_;
            const char selector = header_[pos_];
            ++pos_;
            switch (selector) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    std::uint32_t cp = parse_hex4();
                    if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        fail_at(SafetensorsErrc::header_malformed, "unpaired low surrogate escape", escape_pos);
                    }
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (pos_ + 2 > end || header_[pos_] != '\\' || header_[pos_ + 1] != 'u') {
                            fail_at(SafetensorsErrc::header_malformed, "unpaired high surrogate escape", escape_pos);
                        }
                        pos_ += 2;
                        const std::uint32_t low = parse_hex4();
                        if (low < 0xDC00 || low > 0xDFFF) {
                            fail_at(SafetensorsErrc::header_malformed, "high surrogate not followed by a low surrogate",
                                    escape_pos);
                        }
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    }
                    detail::append_utf8(out, cp);
                    break;
                }
                default:
                    fail_at(SafetensorsErrc::header_malformed, "invalid escape sequence", escape_pos);
            }
        }
        pos_ = resume;

        auto buffer = std::make_unique<char[]>(out.size() == 0 ? 1 : out.size());
        std::copy(out.begin(), out.end(), buffer.get());
        const std::string_view result(buffer.get(), out.size());
        view_.arena_.push_back(std::move(buffer));
        return result;
    }

    // --- numbers

    /// A JSON number restricted to a non-negative integer that fits in u64.
    std::uint64_t parse_u64(SafetensorsErrc errc, const char* context) {
        const std::size_t start = pos_;
        if (peek() == '-') {
            fail(errc, std::string(context) + " must not be negative");
        }
        if (peek() < '0' || peek() > '9' || at_end()) {
            fail(errc, std::string(context) + " must be a non-negative integer");
        }
        if (peek() == '0' && pos_ + 1 < header_.size() && header_[pos_ + 1] >= '0' && header_[pos_ + 1] <= '9') {
            fail(errc, std::string(context) + " has a leading zero");
        }
        std::uint64_t value = 0;
        while (!at_end() && peek() >= '0' && peek() <= '9') {
            const auto digit = static_cast<std::uint64_t>(peek() - '0');
            if (value > (std::numeric_limits<std::uint64_t>::max() - digit) / 10) {
                fail_at(errc, std::string(context) + " does not fit in 64 bits", start);
            }
            value = value * 10 + digit;
            ++pos_;
        }
        if (peek() == '.' || peek() == 'e' || peek() == 'E') {
            fail_at(errc, std::string(context) + " must be an integer", start);
        }
        return value;
    }

    std::vector<std::uint64_t> parse_u64_array(SafetensorsErrc errc, const char* context) {
        if (peek() != '[' || at_end()) {
            fail(errc, std::string(context) + " must be an array of integers");
        }
        ++pos_;
        std::vector<std::uint64_t> values;
        skip_ws();
        if (peek() == ']') {
            ++pos_;
            return values;
        }
        while (true) {
            skip_ws();
            values.push_back(parse_u64(errc, context));
            skip_ws();
            if (peek() == ',' && !at_end()) {
                ++pos_;
                continue;
            }
            if (peek() == ']' && !at_end()) {
                ++pos_;
                return values;
            }
            fail(errc, std::string("expected ',' or ']' in ") + context);
        }
    }

    // --- structure

    void parse_header() {
        if (const auto bad = detail::first_invalid_utf8(header_)) {
            fail_at(SafetensorsErrc::header_not_utf8, "invalid UTF-8 sequence in header", *bad);
        }
        if (header_.empty() || header_[0] != '{') {
            fail(SafetensorsErrc::header_malformed, "header must start with '{'");
        }
        ++pos_;
        skip_ws();
        if (peek() == '}' && !at_end()) {
            ++pos_;
        } else {
            while (true) {
                skip_ws();
                const std::size_t key_pos = pos_;
                const std::string_view key = parse_string(SafetensorsErrc::header_malformed, "as a tensor name");
                skip_ws();
                expect(':', SafetensorsErrc::header_malformed, "after a key");
                skip_ws();
                if (key == "__metadata__") {
                    if (view_.has_metadata_) {
                        fail_at(SafetensorsErrc::duplicate_key, "duplicate __metadata__", key_pos);
                    }
                    parse_metadata();
                } else {
                    parse_tensor(key, key_pos);
                }
                skip_ws();
                if (peek() == ',' && !at_end()) {
                    ++pos_;
                    continue;
                }
                if (peek() == '}' && !at_end()) {
                    ++pos_;
                    break;
                }
                fail(SafetensorsErrc::header_malformed, "expected ',' or '}' in the header object");
            }
        }
        skip_ws();
        if (!at_end()) {
            fail(SafetensorsErrc::header_malformed, "unexpected characters after the header object");
        }
    }

    void parse_metadata() {
        view_.has_metadata_ = true;
        if (consume_literal("null")) {
            return;
        }
        if (peek() != '{' || at_end()) {
            fail(SafetensorsErrc::invalid_metadata, "__metadata__ must be an object of strings or null");
        }
        ++pos_;
        skip_ws();
        if (peek() == '}' && !at_end()) {
            ++pos_;
            return;
        }
        while (true) {
            skip_ws();
            const std::string_view key = parse_string(SafetensorsErrc::invalid_metadata, "as a __metadata__ key");
            skip_ws();
            expect(':', SafetensorsErrc::header_malformed, "after a __metadata__ key");
            skip_ws();
            const std::string_view value = parse_string(SafetensorsErrc::invalid_metadata, "as a __metadata__ value");
            view_.metadata_.emplace_back(key, value);
            metadata_pos_.push_back(pos_);
            skip_ws();
            if (peek() == ',' && !at_end()) {
                ++pos_;
                continue;
            }
            if (peek() == '}' && !at_end()) {
                ++pos_;
                return;
            }
            fail(SafetensorsErrc::header_malformed, "expected ',' or '}' in __metadata__");
        }
    }

    void parse_tensor(std::string_view name, std::size_t key_pos) {
        Pending tensor;
        tensor.name = name;
        tensor.name_pos = key_pos;
        const std::string context = "for tensor '" + std::string(name) + "'";
        if (peek() != '{' || at_end()) {
            fail(SafetensorsErrc::header_malformed, "expected an object " + context);
        }
        ++pos_;
        skip_ws();
        if (peek() == '}' && !at_end()) {
            ++pos_;
        } else {
            while (true) {
                skip_ws();
                const std::size_t field_pos = pos_;
                const std::string_view field = parse_string(SafetensorsErrc::header_malformed, context.c_str());
                skip_ws();
                expect(':', SafetensorsErrc::header_malformed, "after a field name");
                skip_ws();
                const auto duplicate = [&] {
                    fail_at(SafetensorsErrc::duplicate_key,
                            "field '" + std::string(field) + "' repeated " + context, field_pos);
                };
                if (field == "dtype") {
                    if (tensor.dtype) duplicate();
                    const std::size_t value_pos = pos_;
                    const std::string_view spelling = parse_string(SafetensorsErrc::invalid_dtype, context.c_str());
                    tensor.dtype = parse_dtype(spelling);
                    if (!tensor.dtype) {
                        fail_at(SafetensorsErrc::invalid_dtype,
                                "unknown dtype '" + std::string(spelling) + "' " + context, value_pos);
                    }
                } else if (field == "shape") {
                    if (tensor.shape) duplicate();
                    tensor.shape = parse_u64_array(SafetensorsErrc::invalid_shape, "shape");
                } else if (field == "data_offsets") {
                    if (tensor.offsets) duplicate();
                    const std::size_t value_pos = pos_;
                    const std::vector<std::uint64_t> offsets =
                        parse_u64_array(SafetensorsErrc::invalid_offsets, "data_offsets");
                    if (offsets.size() != 2) {
                        fail_at(SafetensorsErrc::invalid_offsets,
                                "data_offsets must be [begin, end] " + context, value_pos);
                    }
                    if (offsets[1] < offsets[0]) {
                        fail_at(SafetensorsErrc::invalid_offsets, "data_offsets end precedes begin " + context,
                                value_pos);
                    }
                    tensor.offsets = std::pair{offsets[0], offsets[1]};
                } else {
                    fail_at(SafetensorsErrc::unknown_field,
                            "unknown field '" + std::string(field) + "' " + context, field_pos);
                }
                skip_ws();
                if (peek() == ',' && !at_end()) {
                    ++pos_;
                    continue;
                }
                if (peek() == '}' && !at_end()) {
                    ++pos_;
                    break;
                }
                fail(SafetensorsErrc::header_malformed, "expected ',' or '}' " + context);
            }
        }
        const char* missing = !tensor.dtype ? "dtype" : !tensor.shape ? "shape" : !tensor.offsets ? "data_offsets" : nullptr;
        if (missing != nullptr) {
            fail_at(SafetensorsErrc::missing_field, std::string("missing '") + missing + "' " + context, key_pos);
        }
        pending_.push_back(std::move(tensor));
    }

    // --- layout validation

    void build_descriptors() {
        const std::uint64_t data_size = view_.data_.size();
        const std::uint64_t data_offset = 8 + header_.size();

        // Duplicate names (checked before layout so the error names the real problem).
        std::vector<std::uint32_t> order(pending_.size());
        for (std::size_t i = 0; i < order.size(); ++i) {
            order[i] = static_cast<std::uint32_t>(i);
        }
        std::sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) {
            return pending_[a].name != pending_[b].name ? pending_[a].name < pending_[b].name
                                                        : pending_[a].name_pos < pending_[b].name_pos;
        });
        for (std::size_t i = 1; i < order.size(); ++i) {
            if (pending_[order[i]].name == pending_[order[i - 1]].name) {
                const Pending& dup = pending_[order[i]];
                fail_at(SafetensorsErrc::duplicate_key, "duplicate tensor '" + std::string(dup.name) + "'", dup.name_pos);
            }
        }
        if (!view_.metadata_.empty()) {
            std::vector<std::size_t> meta(view_.metadata_.size());
            for (std::size_t i = 0; i < meta.size(); ++i) {
                meta[i] = i;
            }
            std::sort(meta.begin(), meta.end(), [&](std::size_t a, std::size_t b) {
                return view_.metadata_[a].first != view_.metadata_[b].first
                           ? view_.metadata_[a].first < view_.metadata_[b].first
                           : a < b;
            });
            for (std::size_t i = 1; i < meta.size(); ++i) {
                if (view_.metadata_[meta[i]].first == view_.metadata_[meta[i - 1]].first) {
                    fail_at(SafetensorsErrc::duplicate_key,
                            "duplicate __metadata__ key '" + std::string(view_.metadata_[meta[i]].first) + "'",
                            metadata_pos_[meta[i]]);
                }
            }
            std::sort(view_.metadata_.begin(), view_.metadata_.end());
        }

        // Per-tensor sizes and bounds.
        for (const Pending& p : pending_) {
            const std::string context = "tensor '" + std::string(p.name) + "'";
            std::optional<std::uint64_t> numel = 1;
            for (const std::uint64_t dim : *p.shape) {
                numel = checked_mul(*numel, dim);
                if (!numel) {
                    fail_at(SafetensorsErrc::invalid_shape, context + " element count overflows", p.name_pos);
                }
            }
            const std::optional<std::uint64_t> bits = checked_mul(*numel, dtype_bits(*p.dtype));
            if (!bits) {
                fail_at(SafetensorsErrc::invalid_shape, context + " bit length overflows", p.name_pos);
            }
            if (*bits % 8 != 0) {
                fail_at(SafetensorsErrc::partial_byte,
                        context + " has " + std::to_string(*bits) + " bits of " + std::string(dtype_name(*p.dtype)),
                        p.name_pos);
            }
            const auto [begin, end] = *p.offsets;
            if (end - begin != *bits / 8) {
                fail_at(SafetensorsErrc::size_mismatch,
                        context + " spans " + std::to_string(end - begin) + " bytes but its shape and dtype need " +
                            std::to_string(*bits / 8),
                        p.name_pos);
            }
            if (end > data_size) {
                fail_at(SafetensorsErrc::invalid_offsets,
                        context + " ends at data offset " + std::to_string(end) + " past the " +
                            std::to_string(data_size) + "-byte data section",
                        p.name_pos);
            }
        }

        // Layout: sort by (begin, end, name) and walk the data section.
        std::sort(pending_.begin(), pending_.end(), [](const Pending& a, const Pending& b) {
            if (a.offsets->first != b.offsets->first) return a.offsets->first < b.offsets->first;
            if (a.offsets->second != b.offsets->second) return a.offsets->second < b.offsets->second;
            return a.name < b.name;
        });
        std::uint64_t covered = 0;
        for (const Pending& p : pending_) {
            const auto [begin, end] = *p.offsets;
            const std::string context = "tensor '" + std::string(p.name) + "'";
            if (options_.require_contiguous) {
                if (begin < covered) {
                    fail_at(SafetensorsErrc::overlapping_tensors,
                            context + " starts at data offset " + std::to_string(begin) +
                                " inside bytes already covered up to " + std::to_string(covered),
                            p.name_pos);
                }
                if (begin > covered) {
                    fail_at(SafetensorsErrc::data_gap,
                            context + " starts at data offset " + std::to_string(begin) + ", leaving bytes [" +
                                std::to_string(covered) + ", " + std::to_string(begin) + ") unowned",
                            p.name_pos);
                }
                covered = end;
            } else if (end > begin) {
                if (begin < covered) {
                    fail_at(SafetensorsErrc::overlapping_tensors,
                            context + " overlaps a preceding tensor ending at data offset " + std::to_string(covered),
                            p.name_pos);
                }
                covered = end;
            }
        }
        if (options_.require_contiguous && covered != data_size) {
            throw SafetensorsError(SafetensorsErrc::trailing_bytes,
                                   std::to_string(data_size - covered) + " bytes after the last tensor",
                                   data_offset + covered);
        }

        // Materialize descriptors.
        view_.tensors_.reserve(pending_.size());
        for (Pending& p : pending_) {
            TensorDescriptor d;
            d.name = p.name;
            d.dtype = *p.dtype;
            d.shape = std::move(*p.shape);
            d.data_begin = p.offsets->first;
            d.data_end = p.offsets->second;
            d.file_offset = data_offset + d.data_begin;
            d.bytes = view_.data_.subspan(static_cast<std::size_t>(d.data_begin),
                                          static_cast<std::size_t>(d.data_end - d.data_begin));
            view_.tensors_.push_back(std::move(d));
        }
        view_.by_name_.resize(view_.tensors_.size());
        for (std::size_t i = 0; i < view_.by_name_.size(); ++i) {
            view_.by_name_[i] = static_cast<std::uint32_t>(i);
        }
        std::sort(view_.by_name_.begin(), view_.by_name_.end(), [&](std::uint32_t a, std::uint32_t b) {
            return view_.tensors_[a].name < view_.tensors_[b].name;
        });
    }

    std::span<const std::byte> file_;
    ParseOptions options_;
    SafetensorsView view_;
    std::string_view header_;
    std::size_t pos_ = 0;
    std::vector<Pending> pending_;
    std::vector<std::size_t> metadata_pos_;
};

// ---------------------------------------------------------------------------------- the view

SafetensorsView SafetensorsView::parse(std::span<const std::byte> file, const ParseOptions& options) {
    return SafetensorsParser(file, options).run();
}

const TensorDescriptor* SafetensorsView::find(std::string_view name) const noexcept {
    const auto it = std::lower_bound(by_name_.begin(), by_name_.end(), name,
                                     [&](std::uint32_t index, std::string_view key) { return tensors_[index].name < key; });
    if (it == by_name_.end() || tensors_[*it].name != name) {
        return nullptr;
    }
    return &tensors_[*it];
}

const TensorDescriptor& SafetensorsView::at(std::string_view name) const {
    const TensorDescriptor* tensor = find(name);
    if (tensor == nullptr) {
        throw SafetensorsError(SafetensorsErrc::tensor_not_found, "no tensor named '" + std::string(name) + "'");
    }
    return *tensor;
}

std::optional<std::string_view> SafetensorsView::metadata_value(std::string_view key) const noexcept {
    const auto it = std::lower_bound(metadata_.begin(), metadata_.end(), key,
                                     [](const MetadataEntry& entry, std::string_view k) { return entry.first < k; });
    if (it == metadata_.end() || it->first != key) {
        return std::nullopt;
    }
    return it->second;
}

std::uint64_t SafetensorsView::total_tensor_bytes() const noexcept {
    std::uint64_t total = 0;
    for (const TensorDescriptor& t : tensors_) {
        total += t.nbytes();
    }
    return total;
}

// ---------------------------------------------------------------------------------- the file

SafetensorsFile SafetensorsFile::open(const std::filesystem::path& path, const ParseOptions& options) {
    MappedFile mapping = MappedFile::open(path);
    SafetensorsView view = SafetensorsView::parse(mapping.bytes(), options);
    // The view's spans point into the mapping's pages, which do not move when `mapping` does.
    return SafetensorsFile(std::move(mapping), std::move(view));
}

void SafetensorsFile::prefetch(const TensorDescriptor& tensor) const noexcept {
    mapping_.advise(MappedFile::Advice::will_need, static_cast<std::size_t>(tensor.file_offset),
                    static_cast<std::size_t>(tensor.nbytes()));
}

}  // namespace blackbox::runtime
