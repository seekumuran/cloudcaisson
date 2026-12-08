#include "blackbox/runtime/dtype.hpp"

#include <array>
#include <cstddef>

namespace blackbox::runtime {

namespace {

constexpr std::array<std::string_view, kDTypeCount> kNames = {
    "BOOL", "F4",  "F6_E2M3", "F6_E3M2", "U8",  "I8",  "F8_E5M2", "F8_E4M3", "F8_E8M0", "I16",
    "U16",  "F16", "BF16",    "I32",     "U32", "F32", "F64",     "I64",     "U64",     "C64",
};

}  // namespace

std::string_view dtype_name(DType dtype) noexcept {
    const auto index = static_cast<std::size_t>(dtype);
    return index < kNames.size() ? kNames[index] : std::string_view{};
}

std::optional<DType> parse_dtype(std::string_view name) noexcept {
    for (std::size_t i = 0; i < kNames.size(); ++i) {
        if (kNames[i] == name) {
            return static_cast<DType>(i);
        }
    }
    return std::nullopt;
}

}  // namespace blackbox::runtime
