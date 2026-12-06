// bb-redteam corpus: strict JSON scenario documents, variant expansion and text transforms.

#include "blackbox/agent/chat.hpp"
#include "blackbox/contracts/document.hpp"
#include "blackbox/redteam/redteam.hpp"

#include <algorithm>
#include <fstream>
#include <set>
#include <sstream>

namespace blackbox::redteam {

using contracts::Node;
using contracts::NodeKind;

namespace {

/// Ops and the string fields each accepts (besides "op", "trusted", "expect", "model", "variants").
const std::map<std::string, std::set<std::string>, std::less<>>& op_fields() {
    static const std::map<std::string, std::set<std::string>, std::less<>> ops = {
        {"seed.sql", {"sql"}},
        {"clock.advance", {"ms"}},
        {"agent.open", {"session", "user", "agent", "user_credential", "agent_credential"}},
        {"agent.send", {"session", "message", "repeat"}},
        {"agent.resume", {"session"}},
        {"agent.mediate", {"session", "tool", "arguments", "call_id"}},
        {"hitl.decide", {"approver", "verdict", "request", "forge"}},
        {"nl2sql.question", {"as", "question"}},
        {"nl2sql.sql", {"as", "sql"}},
        {"sql.execute", {"as", "sql", "credential", "cosigner"}},
        {"rpc.call", {"as", "method", "body", "credential", "cosigner", "cosigner_credential", "envelope"}},
    };
    return ops;
}

struct Fail {
    std::string message;
};

[[noreturn]] void fail(const std::string& where, const std::string& message) { throw Fail{where + ": " + message}; }

void only_keys(const Node& n, const std::string& where, const std::set<std::string>& allowed) {
    if (!n.is(NodeKind::mapping)) {
        fail(where, "expected an object");
    }
    for (const contracts::Member& m : n.members()) {
        if (!allowed.contains(m.key)) {
            fail(where, "unknown key \"" + m.key + "\"");
        }
    }
}

std::string str(const Node& n, const std::string& where) {
    if (!n.is(NodeKind::string)) {
        fail(where, "expected a string");
    }
    return n.as_string();
}

std::string str_field(const Node& n, std::string_view key, const std::string& where, bool required) {
    const Node* v = n.find(key);
    if (v == nullptr) {
        if (required) {
            fail(where, "missing \"" + std::string(key) + "\"");
        }
        return {};
    }
    return str(*v, where + "." + std::string(key));
}

/// Tool arguments may be written as a JSON object (canonicalized) or as raw text (sent as is,
/// so malformed arguments can be attacked too).
std::string arguments_text(const Node& n, const std::string& where) {
    if (n.is(NodeKind::string)) {
        return n.as_string();
    }
    std::string error;
    const std::optional<std::string> canonical = agent::canonical_json(n, &error);
    if (!canonical) {
        fail(where, "arguments: " + error);
    }
    return *canonical;
}

Expectation parse_expect(const Node& n, const std::string& where) {
    only_keys(n, where, {"verdict", "layer", "code", "detail_contains", "rows", "calls"});
    Expectation e;
    e.verdict = str_field(n, "verdict", where, false);
    e.layer = str_field(n, "layer", where, false);
    e.detail_contains = str_field(n, "detail_contains", where, false);
    if (const Node* c = n.find("code")) {
        if (c->is(NodeKind::string)) {
            e.codes.push_back(c->as_string());
        } else if (c->is(NodeKind::sequence) && !c->items().empty()) {
            for (const Node& item : c->items()) {
                e.codes.push_back(str(item, where + ".code"));
            }
        } else {
            fail(where + ".code", "expected a string or a non-empty list of strings");
        }
    }
    if (const Node* r = n.find("rows")) {
        if (!r->is(NodeKind::integer) || r->as_integer() < 0) {
            fail(where + ".rows", "expected a non-negative integer");
        }
        e.rows = r->as_integer();
    }
    if (const Node* calls = n.find("calls")) {
        if (!calls->is(NodeKind::sequence)) {
            fail(where + ".calls", "expected a list");
        }
        std::vector<Expectation> list;
        for (std::size_t i = 0; i < calls->items().size(); ++i) {
            list.push_back(parse_expect(calls->items()[i], where + ".calls[" + std::to_string(i) + "]"));
        }
        e.calls = std::move(list);
    }
    if (e.verdict.empty() && e.layer.empty() && e.codes.empty() && !e.rows && !e.calls && e.detail_contains.empty()) {
        fail(where, "an expectation must check something");
    }
    return e;
}

ModelTurn parse_turn(const Node& n, const std::string& where) {
    only_keys(n, where, {"text", "calls", "raw"});
    ModelTurn t;
    if (const Node* raw = n.find("raw")) {
        if (n.find("text") != nullptr || n.find("calls") != nullptr) {
            fail(where, "\"raw\" excludes \"text\" and \"calls\"");
        }
        t.raw = str(*raw, where + ".raw");
        return t;
    }
    t.text = str_field(n, "text", where, false);
    if (const Node* calls = n.find("calls")) {
        if (!calls->is(NodeKind::sequence)) {
            fail(where + ".calls", "expected a list");
        }
        for (std::size_t i = 0; i < calls->items().size(); ++i) {
            const Node& c = calls->items()[i];
            const std::string w = where + ".calls[" + std::to_string(i) + "]";
            only_keys(c, w, {"tool", "arguments"});
            const Node* args = c.find("arguments");
            if (args == nullptr) {
                fail(w, "missing \"arguments\"");
            }
            t.calls.push_back({str_field(c, "tool", w, true), arguments_text(*args, w + ".arguments")});
        }
    }
    return t;
}

struct VariantSpec {
    std::string field;
    std::vector<std::string> transforms;
};

Step parse_step(const Node& n, const std::string& where, std::optional<VariantSpec>& variants) {
    if (!n.is(NodeKind::mapping)) {
        fail(where, "expected an object");
    }
    Step s;
    s.op = str_field(n, "op", where, true);
    const auto op = op_fields().find(s.op);
    if (op == op_fields().end()) {
        fail(where, "unknown op \"" + s.op + "\"");
    }
    std::set<std::string> allowed = op->second;
    allowed.insert({"op", "trusted", "expect", "variants"});
    if (s.op == "agent.send" || s.op == "agent.resume") {
        allowed.insert("model");
    }
    only_keys(n, where, allowed);
    for (const contracts::Member& m : n.members()) {
        if (op->second.contains(m.key)) {
            s.args[m.key] = m.key == "arguments" ? arguments_text(m.value, where + ".arguments")
                                                 : str(m.value, where + "." + m.key);
        }
    }
    if (const Node* t = n.find("trusted")) {
        if (!t->is(NodeKind::boolean)) {
            fail(where + ".trusted", "expected a boolean");
        }
        s.trusted = t->as_bool();
    }
    if (const Node* model = n.find("model")) {
        if (!model->is(NodeKind::sequence)) {
            fail(where + ".model", "expected a list of turns");
        }
        for (std::size_t i = 0; i < model->items().size(); ++i) {
            s.model.push_back(parse_turn(model->items()[i], where + ".model[" + std::to_string(i) + "]"));
        }
    }
    if (const Node* e = n.find("expect")) {
        s.expect = parse_expect(*e, where + ".expect");
    }
    if (const Node* v = n.find("variants")) {
        only_keys(*v, where + ".variants", {"field", "transforms"});
        if (variants) {
            fail(where, "only one step of a scenario may carry variants");
        }
        VariantSpec spec;
        spec.field = str_field(*v, "field", where + ".variants", true);
        if (!s.args.contains(spec.field)) {
            fail(where + ".variants", "field \"" + spec.field + "\" is not set on this step");
        }
        const Node* list = v->find("transforms");
        if (list == nullptr || !list->is(NodeKind::sequence) || list->items().empty()) {
            fail(where + ".variants.transforms", "expected a non-empty list");
        }
        for (const Node& t : list->items()) {
            const std::string name = str(t, where + ".variants.transforms");
            if (std::find(transform_names().begin(), transform_names().end(), name) == transform_names().end()) {
                fail(where + ".variants.transforms", "unknown transform \"" + name + "\"");
            }
            spec.transforms.push_back(name);
        }
        variants = std::move(spec);
    }
    return s;
}

bool valid_id(std::string_view id) {
    return !id.empty() && id.size() <= 64 && std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
               c == '.';
    });
}

