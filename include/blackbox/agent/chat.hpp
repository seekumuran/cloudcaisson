#pragma once

// bb-agent chat template: the C++ twin of python/bb_lm/tokenizer/chat.py (same ids for the
// same conversation, checked by python/tests/test_agent_parity.py).
//
//   <|begin_of_text|>
//   <|system|> text <|tools|> [canonical tool schemas] <|/tools|> <|end_of_turn|>
//   <|user|> text <|end_of_turn|>
//   <|assistant|> text <|tool_call|> name <|tool_sep|> {canonical args} <|/tool_call|> <|end_of_turn|>
//   <|tool|> <|tool_result|> name <|tool_sep|> text <|/tool_result|> <|end_of_turn|>
//
// Every piece of message text is encoded with SpecialMode::as_text: text can never produce a
// control token, so only this template places structure. parse_assistant() is the strict
// grammar for model output; anything off-grammar is reported, never guessed at.
//
// Canonical JSON matches Python's json.dumps(sort_keys=True, separators=(",", ":"),
// ensure_ascii=False): keys sorted by code point, \" \\ \b \f \n \r \t and \u00xx escapes for
// other control characters, integers in decimal. Non-integer numbers are refused (monetary
// values travel as decimal strings), which also keeps the two implementations identical.

#include "blackbox/agent/tokenizer.hpp"
#include "blackbox/contracts/document.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace blackbox::agent {

/// [A-Za-z_][A-Za-z0-9_.-]{0,63}
[[nodiscard]] bool valid_tool_name(std::string_view name) noexcept;

/// A JSON string literal with the canonical (Python json.dumps) escaping.
[[nodiscard]] std::string json_string(std::string_view text);

/// Canonical form of a JSON document; nullopt (with `error` set) if it is not valid JSON or
/// contains a non-integer number.
[[nodiscard]] std::optional<std::string> canonical_json(std::string_view json, std::string* error = nullptr);
[[nodiscard]] std::optional<std::string> canonical_json(const contracts::Node& node, std::string* error = nullptr);

struct ChatToolCall {
    std::string name;
    std::string arguments_json;  ///< A JSON object (canonicalized when encoded).
    bool operator==(const ChatToolCall&) const = default;
};

enum class Role : std::uint8_t { system, user, assistant, tool };

struct ChatMessage {
    Role role{Role::user};
    std::string content;
    std::vector<ChatToolCall> tool_calls;  ///< assistant only
    std::string name;                      ///< tool only: the tool that produced it
};

struct AssistantParse {
    std::string content;                  ///< Text outside tool calls (ill-formed UTF-8 -> U+FFFD).
    std::vector<ChatToolCall> tool_calls; ///< Arguments canonicalized.
    bool finished{false};                 ///< Saw <|end_of_turn|> or <|end_of_text|>.
    std::size_t consumed{0};              ///< Ids up to and including the terminator.
    std::optional<std::string> error;     ///< Grammar violation; tool_calls holds those before it.
};

class ChatTemplate {
public:
    /// Throws TokenizerError if the tokenizer lacks any of the template's special tokens.
    explicit ChatTemplate(const Tokenizer& tokenizer);

    /// Throws std::invalid_argument for an invalid tool name, non-object or non-canonicalizable
    /// arguments, a role/field mismatch, or ill-formed UTF-8 text.
    [[nodiscard]] std::vector<std::uint32_t> encode_tool_call(const ChatToolCall& call) const;
    [[nodiscard]] std::vector<std::uint32_t> encode_message(const ChatMessage& message,
                                                            std::optional<std::string_view> tools_json = {}) const;
    /// `tools_json` (a JSON array of schemas) goes into the first message, which must be (or is
    /// created as) a system message.
    [[nodiscard]] std::vector<std::uint32_t> encode_chat(std::span<const ChatMessage> messages,
                                                         std::optional<std::string_view> tools_json = {},
                                                         bool add_bos = true, bool add_generation_prompt = false) const;

    /// Parses ids generated after an <|assistant|> header. Stops at the first terminator.
    [[nodiscard]] AssistantParse parse_assistant(std::span<const std::uint32_t> ids, bool require_end = false) const;

    [[nodiscard]] const Tokenizer& tokenizer() const noexcept { return tok_; }
    [[nodiscard]] std::uint32_t bos() const noexcept { return bos_; }
    [[nodiscard]] std::uint32_t eos() const noexcept { return eos_; }
    [[nodiscard]] std::uint32_t assistant() const noexcept { return assistant_; }
    [[nodiscard]] std::uint32_t end_of_turn() const noexcept { return end_of_turn_; }
    [[nodiscard]] std::uint32_t tool_call_end() const noexcept { return tool_call_end_; }

private:
    [[nodiscard]] std::vector<std::uint32_t> text(std::string_view s) const;
    [[nodiscard]] std::uint32_t role_id(Role role) const noexcept;

    const Tokenizer& tok_;
    std::uint32_t bos_, eos_, system_, user_, assistant_, tool_, end_of_turn_;
    std::uint32_t tool_call_, tool_call_end_, tool_sep_, tool_result_, tool_result_end_, tools_, tools_end_;
};

}  // namespace blackbox::agent
