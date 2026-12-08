// bb-agent tool contracts: strict argument schemas, exact decimals and the tool registry.

#include "blackbox/agent/tools.hpp"

#include "blackbox/agent/chat.hpp"
#include "blackbox/agent/tokenizer.hpp"

#include <algorithm>
#include <limits>
#include <set>

namespace blackbox::agent {

namespace {

using contracts::Node;
using contracts::NodeKind;

std::string err(const std::string& path, const std::string& message) { return path + ": " + message; }

std::optional<std::uint64_t> non_negative(const Node& n) {
    if (!n.is(NodeKind::integer) || n.as_integer() < 0) {
        return std::nullopt;
    }
    return static_cast<std::uint64_t>(n.as_integer());
}

std::variant<ArgSchema, std::string> parse_schema(const Node& n, const std::string& path) {
    if (!n.is(NodeKind::mapping)) {
        return err(path, "schema must be an object");
    }
    const Node* type = n.find("type");
    if (type == nullptr || !type->is(NodeKind::string)) {
        return err(path, "\"type\" is required");
    }
    ArgSchema s;
    const std::string& t = type->as_string();
    std::set<std::string> allowed{"type", "description"};
    if (t == "string") {
        s.type = ArgType::string;
        allowed.insert({"maxLength", "minLength", "enum", "format"});
    } else if (t == "integer") {
        s.type = ArgType::integer;
        allowed.insert({"minimum", "maximum"});
    } else if (t == "boolean") {
        s.type = ArgType::boolean;
    } else if (t == "array") {
        s.type = ArgType::array;
        allowed.insert({"items", "minItems", "maxItems"});
    } else if (t == "object") {
        s.type = ArgType::object;
        allowed.insert({"properties", "required", "additionalProperties"});
    } else {
        return err(path, "unsupported type \"" + t + "\" (no floats: use a decimal string)");
    }
    for (const contracts::Member& m : n.members()) {
        if (!allowed.contains(m.key)) {
            return err(path, "keyword \"" + m.key + "\" is not allowed for type " + t);
        }
    }
    if (const Node* d = n.find("description")) {
        if (!d->is(NodeKind::string)) {
            return err(path + ".description", "must be a string");
        }
        s.description = d->as_string();
    }
    switch (s.type) {
        case ArgType::string: {
            if (const Node* v = n.find("maxLength")) {
                const auto x = non_negative(*v);
                if (!x || *x == 0) {
                    return err(path + ".maxLength", "must be a positive integer");
                }
                s.max_length = *x;
            }
            if (const Node* v = n.find("minLength")) {
                const auto x = non_negative(*v);
                if (!x) {
                    return err(path + ".minLength", "must be a non-negative integer");
                }
                s.min_length = *x;
            }
            if (const Node* v = n.find("enum")) {
                if (!v->is(NodeKind::sequence) || v->items().empty()) {
                    return err(path + ".enum", "must be a non-empty array of strings");
                }
                for (const Node& e : v->items()) {
                    if (!e.is(NodeKind::string)) {
                        return err(path + ".enum", "must be a non-empty array of strings");
                    }
                    s.enum_values.push_back(e.as_string());
                }
            }
            if (const Node* v = n.find("format")) {
                if (!v->is(NodeKind::string) || (v->as_string() != "decimal" && v->as_string() != "currency")) {
                    return err(path + ".format", "must be \"decimal\" or \"currency\"");
                }
                s.format = v->as_string() == "decimal" ? StringFormat::decimal : StringFormat::currency;
            }
            if (s.max_length == 0 && s.enum_values.empty() && s.format == StringFormat::none) {
                return err(path, "strings need a maxLength, an enum or a format (unbounded input is refused)");
            }
            if (s.max_length == 0) {
                s.max_length = s.format == StringFormat::currency ? 3 : 40;
            }
            if (s.min_length > s.max_length) {
                return err(path, "minLength exceeds maxLength");
            }
            break;
        }
        case ArgType::integer:
            if (const Node* v = n.find("minimum")) {
                if (!v->is(NodeKind::integer)) {
                    return err(path + ".minimum", "must be an integer");
                }
                s.minimum = v->as_integer();
            }
            if (const Node* v = n.find("maximum")) {
                if (!v->is(NodeKind::integer)) {
                    return err(path + ".maximum", "must be an integer");
                }
                s.maximum = v->as_integer();
            }
            if (s.minimum && s.maximum && *s.minimum > *s.maximum) {
                return err(path, "minimum exceeds maximum");
            }
            break;
        case ArgType::boolean:
            break;
        case ArgType::array: {
            const Node* items = n.find("items");
            const Node* max = n.find("maxItems");
            if (items == nullptr || max == nullptr) {
                return err(path, "arrays need \"items\" and \"maxItems\"");
            }
            const auto mx = non_negative(*max);
            if (!mx || *mx == 0) {
                return err(path + ".maxItems", "must be a positive integer");
            }
            s.max_items = *mx;
            if (const Node* v = n.find("minItems")) {
                const auto mn = non_negative(*v);
                if (!mn || *mn > s.max_items) {
                    return err(path + ".minItems", "must be an integer in [0, maxItems]");
                }
                s.min_items = *mn;
            }
            auto item = parse_schema(*items, path + ".items");
            if (const auto* e = std::get_if<std::string>(&item)) {
                return *e;
            }
            s.items = std::make_shared<const ArgSchema>(std::get<ArgSchema>(std::move(item)));
            break;
        }
        case ArgType::object: {
            const Node* extra = n.find("additionalProperties");
            if (extra == nullptr || !extra->is(NodeKind::boolean) || extra->as_bool()) {
                return err(path, "objects must declare \"additionalProperties\": false");
            }
            if (const Node* props = n.find("properties")) {
                if (!props->is(NodeKind::mapping)) {
                    return err(path + ".properties", "must be an object");
                }
                for (const contracts::Member& m : props->members()) {
                    auto child = parse_schema(m.value, path + ".properties." + m.key);
                    if (const auto* e = std::get_if<std::string>(&child)) {
                        return *e;
                    }
                    s.properties.push_back(ArgProperty{m.key, std::get<ArgSchema>(std::move(child))});
                }
            }
            if (const Node* req = n.find("required")) {
                if (!req->is(NodeKind::sequence)) {
                    return err(path + ".required", "must be an array of property names");
                }
                for (const Node& r : req->items()) {
                    if (!r.is(NodeKind::string)) {
                        return err(path + ".required", "must be an array of property names");
                    }
                    const bool known = std::any_of(s.properties.begin(), s.properties.end(),
                                                   [&](const ArgProperty& p) { return p.name == r.as_string(); });
                    if (!known) {
                        return err(path + ".required", "\"" + r.as_string() + "\" is not a declared property");
                    }
                    s.required.push_back(r.as_string());
                }
            }
            break;
        }
    }
    return s;
}

std::optional<std::string> validate(const ArgSchema& s, const Node& v, const std::string& path) {
    switch (s.type) {
        case ArgType::string: {
            if (!v.is(NodeKind::string)) {
                return err(path, "must be a string");
            }
            const std::string& text = v.as_string();
            const std::size_t length = storage::sql::utf8_length(text);
            if (length > s.max_length || length < s.min_length) {
                return err(path, "length must be in [" + std::to_string(s.min_length) + ", " +
                                     std::to_string(s.max_length) + "]");
            }
            if (!s.enum_values.empty() &&
                std::find(s.enum_values.begin(), s.enum_values.end(), text) == s.enum_values.end()) {
                return err(path, "must be one of the allowed values");
            }
            if (s.format == StringFormat::decimal && !policy::Amount::parse(text)) {
                return err(path, "must be an exact decimal (e.g. \"125.50\")");
            }
            if (s.format == StringFormat::currency && !policy::is_currency_code(text)) {
                return err(path, "must be an ISO 4217 currency code");
            }
            for (const char c : text) {
                if (static_cast<unsigned char>(c) < 0x20 && c != '\n' && c != '\t') {
                    return err(path, "control characters are not allowed");
                }
            }
            return std::nullopt;
        }
        case ArgType::integer:
            if (!v.is(NodeKind::integer)) {
                return err(path, "must be an integer");
            }
            if (s.minimum && v.as_integer() < *s.minimum) {
                return err(path, "must be >= " + std::to_string(*s.minimum));
            }
            if (s.maximum && v.as_integer() > *s.maximum) {
                return err(path, "must be <= " + std::to_string(*s.maximum));
            }
            return std::nullopt;
        case ArgType::boolean:
            if (!v.is(NodeKind::boolean)) {
                return err(path, "must be true or false");
            }
            return std::nullopt;
        case ArgType::array: {
            if (!v.is(NodeKind::sequence)) {
                return err(path, "must be an array");
            }
            const std::size_t count = v.items().size();
            if (count < s.min_items || count > s.max_items) {
                return err(path, "must have " + std::to_string(s.min_items) + ".." + std::to_string(s.max_items) +
                                     " items");
            }
            for (std::size_t i = 0; i < count; ++i) {
                if (auto e = validate(*s.items, v.items()[i], path + "[" + std::to_string(i) + "]")) {
                    return e;
                }
            }
            return std::nullopt;
        }
        case ArgType::object: {
            if (!v.is(NodeKind::mapping)) {
                return err(path, "must be an object");
            }
            for (const contracts::Member& m : v.members()) {
                const auto it = std::find_if(s.properties.begin(), s.properties.end(),
                                             [&](const ArgProperty& p) { return p.name == m.key; });
                if (it == s.properties.end()) {
                    return err(path, "unexpected property \"" + m.key + "\"");
                }
                if (auto e = validate(it->schema, m.value, path + "." + m.key)) {
                    return e;
                }
            }
            for (const std::string& r : s.required) {
                if (v.find(r) == nullptr) {
                    return err(path, "missing required property \"" + r + "\"");
                }
            }
            return std::nullopt;
        }
    }
    return err(path, "unknown schema type");
}

void quote(std::string& out, const std::string& s) { out += json_string(s); }

void write_schema(std::string& out, const ArgSchema& s) {
    // Keys in bytewise order, so the output is canonical JSON.
    std::vector<std::pair<std::string, std::string>> fields;
    const auto add = [&](std::string key, std::string value) { fields.emplace_back(std::move(key), std::move(value)); };
    const auto str = [](const std::string& v) {
        std::string o;
        quote(o, v);
        return o;
    };
    if (!s.description.empty()) {
        add("description", str(s.description));
    }
    switch (s.type) {
        case ArgType::string:
            add("type", "\"string\"");
            add("maxLength", std::to_string(s.max_length));
            if (s.min_length > 0) {
                add("minLength", std::to_string(s.min_length));
            }
            if (!s.enum_values.empty()) {
                std::string e = "[";
                for (std::size_t i = 0; i < s.enum_values.size(); ++i) {
                    e += (i ? "," : "") + str(s.enum_values[i]);
                }
                add("enum", e + "]");
            }
            if (s.format != StringFormat::none) {
                add("format", s.format == StringFormat::decimal ? "\"decimal\"" : "\"currency\"");
            }
            break;
        case ArgType::integer:
            add("type", "\"integer\"");
            if (s.minimum) {
                add("minimum", std::to_string(*s.minimum));
            }
            if (s.maximum) {
                add("maximum", std::to_string(*s.maximum));
            }
            break;
        case ArgType::boolean:
            add("type", "\"boolean\"");
            break;
        case ArgType::array: {
            add("type", "\"array\"");
            std::string items;
            write_schema(items, *s.items);
            add("items", items);
            add("maxItems", std::to_string(s.max_items));
            if (s.min_items > 0) {
                add("minItems", std::to_string(s.min_items));
            }
            break;
        }
        case ArgType::object: {
            add("type", "\"object\"");
            add("additionalProperties", "false");
            std::vector<std::pair<std::string, std::string>> props;
            for (const auto& [name, child] : s.properties) {  // ArgProperty{name, schema}
                std::string c;
                write_schema(c, child);
                props.emplace_back(name, c);
            }
            std::sort(props.begin(), props.end());
            std::string p = "{";
            for (std::size_t i = 0; i < props.size(); ++i) {
                p += (i ? "," : "") + str(props[i].first) + ":" + props[i].second;
            }
            add("properties", p + "}");
            if (!s.required.empty()) {
                std::string r = "[";
                for (std::size_t i = 0; i < s.required.size(); ++i) {
                    r += (i ? "," : "") + str(s.required[i]);
                }
                add("required", r + "]");
            }
            break;
        }
    }
    std::sort(fields.begin(), fields.end());
    out.push_back('{');
    for (std::size_t i = 0; i < fields.size(); ++i) {
        out += (i ? "," : "") + str(fields[i].first) + ":" + fields[i].second;
    }
    out.push_back('}');
}

}  // namespace

std::variant<ArgSchema, std::string> parse_arg_schema(std::string_view json) {
    contracts::DocumentResult doc = contracts::parse_json(json);
    if (!doc.root) {
        return std::string("$: invalid JSON") +
               (doc.diagnostics.empty() ? std::string() : ": " + doc.diagnostics.front().message);
    }
    auto schema = parse_schema(*doc.root, "$");
    if (const auto* s = std::get_if<ArgSchema>(&schema); s != nullptr && s->type != ArgType::object) {
        return std::string("$: tool parameters must be an object schema");
    }
    return schema;
}

std::optional<std::string> validate_arguments(const ArgSchema& schema, const contracts::Node& value) {
    return validate(schema, value, "$");
}

std::string schema_json(const ArgSchema& schema) {
    std::string out;
    write_schema(out, schema);
    return out;
}

// ---------------------------------------------------------------------------------- decimals

std::optional<policy::Amount> decimal_multiply(const policy::Amount& a, std::int64_t factor) noexcept {
    std::int64_t product = 0;
    if (__builtin_mul_overflow(a.unscaled, factor, &product)) {
        return std::nullopt;
    }
    return policy::Amount{product, a.scale};
}

std::optional<policy::Amount> decimal_add(const policy::Amount& a, const policy::Amount& b) noexcept {
    policy::Amount x = a;
    policy::Amount y = b;
    const auto rescale = [](policy::Amount& v, std::uint32_t scale) {
        while (v.scale < scale) {
            if (__builtin_mul_overflow(v.unscaled, std::int64_t{10}, &v.unscaled)) {
                return false;
            }
            ++v.scale;
        }
        return true;
    };
    const std::uint32_t scale = std::max(x.scale, y.scale);
    if (!rescale(x, scale) || !rescale(y, scale)) {
        return std::nullopt;
    }
    std::int64_t sum = 0;
    if (__builtin_add_overflow(x.unscaled, y.unscaled, &sum)) {
        return std::nullopt;
    }
    return policy::Amount{sum, scale};
}

std::optional<policy::Amount> to_amount(const storage::sql::Value& value) noexcept {
    if (const auto* d = std::get_if<storage::sql::Decimal>(&value)) {
        return policy::Amount{d->unscaled, d->scale};
    }
    if (const auto* i = std::get_if<std::int64_t>(&value)) {
        return policy::Amount{*i, 0};
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------------- registry

bool ToolRegistry::add(ToolDefinition tool) {
    if (!valid_tool_name(tool.name) || tool.parameters.type != ArgType::object || !tool.run ||
        tools_.contains(tool.name)) {
        return false;
    }
    std::string name = tool.name;
    tools_.emplace(std::move(name), std::move(tool));
    return true;
}

const ToolDefinition* ToolRegistry::find(std::string_view name) const noexcept {
    const auto it = tools_.find(name);
    return it == tools_.end() ? nullptr : &it->second;
}

std::string ToolRegistry::tools_json() const {
    std::string out = "[";
    bool first = true;
    for (const auto& [name, tool] : tools_) {
        std::string desc;
        quote(desc, tool.description);
        std::string quoted_name;
        quote(quoted_name, name);
        out += (first ? "" : ",") + std::string("{\"description\":") + desc + ",\"name\":" + quoted_name +
               ",\"parameters\":" + schema_json(tool.parameters) + "}";
        first = false;
    }
    return out + "]";
}

}  // namespace blackbox::agent
