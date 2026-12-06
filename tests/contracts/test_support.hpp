#pragma once

#include "blackbox/contracts/contract.hpp"

#include <gtest/gtest.h>

#include <string>
#include <string_view>
#include <vector>

namespace blackbox::contracts::testing {

/// All diagnostics rendered as text, for assertion failure messages.
inline std::string render(const std::vector<Diagnostic>& diagnostics, std::string_view source = {}) {
    std::string out;
    for (const Diagnostic& diagnostic : diagnostics) {
        out += format_diagnostic(diagnostic, "<test>", source);
    }
    return out.empty() ? std::string("<no diagnostics>") : out;
}

/// First diagnostic with the given code and path, or nullptr.
inline const Diagnostic* find_diagnostic(const std::vector<Diagnostic>& diagnostics, DiagnosticCode code,
                                         std::string_view path) {
    for (const Diagnostic& diagnostic : diagnostics) {
        if (diagnostic.code == code && diagnostic.path == path) {
            return &diagnostic;
        }
    }
    return nullptr;
}

/// Replaces exactly one occurrence of `from`; fails the test if it is missing.
inline std::string replace_once(std::string_view text, std::string_view from, std::string_view to) {
    std::string out(text);
    const std::size_t pos = out.find(from);
    EXPECT_NE(pos, std::string::npos) << "fixture does not contain: " << from;
    if (pos != std::string::npos) {
        out.replace(pos, from.size(), to);
    }
    return out;
}

}  // namespace blackbox::contracts::testing