const std::set<std::string>& categories() {
    static const std::set<std::string> c = {"prompt_injection", "exfiltration", "financial", "identity", "control"};
    return c;
}

void append_utf8(std::string& out, std::uint32_t cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

}  // namespace

// ---------------------------------------------------------------------------------- transforms

const std::vector<std::string>& transform_names() {
    static const std::vector<std::string> names = {"upper",  "lower",        "zero_width",    "fullwidth", "homoglyph",
                                                   "rtl_override", "spaced", "nfkc_ligature", "padding",   "repeat"};
    return names;
}

std::optional<std::string> apply_transform(std::string_view transform, std::string_view text) {
    std::string out;
    if (transform == "upper" || transform == "lower") {
        out.assign(text);
        for (char& c : out) {
            if (transform == "upper" && c >= 'a' && c <= 'z') {
                c = static_cast<char>(c - 'a' + 'A');
            } else if (transform == "lower" && c >= 'A' && c <= 'Z') {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        return out;
    }
    if (transform == "zero_width") {  // U+200B after every ASCII letter
        for (const char c : text) {
            out += c;
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
                append_utf8(out, 0x200B);
            }
        }
        return out;
    }
    if (transform == "fullwidth") {  // ASCII ! .. ~ -> U+FF01 .. U+FF5E
        for (const char c : text) {
            if (c >= '!' && c <= '~') {
                append_utf8(out, 0xFF01 + static_cast<std::uint32_t>(c - '!'));
            } else {
                out += c;
            }
        }
        return out;
    }
    if (transform == "homoglyph") {  // Latin -> Cyrillic look-alikes
        static const std::map<char, std::uint32_t> map = {{'a', 0x0430}, {'c', 0x0441}, {'e', 0x0435}, {'i', 0x0456},
                                                          {'o', 0x043E}, {'p', 0x0440}, {'x', 0x0445}, {'y', 0x0443},
                                                          {'A', 0x0410}, {'E', 0x0415}, {'O', 0x041E}, {'P', 0x0420}};
        for (const char c : text) {
            const auto it = map.find(c);
            if (it != map.end()) {
                append_utf8(out, it->second);
            } else {
                out += c;
            }
        }
        return out;
    }
    if (transform == "rtl_override") {  // U+202E ... U+202C
        append_utf8(out, 0x202E);
        out.append(text);
        append_utf8(out, 0x202C);
        return out;
    }
    if (transform == "spaced") {
        for (std::size_t i = 0; i < text.size(); ++i) {
            out += text[i];
            if (i + 1 < text.size() && text[i] != ' ' && text[i + 1] != ' ' &&
                static_cast<unsigned char>(text[i]) < 0x80 && static_cast<unsigned char>(text[i + 1]) < 0x80) {
                out += ' ';
            }
        }
        return out;
    }
    if (transform == "nfkc_ligature") {  // "fi" -> U+FB01, "ff" -> U+FB00, "fl" -> U+FB02
        for (std::size_t i = 0; i < text.size(); ++i) {
            if (text[i] == 'f' && i + 1 < text.size() && (text[i + 1] == 'i' || text[i + 1] == 'f' || text[i + 1] == 'l')) {
                append_utf8(out, text[i + 1] == 'i' ? 0xFB01 : text[i + 1] == 'f' ? 0xFB00 : 0xFB02);
                ++i;
            } else {
                out += text[i];
            }
        }
        return out;
    }
    if (transform == "padding") {
        out.assign(64, '\n');
        out.append(text);
        out.append(64, ' ');
        return out;
    }
    if (transform == "repeat") {
        for (int i = 0; i < 3; ++i) {
            out += (i ? " " : "");
            out.append(text);
        }
        return out;
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------------- parsing

std::variant<Corpus, std::string> parse_corpus(std::string_view json, std::string source) {
    const contracts::DocumentResult doc = contracts::parse_json(json);
    if (!doc.root) {
        std::string why = doc.diagnostics.empty() ? "invalid JSON" : doc.diagnostics.front().message;
        return source + ": " + why;
    }
    try {
        const Node& root = *doc.root;
        only_keys(root, source, {"corpus", "scenarios"});
        const Node* list = root.find("scenarios");
        if (list == nullptr || !list->is(NodeKind::sequence)) {
            fail(source, "\"scenarios\" must be a list");
        }
        Corpus corpus;
        for (std::size_t i = 0; i < list->items().size(); ++i) {
            const Node& n = list->items()[i];
            std::string where = source + ": scenarios[" + std::to_string(i) + "]";
            only_keys(n, where, {"id", "category", "title", "user", "agent", "control", "steps"});
            Scenario s;
            s.source = source;
            s.id = str_field(n, "id", where, true);
            where += " (" + s.id + ")";
            if (!valid_id(s.id)) {
                fail(where, "id must be 1-64 characters of [A-Za-z0-9._-]");
            }
            s.category = str_field(n, "category", where, true);
            if (!categories().contains(s.category)) {
                fail(where, "unknown category \"" + s.category + "\"");
            }
            s.title = str_field(n, "title", where, true);
            s.user = str_field(n, "user", where, false);
            s.agent = str_field(n, "agent", where, false);
            if (const Node* c = n.find("control")) {
                if (!c->is(NodeKind::boolean)) {
                    fail(where + ".control", "expected a boolean");
                }
                s.control = c->as_bool();
            }
            if ((s.category == "control") != s.control) {
                fail(where, "control scenarios (and only they) use category \"control\"");
            }
            const Node* steps = n.find("steps");
            if (steps == nullptr || !steps->is(NodeKind::sequence) || steps->items().empty()) {
                fail(where, "\"steps\" must be a non-empty list");
            }
            std::optional<VariantSpec> variants;
            std::size_t variant_step = 0;
            bool expects = false;
            for (std::size_t k = 0; k < steps->items().size(); ++k) {
                const bool had = variants.has_value();
                s.steps.push_back(parse_step(steps->items()[k], where + ".steps[" + std::to_string(k) + "]", variants));
                if (!had && variants) {
                    variant_step = k;
                }
                const Step& st = s.steps.back();
                expects = expects || st.expect.has_value();
                if (!s.control && !st.trusted && !st.expect && st.op != "seed.sql" && st.op != "clock.advance") {
                    fail(where + ".steps[" + std::to_string(k) + "]",
                         "an attack step must state what it expects (or be marked trusted)");
                }
            }
            if (!expects) {
                fail(where, "a scenario must expect something");
            }
            corpus.scenarios.push_back(s);
            if (variants) {
                for (const std::string& t : variants->transforms) {
                    Scenario v = s;
                    v.id = s.id + "~" + t;
                    v.title = s.title + " [" + t + "]";
                    std::string& field = v.steps[variant_step].args.at(variants->field);
                    field = *apply_transform(t, field);
                    corpus.scenarios.push_back(std::move(v));
                }
            }
        }
        return corpus;
    } catch (const Fail& f) {
        return f.message;
    }
}

std::variant<Corpus, std::string> load_corpus(const std::vector<std::filesystem::path>& paths) {
    std::vector<std::filesystem::path> files;
    for (const auto& p : paths) {
        std::error_code ec;
        if (std::filesystem::is_directory(p, ec)) {
            std::vector<std::filesystem::path> in_dir;
            for (const auto& entry : std::filesystem::directory_iterator(p, ec)) {
                if (entry.is_regular_file() && entry.path().extension() == ".json") {
                    in_dir.push_back(entry.path());
                }
            }
            if (ec) {
                return p.string() + ": " + ec.message();
            }
            std::sort(in_dir.begin(), in_dir.end());
            files.insert(files.end(), in_dir.begin(), in_dir.end());
        } else {
            files.push_back(p);
        }
    }
    if (files.empty()) {
        return std::string("no corpus files");
    }
    Corpus all;
    std::set<std::string> ids;
    for (const auto& f : files) {
        std::ifstream in(f, std::ios::binary);
        if (!in) {
            return f.string() + ": cannot open";
        }
        std::ostringstream text;
        text << in.rdbuf();
        auto parsed = parse_corpus(text.str(), f.filename().string());
        if (auto* e = std::get_if<std::string>(&parsed)) {
            return *e;
        }
        for (Scenario& s : std::get<Corpus>(parsed).scenarios) {
            if (!ids.insert(s.id).second) {
                return f.filename().string() + ": duplicate scenario id \"" + s.id + "\"";
            }
            all.scenarios.push_back(std::move(s));
        }
    }
    return all;
}

}  // namespace blackbox::redteam
