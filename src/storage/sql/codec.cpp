#include "codec.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <type_traits>

namespace blackbox::storage::sql::detail {
namespace {

enum Tag : std::uint8_t {
    kNull = 0,
    kBool = 1,
    kInt = 2,
    kDouble = 3,
    kDecimal = 4,
    kString = 5,
    kBlob = 6,
    kDate = 7,
    kTimestamp = 8,
};

void put_be64(std::string& out, std::uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        out += static_cast<char>((value >> shift) & 0xFFU);
    }
}

void put_le(std::string& out, std::uint64_t value, int bytes) {
    for (int i = 0; i < bytes; ++i) {
        out += static_cast<char>((value >> (8 * i)) & 0xFFU);
    }
}

void put_ordered_int(std::string& out, std::int64_t value) {
    put_be64(out, static_cast<std::uint64_t>(value) ^ (std::uint64_t{1} << 63));
}

void put_escaped(std::string& out, std::string_view bytes) {
    for (const char c : bytes) {
        out += c;
        if (c == '\0') {
            out += '\xFF';
        }
    }
    out += '\0';
    out += '\x01';
}

class RowReader {
public:
    explicit RowReader(std::string_view bytes) noexcept : bytes_(bytes) {}

    bool ok{true};

    bool take(std::size_t count, std::string_view& out) noexcept {
        if (!ok || count > bytes_.size() - at_) {
            ok = false;
            return false;
        }
        out = bytes_.substr(at_, count);
        at_ += count;
        return true;
    }

    std::uint64_t le(int bytes) noexcept {
        std::string_view raw;
        if (!take(static_cast<std::size_t>(bytes), raw)) {
            return 0;
        }
        std::uint64_t value = 0;
        for (int i = 0; i < bytes; ++i) {
            value |= static_cast<std::uint64_t>(static_cast<unsigned char>(raw[static_cast<std::size_t>(i)])) << (8 * i);
        }
        return value;
    }

    [[nodiscard]] bool done() const noexcept { return at_ == bytes_.size(); }

private:
    std::string_view bytes_;
    std::size_t at_{0};
};

}  // namespace

std::string table_prefix(TableId table) {
    std::string out = "r";
    for (int shift = 24; shift >= 0; shift -= 8) {
        out += static_cast<char>((table >> shift) & 0xFFU);
    }
    return out;
}

std::string index_prefix(TableId table, std::string_view index_name) {
    std::string out = table_prefix(table);
    out[0] = 'x';
    out += static_cast<char>(std::min<std::size_t>(index_name.size(), 255));
    out.append(index_name.substr(0, 255));
    return out;
}

std::string prefix_successor(std::string prefix) {
    while (!prefix.empty()) {
        auto& last = reinterpret_cast<unsigned char&>(prefix.back());
        if (last != 0xFF) {
            ++last;
            return prefix;
        }
        prefix.pop_back();
    }
    // Every string starts with the empty prefix; use a key above any real key.
    return std::string(16, '\xFF');
}

void append_key(std::string& out, const Value& value) {
    if (is_null(value)) {
        out += '\0';
        return;
    }
    out += '\x01';
    std::visit(
        [&](const auto& v) {
            using V = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<V, bool>) {
                out += v ? '\x01' : '\0';
            } else if constexpr (std::is_same_v<V, std::int64_t>) {
                put_ordered_int(out, v);
            } else if constexpr (std::is_same_v<V, Decimal>) {
                put_ordered_int(out, v.unscaled);
            } else if constexpr (std::is_same_v<V, Date>) {
                put_ordered_int(out, v.days);
            } else if constexpr (std::is_same_v<V, Timestamp>) {
                put_ordered_int(out, v.micros);
            } else if constexpr (std::is_same_v<V, double>) {
                const double normalized = v == 0.0 ? 0.0 : v;
                std::uint64_t bits = std::bit_cast<std::uint64_t>(normalized);
                bits = (bits & (std::uint64_t{1} << 63)) != 0 ? ~bits : bits | (std::uint64_t{1} << 63);
                put_be64(out, bits);
            } else if constexpr (std::is_same_v<V, std::string>) {
                put_escaped(out, v);
            } else if constexpr (std::is_same_v<V, std::vector<std::uint8_t>>) {
                put_escaped(out, std::string_view(reinterpret_cast<const char*>(v.data()), v.size()));
            }
        },
        value);
}

