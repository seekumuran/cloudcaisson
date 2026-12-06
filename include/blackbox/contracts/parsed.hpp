#pragma once

#include <optional>
#include <string>
#include <utility>

namespace blackbox::contracts {

/// Result of parsing a single scalar value: either a value or a human-readable error.
template <typename T>
struct Parsed {
    std::optional<T> value;
    std::string error;

    [[nodiscard]] explicit operator bool() const noexcept { return value.has_value(); }

    [[nodiscard]] static Parsed success(T result) {
        Parsed parsed;
        parsed.value = std::move(result);
        return parsed;
    }

    [[nodiscard]] static Parsed failure(std::string message) {
        Parsed parsed;
        parsed.error = std::move(message);
        return parsed;
    }
};

}  // namespace blackbox::contracts
