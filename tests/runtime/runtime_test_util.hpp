#pragma once

// Shared helpers for the bb-runtime tests: raw safetensors images built byte by byte (so the
// parser is tested against the format, not against our own writer) and scratch directories.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <list>
#include <span>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace bbrt_test {

/// [u64 LE len(header)][header][data]
inline std::vector<std::byte> raw_image(std::string_view header, const std::vector<std::byte>& data = {}) {
    std::vector<std::byte> image;
    const std::uint64_t length = header.size();
    for (std::size_t i = 0; i < 8; ++i) {
        image.push_back(static_cast<std::byte>((length >> (8 * i)) & 0xFF));
    }
    for (const char c : header) {
        image.push_back(static_cast<std::byte>(c));
    }
    image.insert(image.end(), data.begin(), data.end());
    return image;
}

inline std::vector<std::byte> zeros(std::size_t n) { return std::vector<std::byte>(n, std::byte{0}); }

template <typename T>
std::vector<std::byte> le_bytes(const std::vector<T>& values) {
    std::vector<std::byte> out(values.size() * sizeof(T));
    if (!values.empty()) {
        std::memcpy(out.data(), values.data(), out.size());  // Tests run on little-endian hosts.
    }
    return out;
}

/// TensorSource::data is a non-owning span (the writer copies nothing until it serializes), so a
/// buffer built inline must outlive the call. keep() parks it for the rest of the test binary.
inline std::span<const std::byte> keep(std::vector<std::byte> bytes) {
    static std::list<std::vector<std::byte>> kept;
    return kept.emplace_back(std::move(bytes));
}

/// A fresh, empty directory removed on destruction.
class ScratchDir {
public:
    explicit ScratchDir(std::string_view tag) {
        std::random_device rd;
        path_ = std::filesystem::temp_directory_path() /
                ("bb-runtime-" + std::string(tag) + "-" + std::to_string(rd()) + std::to_string(rd()));
        std::filesystem::create_directories(path_);
    }
    ScratchDir(const ScratchDir&) = delete;
    ScratchDir& operator=(const ScratchDir&) = delete;
    ~ScratchDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
    [[nodiscard]] std::filesystem::path operator/(std::string_view name) const { return path_ / name; }

private:
    std::filesystem::path path_;
};

}  // namespace bbrt_test