std::string row_id_suffix(std::uint64_t row_id) {
    std::string out;
    put_be64(out, row_id);
    return out;
}

std::optional<std::uint64_t> parse_row_id(std::string_view suffix) noexcept {
    if (suffix.size() != 8) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    for (const char c : suffix) {
        value = (value << 8) | static_cast<unsigned char>(c);
    }
    return value;
}

std::string encode_row(const std::vector<Value>& row) {
    std::string out;
    put_le(out, row.size(), 2);
    for (const Value& value : row) {
        std::visit(
            [&](const auto& v) {
                using V = std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<V, NullValue>) {
                    out += static_cast<char>(kNull);
                } else if constexpr (std::is_same_v<V, bool>) {
                    out += static_cast<char>(kBool);
                    out += v ? '\x01' : '\0';
                } else if constexpr (std::is_same_v<V, std::int64_t>) {
                    out += static_cast<char>(kInt);
                    put_le(out, static_cast<std::uint64_t>(v), 8);
                } else if constexpr (std::is_same_v<V, double>) {
                    out += static_cast<char>(kDouble);
                    put_le(out, std::bit_cast<std::uint64_t>(v), 8);
                } else if constexpr (std::is_same_v<V, Decimal>) {
                    out += static_cast<char>(kDecimal);
                    put_le(out, static_cast<std::uint64_t>(v.unscaled), 8);
                    out += static_cast<char>(v.scale);
                } else if constexpr (std::is_same_v<V, std::string>) {
                    out += static_cast<char>(kString);
                    put_le(out, v.size(), 4);
                    out += v;
                } else if constexpr (std::is_same_v<V, std::vector<std::uint8_t>>) {
                    out += static_cast<char>(kBlob);
                    put_le(out, v.size(), 4);
                    out.append(reinterpret_cast<const char*>(v.data()), v.size());
                } else if constexpr (std::is_same_v<V, Date>) {
                    out += static_cast<char>(kDate);
                    put_le(out, static_cast<std::uint32_t>(v.days), 4);
                } else {
                    out += static_cast<char>(kTimestamp);
                    put_le(out, static_cast<std::uint64_t>(v.micros), 8);
                }
            },
            value);
    }
    return out;
}

std::optional<std::vector<Value>> decode_row(std::string_view bytes, std::size_t columns) {
    RowReader in(bytes);
    const std::uint64_t count = in.le(2);
    if (!in.ok || count != columns) {
        return std::nullopt;
    }
    std::vector<Value> row;
    row.reserve(columns);
    for (std::size_t i = 0; i < columns && in.ok; ++i) {
        std::string_view tag;
        if (!in.take(1, tag)) {
            break;
        }
        switch (static_cast<std::uint8_t>(tag[0])) {
            case kNull: row.emplace_back(NullValue{}); break;
            case kBool: row.emplace_back(in.le(1) != 0); break;
            case kInt: row.emplace_back(static_cast<std::int64_t>(in.le(8))); break;
            case kDouble: row.emplace_back(std::bit_cast<double>(in.le(8))); break;
            case kDecimal: {
                const auto unscaled = static_cast<std::int64_t>(in.le(8));
                const auto scale = static_cast<std::uint32_t>(in.le(1));
                row.emplace_back(Decimal{unscaled, scale});
                break;
            }
            case kString:
            case kBlob: {
                std::string_view payload;
                const auto size = static_cast<std::size_t>(in.le(4));
                if (!in.take(size, payload)) {
                    break;
                }
                if (static_cast<std::uint8_t>(tag[0]) == kString) {
                    row.emplace_back(std::string(payload));
                } else {
                    const auto* first = reinterpret_cast<const std::uint8_t*>(payload.data());
                    row.emplace_back(std::vector<std::uint8_t>(first, first + payload.size()));
                }
                break;
            }
            case kDate: row.emplace_back(Date{static_cast<std::int32_t>(static_cast<std::uint32_t>(in.le(4)))}); break;
            case kTimestamp: row.emplace_back(Timestamp{static_cast<std::int64_t>(in.le(8))}); break;
            default: return std::nullopt;
        }
    }
    if (!in.ok || !in.done() || row.size() != columns) {
        return std::nullopt;
    }
    return row;
}

}  // namespace blackbox::storage::sql::detail
