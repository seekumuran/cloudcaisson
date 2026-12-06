// Deterministic mutation fuzzing: every malformed input must produce diagnostics (never a
// crash, hang, or sanitizer report) and every diagnostic must point inside the source.

#include "blackbox/contracts/contract.hpp"

#include "fixtures.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <random>
#include <string>
#include <string_view>

namespace {

using namespace blackbox::contracts;

constexpr std::string_view kInterestingBytes = ":-[]{},\"'#|>&*!?%@`\\ \t\n\r0123456789aZ.\xC3\xA9\xFF";

std::string mutate(std::string text, std::mt19937_64& rng) {
    auto pick = [&rng](std::size_t bound) {
        return bound == 0 ? std::size_t{0} : std::uniform_int_distribution<std::size_t>(0, bound - 1)(rng);
    };
    const std::size_t mutations = 1 + pick(4);
    for (std::size_t m = 0; m < mutations; ++m) {
        const std::size_t pos = pick(text.size() + 1);
        switch (pick(6)) {
            case 0:  // overwrite a byte
                if (pos < text.size()) {
                    text[pos] = kInterestingBytes[pick(kInterestingBytes.size())];
                }
                break;
            case 1:  // insert bytes
                text.insert(pos, 1 + pick(3), kInterestingBytes[pick(kInterestingBytes.size())]);
                break;
            case 2:  // erase a range
                if (pos < text.size()) {
                    text.erase(pos, 1 + pick(16));
                }
                break;
            case 3:  // truncate
                text.resize(pos);
                break;
            case 4: {  // duplicate a line
                const std::size_t begin = text.rfind('\n', pos == 0 ? 0 : pos - 1);
                const std::size_t start = begin == std::string::npos ? 0 : begin + 1;
                const std::size_t end = text.find('\n', start);
                const std::string line = text.substr(start, end == std::string::npos ? std::string::npos : end - start + 1);
                text.insert(start, line);
                break;
            }
            default:  // swap two bytes
                if (!text.empty()) {
                    std::swap(text[pick(text.size())], text[pick(text.size())]);
                }
                break;
        }
    }
    return text;
}

void check_result(const ContractResult& result, std::string_view text) {
    if (!result.ok()) {
        ASSERT_TRUE(has_errors(result.diagnostics)) << "rejected without an error:\n" << text;
    }
    for (const Diagnostic& diagnostic : result.diagnostics) {
        ASSERT_FALSE(diagnostic.message.empty());
        if (diagnostic.location.known()) {
            ASSERT_LE(diagnostic.location.offset, text.size());
            ASSERT_GE(diagnostic.location.column, 1u);
        }
        const std::string rendered = format_diagnostic(diagnostic, "fuzz", text);
        ASSERT_FALSE(rendered.empty());
    }
}

void fuzz(std::string_view seed_text, Format format, std::uint64_t seed, int iterations) {
    std::mt19937_64 rng(seed);
    for (int i = 0; i < iterations; ++i) {
        const std::string text = mutate(std::string(seed_text), rng);
        SCOPED_TRACE("iteration " + std::to_string(i));
        check_result(parse_contract(text, format), text);
        if (::testing::Test::HasFatalFailure()) {
            return;
        }
    }
}

TEST(Robustness, MutatedYamlContracts) {
    fuzz(fixtures::kFullYaml, Format::yaml, 0xB1AC'B0C5, 4000);
}

TEST(Robustness, MutatedJsonContracts) {
    fuzz(fixtures::kFullJson, Format::json, 0x5EED'0001, 4000);
}

TEST(Robustness, JsonFedToYamlParser) {
    fuzz(fixtures::kFullJson, Format::yaml, 0x5EED'0002, 2000);
}

TEST(Robustness, PathologicalInputs) {
    const std::string inputs[] = {
        std::string(200'000, '['),
        std::string(200'000, '{'),
        std::string(50'000, '-') + " x",
        std::string(100'000, ' ') + "a: 1",
        std::string(100'000, '\n'),
        std::string("a: \"") + std::string(100'000, '\\'),
        std::string("a: |\n") + std::string(10'000, '\n'),
        std::string(1, '\0'),
        "\xEF\xBB\xBF",
        "\xEF\xBB",
        "- - - - - - - -",
        ": : :",
        "'''",
        "\"\\U0011FFFF\"",
    };
    for (const std::string& input : inputs) {
        check_result(parse_contract(input, Format::yaml), input);
        check_result(parse_contract(input, Format::json), input);
    }
}

}  // namespace
