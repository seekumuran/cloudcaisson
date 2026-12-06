// The safetensors writer: validated, deterministic, alignment-friendly output.
//
// Layout: tensors sorted by descending dtype width, then by name. Because every tensor's byte
// length is a multiple of its element size, and widths only shrink along the data section, each
// whole-byte tensor starts at a multiple of its own element size. The header is padded with
// spaces so the data section begins at a multiple of 8; together with a page-aligned mapping
// that makes every typed span naturally aligned.

#include "blackbox/runtime/safetensors.hpp"

#include "utf8.hpp"

#include <algorithm>
#include <cerrno>
#include <fstream>
#include <limits>
#include <set>

namespace blackbox::runtime {

namespace {

[[noreturn]] void invalid(const std::string& what) { throw SafetensorsError(SafetensorsErrc::invalid_argument, what); }

void append_json_string(std::string& out, std::string_view text) {
    static constexpr char kHex[] = "0123456789abcdef";
    out.push_back('"');
    for (const char c : text) {
        const auto u = static_cast<unsigned char>(c);
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (u < 0x20) {
                    out += "\\u00";
                    out.push_back(kHex[u >> 4]);
                    out.push_back(kHex[u & 0x0F]);
                } else {
                    out.push_back(c);
                }
        }
    }
    out.push_back('"');
}

void append_u64_array(std::string& out, std::span<const std::uint64_t> values) {
    out.push_back('[');
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i != 0) {
            out.push_back(',');
        }
        out += std::to_string(values[i]);
    }
    out.push_back(']');
}

void require_utf8(std::string_view text, const char* what) {
    if (detail::first_invalid_utf8(text).has_value()) {
        invalid(std::string(what) + " is not valid UTF-8");
    }
}

}  // namespace

std::vector<std::byte> serialize_safetensors(std::span<const TensorSource> tensors,
                                             std::span<const std::pair<std::string, std::string>> metadata) {
    // Validate every input before laying anything out.
    std::set<std::string_view> names;
    for (const TensorSource& t : tensors) {
        if (t.name.empty()) {
            invalid("tensor name must not be empty");
        }
        if (t.name == "__metadata__") {
            invalid("'__metadata__' is reserved and cannot name a tensor");
        }
        require_utf8(t.name, "tensor name");
        if (!names.insert(t.name).second) {
            invalid("duplicate tensor '" + t.name + "'");
        }
        std::uint64_t bits = dtype_bits(t.dtype);
        for (const std::uint64_t dim : t.shape) {
            if (dim != 0 && bits > std::numeric_limits<std::uint64_t>::max() / dim) {
                invalid("tensor '" + t.name + "' is too large");
            }
            bits *= dim;
        }
        if (bits % 8 != 0) {
            invalid("tensor '" + t.name + "' is not a whole number of bytes");
        }
        if (t.data.size() != bits / 8) {
            invalid("tensor '" + t.name + "' has " + std::to_string(t.data.size()) + " bytes of data, expected " +
                    std::to_string(bits / 8));
        }
    }
    std::set<std::string_view> keys;
    for (const auto& [key, value] : metadata) {
        require_utf8(key, "metadata key");
        require_utf8(value, "metadata value");
        if (!keys.insert(key).second) {
            invalid("duplicate metadata key '" + key + "'");
        }
    }

    std::vector<std::size_t> order(tensors.size());
    for (std::size_t i = 0; i < order.size(); ++i) {
        order[i] = i;
    }
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        const std::uint32_t wa = dtype_bits(tensors[a].dtype);
        const std::uint32_t wb = dtype_bits(tensors[b].dtype);
        return wa != wb ? wa > wb : tensors[a].name < tensors[b].name;
    });

    // Header.
    std::string header = "{";
    bool first = true;
    if (!metadata.empty()) {
        std::vector<std::size_t> meta(metadata.size());
        for (std::size_t i = 0; i < meta.size(); ++i) {
            meta[i] = i;
        }
        std::sort(meta.begin(), meta.end(), [&](std::size_t a, std::size_t b) { return metadata[a].first < metadata[b].first; });
        header += "\"__metadata__\":{";
        for (std::size_t i = 0; i < meta.size(); ++i) {
            if (i != 0) {
                header.push_back(',');
            }
            append_json_string(header, metadata[meta[i]].first);
            header.push_back(':');
            append_json_string(header, metadata[meta[i]].second);
        }
        header.push_back('}');
        first = false;
    }
    std::uint64_t offset = 0;
    for (const std::size_t index : order) {
        const TensorSource& t = tensors[index];
        if (!first) {
            header.push_back(',');
        }
        first = false;
        append_json_string(header, t.name);
        header += ":{\"dtype\":\"";
        header += dtype_name(t.dtype);
        header += "\",\"shape\":";
        append_u64_array(header, t.shape);
        header += ",\"data_offsets\":";
        const std::uint64_t range[2] = {offset, offset + t.data.size()};
        append_u64_array(header, range);
        header.push_back('}');
        offset += t.data.size();
    }
    header.push_back('}');
    header.append((8 - header.size() % 8) % 8, ' ');

    // Image.
    std::vector<std::byte> image;
    image.reserve(8 + header.size() + static_cast<std::size_t>(offset));
    const std::uint64_t length = header.size();
    for (std::size_t i = 0; i < 8; ++i) {
        image.push_back(static_cast<std::byte>((length >> (8 * i)) & 0xFF));
    }
    for (const char c : header) {
        image.push_back(static_cast<std::byte>(c));
    }
    for (const std::size_t index : order) {
        const std::span<const std::byte> data = tensors[index].data;
        image.insert(image.end(), data.begin(), data.end());
    }
    return image;
}

void save_safetensors(const std::filesystem::path& path, std::span<const TensorSource> tensors,
                      std::span<const std::pair<std::string, std::string>> metadata) {
    const std::vector<std::byte> image = serialize_safetensors(tensors, metadata);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        throw std::system_error(errno != 0 ? errno : EIO, std::generic_category(),
                                "cannot create '" + path.string() + "'");
    }
    out.write(static_cast<const char*>(static_cast<const void*>(image.data())), static_cast<std::streamsize>(image.size()));
    out.close();
    if (!out) {
        throw std::system_error(EIO, std::generic_category(), "cannot write '" + path.string() + "'");
    }
}

}  // namespace blackbox::runtime
