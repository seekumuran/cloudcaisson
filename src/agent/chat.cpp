// bb-agent chat template and the strict assistant-output grammar.

#include "blackbox/agent/chat.hpp"

#include <algorithm>
#include <cstdio>
#include <stdexcept>

namespace blackbox::agent {

namespace {

void write_string(std::string& out, std::string_view s) {
    out.push_back('"');
    for (const char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
                    out += buf;
                } else {
                    out.push_back(c);
                }
        }
    }
    out.push_back('"');
}

bool write_canonical(std::string& out, const contracts::Node& n, std::string& error) {
    switch (n.kind()) {
        case contracts::NodeKind::null: out += "null"; return true;
        case contracts::NodeKind::boolean: out += n.as_bool() ? "true" : "false"; return true;
        case contracts::NodeKind::integer: out += std::to_string(n.as_integer()); return true;
        case contracts::NodeKind::floating:
            error = "non-integer numbers are not accepted (use a decimal string)";
            return false;
        case contracts::NodeKind::string: write_string(out, n.as_string()); return true;
        case contracts::NodeKind::sequence:
            out.push_back('[');
            for (std::size_t i = 0; i < n.items().size(); ++i) {
                if (i > 0) {
                    out.push_back(',');
                }
                if (!write_canonical(out, n.items()[i], error)) {
                    return false;
                }
            }
            out.push_back(']');
            return true;
        case contracts::NodeKind::mapping: {
            std::vector<const contracts::Member*> members;
            for (const contracts::Member& m : n.members()) {
                members.push_back(&m);
            }
            // Bytewise UTF-8 order == code point order (Python's sort_keys).
            std::sort(members.begin(), members.end(),
                      [](const contracts::Member* a, const contracts::Member* b) { return a->key < b->key; });
            out.push_back('{');
            for (std::size_t i = 0; i < members.size(); ++i) {
                if (i > 0) {
                    out.push_back(',');
                }
                write_string(out, members[i]->key);
                out.push_back(':');
                if (!write_canonical(out, members[i]->value, error)) {
                    return false;
                }
            }
            out.push_back('}');
            return true;
        }
    }
    error = "unknown JSON node";
    return false;
}

}  // namespace

std::string json_string(std::string_view text) {
    std::string out;
    write_string(out, text);
    return out;
}

bool valid_tool_name(std::string_view name) noexcept {
    if (name.empty() || name.size() > 64) {
        return false;
    }
    const auto alpha = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; };
    if (!alpha(name[0])) {
        return false;
    }
    return std::all_of(name.begin() + 1, name.end(), [&](char c) {
        return alpha(c) || (c >= '0' && c <= '9') || c == '.' || c == '-';
    });
}

std::optional<std::string> canonical_json(const contracts::Node& node, std::string* error) {
    std::string out;
    std::string why;
    if (!write_canonical(out, node, why)) {
        if (error != nullptr) {
            *error = why;
        }
        return std::nullopt;
    }
    return out;
}

std::optional<std::string> canonical_json(std::string_view json, std::string* error) {
    contracts::DocumentResult doc = contracts::parse_json(json);
    if (!doc.root) {
        if (error != nullptr) {
            *error = doc.diagnostics.empty() ? "invalid JSON" : doc.diagnostics.front().message;
        }
        return std::nullopt;
    }
    return canonical_json(*doc.root, error);
}

// ------------------------------------------------------------------------------- template

ChatTemplate::ChatTemplate(const Tokenizer& tokenizer)
    : tok_(tokenizer),
      bos_(tokenizer.special_id("<|begin_of_text|>")),
      eos_(tokenizer.special_id("<|end_of_text|>")),
      system_(tokenizer.special_id("<|system|>")),
      user_(tokenizer.special_id("<|user|>")),
      assistant_(tokenizer.special_id("<|assistant|>")),
      tool_(tokenizer.special_id("<|tool|>")),
      end_of_turn_(tokenizer.special_id("<|end_of_turn|>")),
      tool_call_(tokenizer.special_id("<|tool_call|>")),
      tool_call_end_(tokenizer.special_id("<|/tool_call|>")),
      tool_sep_(tokenizer.special_id("<|tool_sep|>")),
      tool_result_(tokenizer.special_id("<|tool_result|>")),
      tool_result_end_(tokenizer.special_id("<|/tool_result|>")),
      tools_(tokenizer.special_id("<|tools|>")),
      tools_end_(tokenizer.special_id("<|/tools|>")) {}

std::vector<std::uint32_t> ChatTemplate::text(std::string_view s) const {
    try {
        return tok_.encode(s, SpecialMode::as_text);
    } catch (const TokenizerError& e) {
        throw std::invalid_argument(e.what());
    }
}

std::uint32_t ChatTemplate::role_id(Role role) const noexcept {
    switch (role) {
        case Role::system: return system_;
        case Role::user: return user_;
        case Role::assistant: return assistant_;
        case Role::tool: return tool_;
    }
    return user_;
}

std::vector<std::uint32_t> ChatTemplate::encode_tool_call(const ChatToolCall& call) const {
    if (!valid_tool_name(call.name)) {
        throw std::invalid_argument("invalid tool name '" + call.name + "'");
    }
    contracts::DocumentResult doc = contracts::parse_json(call.arguments_json);
    if (!doc.root || !doc.root->is(contracts::NodeKind::mapping)) {
        throw std::invalid_argument("tool-call arguments must be a JSON object");
    }
    std::string error;
    const std::optional<std::string> args = canonical_json(*doc.root, &error);
    if (!args) {
        throw std::invalid_argument("tool-call arguments: " + error);
    }
    std::vector<std::uint32_t> ids{tool_call_};
    const auto name = text(call.name);
    ids.insert(ids.end(), name.begin(), name.end());
    ids.push_back(tool_sep_);
    const auto body = text(*args);
    ids.insert(ids.end(), body.begin(), body.end());
    ids.push_back(tool_call_end_);
    return ids;
}

