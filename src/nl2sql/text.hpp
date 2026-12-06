#pragma once

// Internal: text normalization shared by the lexicon, the question parser and intent JSON.

#include <string>
#include <string_view>
#include <vector>

namespace blackbox::nl2sql::detail {

/// ASCII lower case.
[[nodiscard]] std::string lower(std::string_view text);

/// Lower case, '_' and runs of whitespace become one space, trimmed. "Customer_ID " -> "customer id".
/// A "table.column" dot form is kept: "Payments.Amount" -> "payments.amount".
[[nodiscard]] std::string normalize_phrase(std::string_view text);

/// English singular / plural of the last word of a phrase ("categories" <-> "category",
/// "statuses" <-> "status", "boxes" <-> "box"). Deterministic suffix rules only.
[[nodiscard]] std::string singular(std::string_view phrase);
[[nodiscard]] std::string plural(std::string_view phrase);

/// Splits on single spaces.
[[nodiscard]] std::vector<std::string> words(std::string_view phrase);

}  // namespace blackbox::nl2sql::detail