std::vector<std::uint32_t> ChatTemplate::encode_message(const ChatMessage& message,
                                                        std::optional<std::string_view> tools_json) const {
    if (!message.tool_calls.empty() && message.role != Role::assistant) {
        throw std::invalid_argument("only assistant messages carry tool calls");
    }
    if ((message.role == Role::tool) != !message.name.empty()) {
        throw std::invalid_argument("tool messages (and only they) name the tool that produced them");
    }
    std::vector<std::uint32_t> ids{role_id(message.role)};
    const auto append = [&ids](const std::vector<std::uint32_t>& more) { ids.insert(ids.end(), more.begin(), more.end()); };
    if (message.role == Role::tool) {
        if (!valid_tool_name(message.name)) {
            throw std::invalid_argument("invalid tool name '" + message.name + "'");
        }
        ids.push_back(tool_result_);
        append(text(message.name));
        ids.push_back(tool_sep_);
        append(text(message.content));
        ids.push_back(tool_result_end_);
    } else {
        append(text(message.content));
        if (tools_json) {
            std::string error;
            const std::optional<std::string> tools = canonical_json(*tools_json, &error);
            if (!tools) {
                throw std::invalid_argument("tool schemas: " + error);
            }
            ids.push_back(tools_);
            append(text(*tools));
            ids.push_back(tools_end_);
        }
        for (const ChatToolCall& call : message.tool_calls) {
            append(encode_tool_call(call));
        }
    }
    ids.push_back(end_of_turn_);
    return ids;
}

std::vector<std::uint32_t> ChatTemplate::encode_chat(std::span<const ChatMessage> messages,
                                                     std::optional<std::string_view> tools_json, bool add_bos,
                                                     bool add_generation_prompt) const {
    std::vector<std::uint32_t> ids;
    if (add_bos) {
        ids.push_back(bos_);
    }
    std::size_t first = 0;
    if (tools_json && (messages.empty() || messages.front().role != Role::system)) {
        const auto sys = encode_message(ChatMessage{Role::system, "", {}, ""}, tools_json);
        ids.insert(ids.end(), sys.begin(), sys.end());
        tools_json.reset();
    }
    for (; first < messages.size(); ++first) {
        const auto m = encode_message(messages[first], first == 0 ? tools_json : std::nullopt);
        ids.insert(ids.end(), m.begin(), m.end());
    }
    if (add_generation_prompt) {
        ids.push_back(assistant_);
    }
    return ids;
}

AssistantParse ChatTemplate::parse_assistant(std::span<const std::uint32_t> ids, bool require_end) const {
    AssistantParse out;
    std::vector<std::uint32_t> content, name, args;
    enum class State { text, tool_name, tool_args } state = State::text;
    const auto fail = [&](std::string message) {
        out.content = tok_.decode_text(content);
        out.error = std::move(message);
        return out;
    };
    for (std::size_t pos = 0; pos < ids.size(); ++pos) {
        const std::uint32_t id = ids[pos];
        if (id >= tok_.vocab_size()) {
            return fail("token id " + std::to_string(id) + " at " + std::to_string(pos) + " outside the vocabulary");
        }
        if (!tok_.is_special(id)) {
            (state == State::text ? content : state == State::tool_name ? name : args).push_back(id);
            continue;
        }
        if (id == end_of_turn_ || id == eos_) {
            if (state != State::text) {
                return fail("turn ended inside an unterminated tool call at " + std::to_string(pos));
            }
            out.finished = true;
            out.consumed = pos + 1;
            break;
        }
        if (id == tool_call_ && state == State::text) {
            state = State::tool_name;
            name.clear();
            args.clear();
        } else if (id == tool_sep_ && state == State::tool_name) {
            state = State::tool_args;
        } else if (id == tool_call_end_ && state == State::tool_args) {
            const std::string raw_name = tok_.decode(name);
            const std::string raw_args = tok_.decode(args);
            std::u32string check;
            if (!utf8_decode(raw_name, check) || !utf8_decode(raw_args, check)) {
                return fail("tool call ending at " + std::to_string(pos) + " is not valid UTF-8");
            }
            if (!valid_tool_name(raw_name)) {
                return fail("invalid tool name '" + utf8_sanitize(raw_name) + "'");
            }
            contracts::DocumentResult doc = contracts::parse_json(raw_args);
            if (!doc.root) {
                return fail("arguments of '" + raw_name + "' are not valid JSON");
            }
            if (!doc.root->is(contracts::NodeKind::mapping)) {
                return fail("arguments of '" + raw_name + "' must be a JSON object");
            }
            std::string why;
            const std::optional<std::string> canonical = canonical_json(*doc.root, &why);
            if (!canonical) {
                return fail("arguments of '" + raw_name + "': " + why);
            }
            out.tool_calls.push_back({raw_name, *canonical});
            state = State::text;
        } else {
            return fail("unexpected " + std::string(tok_.token_bytes(id)) + " at " + std::to_string(pos));
        }
    }
    if (!out.finished) {
        out.consumed = ids.size();
        if (state != State::text) {
            return fail("output ends inside an unterminated tool call");
        }
        if (require_end) {
            return fail("output has no <|end_of_turn|>");
        }
    }
    out.content = tok_.decode_text(content);
    return out;
}

}  // namespace blackbox::agent
