#include "condition.hpp"

#include <algorithm>
#include <limits>
#include <optional>
#include <utility>

namespace blackbox::policy {

namespace {

constexpr std::size_t kMaxConditionBytes = 4096;
constexpr std::size_t kMaxNodes = 1024;
constexpr int kMaxDepth = 64;

enum class Tok : std::uint8_t {
    end,
    ident,   ///< Possibly dotted: subject.tenant
    string,
    number,
    lparen,
    rparen,
    lbracket,
    rbracket,
    comma,
    minus,
    not_,
    and_,
    or_,
    eq,
    ne,
    lt,
    le,
    gt,
    ge,
};

struct Token {
    Tok kind{Tok::end};
    std::string text;  ///< ident / number spelling, or the decoded string
    std::size_t offset{0};
};

bool ident_start(char c) noexcept { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
bool ident_char(char c) noexcept { return ident_start(c) || (c >= '0' && c <= '9'); }
bool digit(char c) noexcept { return c >= '0' && c <= '9'; }

std::variant<std::vector<Token>, ConditionError> lex(std::string_view text) {
    std::vector<Token> out;
    std::size_t i = 0;
    while (i < text.size()) {
        const char c = text[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            ++i;
            continue;
        }
        Token token;
        token.offset = i;
        if (ident_start(c)) {
            std::size_t j = i;
            while (true) {
                while (j < text.size() && ident_char(text[j])) {
                    ++j;
                }
                if (j + 1 < text.size() && text[j] == '.' && ident_start(text[j + 1])) {
                    ++j;
                    continue;
                }
                break;
            }
            token.kind = Tok::ident;
            token.text = std::string(text.substr(i, j - i));
            i = j;
        } else if (digit(c)) {
            std::size_t j = i;
            while (j < text.size() && digit(text[j])) {
                ++j;
            }
            if (j + 1 < text.size() && text[j] == '.' && digit(text[j + 1])) {
                ++j;
                while (j < text.size() && digit(text[j])) {
                    ++j;
                }
            }
            if (j < text.size() && ident_char(text[j])) {
                return ConditionError{j, "malformed number"};
            }
            token.kind = Tok::number;
            token.text = std::string(text.substr(i, j - i));
            i = j;
        } else if (c == '\'' || c == '"') {
            std::size_t j = i + 1;
            std::string value;
            bool closed = false;
            while (j < text.size()) {
                const char d = text[j];
                if (d == c) {
                    closed = true;
                    ++j;
                    break;
                }
                if (d == '\\') {
                    if (j + 1 >= text.size()) {
                        break;
                    }
                    const char e = text[j + 1];
                    if (e != '\\' && e != '\'' && e != '"') {
                        return ConditionError{j, "unknown escape sequence"};
                    }
                    value.push_back(e);
                    j += 2;
                    continue;
                }
                value.push_back(d);
                ++j;
            }
            if (!closed) {
                return ConditionError{i, "unterminated string"};
            }
            token.kind = Tok::string;
            token.text = std::move(value);
            i = j;
        } else {
            const auto two = [&](char next) { return i + 1 < text.size() && text[i + 1] == next; };
            switch (c) {
                case '(': token.kind = Tok::lparen; ++i; break;
                case ')': token.kind = Tok::rparen; ++i; break;
                case '[': token.kind = Tok::lbracket; ++i; break;
                case ']': token.kind = Tok::rbracket; ++i; break;
                case ',': token.kind = Tok::comma; ++i; break;
                case '-': token.kind = Tok::minus; ++i; break;
                case '!':
                    if (two('=')) {
                        token.kind = Tok::ne;
                        i += 2;
                    } else {
                        token.kind = Tok::not_;
                        ++i;
                    }
                    break;
                case '=':
                    if (!two('=')) {
                        return ConditionError{i, "expected '=='"};
                    }
                    token.kind = Tok::eq;
                    i += 2;
                    break;
                case '<':
                    token.kind = two('=') ? Tok::le : Tok::lt;
                    i += two('=') ? std::size_t{2} : std::size_t{1};
                    break;
                case '>':
                    token.kind = two('=') ? Tok::ge : Tok::gt;
                    i += two('=') ? std::size_t{2} : std::size_t{1};
                    break;
                case '&':
                    if (!two('&')) {
                        return ConditionError{i, "expected '&&'"};
                    }
                    token.kind = Tok::and_;
                    i += 2;
                    break;
                case '|':
                    if (!two('|')) {
                        return ConditionError{i, "expected '||'"};
                    }
                    token.kind = Tok::or_;
                    i += 2;
                    break;
                default: return ConditionError{i, std::string("unexpected character '") + c + "'"};
            }
        }
        out.push_back(std::move(token));
    }
    Token end;
    end.kind = Tok::end;
    end.offset = text.size();
    out.push_back(end);
    return out;
}

/// Built-in fields per root; anything else under subject / resource is a custom attribute.
bool builtin_field(Condition::Root root, std::string_view field) noexcept {
    switch (root) {
        case Condition::Root::subject:
            return field == "id" || field == "tenant" || field == "roles" || field == "clearance" || field == "mfa";
        case Condition::Root::resource:
            return field == "type" || field == "id" || field == "tenant" || field == "sensitivity" ||
                   field == "amount" || field == "currency";
        case Condition::Root::approver: return field == "id" || field == "tenant";
        case Condition::Root::env: return field == "now_ms" || field == "hour" || field == "weekday" || field == "channel";
        case Condition::Root::action: return field.empty();
    }
    return false;
}

}  // namespace

class ConditionParser {
public:
    ConditionParser(std::vector<Token> tokens, Condition& out) : tokens_(std::move(tokens)), out_(out) {}

    std::optional<ConditionError> parse() {
        const auto root = expression(0);
        if (!root) {
            return error_;
        }
        if (peek().kind != Tok::end) {
            return ConditionError{peek().offset, "unexpected token after the expression"};
        }
        out_.root_ = *root;
        return std::nullopt;
    }

private:
    using Index = std::optional<std::uint32_t>;

    const Token& peek() const { return tokens_[pos_]; }
    const Token& take() { return tokens_[pos_ < tokens_.size() - 1 ? pos_++ : pos_]; }
    bool accept(Tok kind) {
        if (peek().kind == kind) {
            ++pos_;
            return true;
        }
        return false;
    }
    Index fail(std::size_t offset, std::string message) {
        if (!error_) {
            error_ = ConditionError{offset, std::move(message)};
        }
        return std::nullopt;
    }
    Index add(Condition::Node node) {
        if (out_.nodes_.size() >= kMaxNodes) {
            return fail(peek().offset, "condition is too large");
        }
        out_.nodes_.push_back(std::move(node));
        return static_cast<std::uint32_t>(out_.nodes_.size() - 1);
    }

    Index expression(int depth) { return or_expr(depth); }

    Index or_expr(int depth) {
        Index lhs = and_expr(depth);
        while (lhs && accept(Tok::or_)) {
            const Index rhs = and_expr(depth);
            if (!rhs) {
                return std::nullopt;
            }
            lhs = binary(Condition::Op::or_, *lhs, *rhs);
        }
        return lhs;
    }

    Index and_expr(int depth) {
        Index lhs = unary(depth);
        while (lhs && accept(Tok::and_)) {
            const Index rhs = unary(depth);
            if (!rhs) {
                return std::nullopt;
            }
            lhs = binary(Condition::Op::and_, *lhs, *rhs);
        }
        return lhs;
    }

    Index unary(int depth) {
        if (depth > kMaxDepth) {
            return fail(peek().offset, "condition nests too deeply");
        }
        if (accept(Tok::not_)) {
            const Index operand = unary(depth + 1);
            if (!operand) {
                return std::nullopt;
            }
            Condition::Node node;
            node.kind = Condition::Kind::unary;
            node.op = Condition::Op::not_;
            node.lhs = *operand;
            return add(std::move(node));
        }
        return comparison(depth);
    }

    Index comparison(int depth) {
        const Index lhs = primary(depth);
        if (!lhs) {
            return std::nullopt;
        }
        std::optional<Condition::Op> op;
        switch (peek().kind) {
            case Tok::eq: op = Condition::Op::eq; break;
            case Tok::ne: op = Condition::Op::ne; break;
            case Tok::lt: op = Condition::Op::lt; break;
            case Tok::le: op = Condition::Op::le; break;
            case Tok::gt: op = Condition::Op::gt; break;
            case Tok::ge: op = Condition::Op::ge; break;
            case Tok::ident:
                if (peek().text == "in") {
                    op = Condition::Op::in;
                }
                break;
            default: break;
        }
        if (!op) {
            return lhs;
        }
        ++pos_;
        const Index rhs = primary(depth);
        if (!rhs) {
            return std::nullopt;
        }
        return binary(*op, *lhs, *rhs);
    }

    Index binary(Condition::Op op, std::uint32_t lhs, std::uint32_t rhs) {
        Condition::Node node;
        node.kind = Condition::Kind::binary;
        node.op = op;
        node.lhs = lhs;
        node.rhs = rhs;
        return add(std::move(node));
    }

    Index literal(AttrValue value) {
        Condition::Node node;
        node.kind = Condition::Kind::literal;
        node.literal = std::move(value);
        return add(std::move(node));
    }

    Index number(const Token& token, bool negative) {
        const std::string spelled = negative ? "-" + token.text : token.text;
        const std::optional<Amount> amount = Amount::parse(spelled);
        if (!amount) {
            return fail(token.offset, "number out of range");
        }
        if (amount->scale == 0) {
            return literal(AttrValue{amount->unscaled});
        }
        return literal(AttrValue{*amount});
    }

    std::optional<std::pair<Condition::Root, std::string>> resolve_path(const Token& token) {
        const std::string& name = token.text;
        const std::size_t dot = name.find('.');
        const std::string head = name.substr(0, dot);
        const std::string field = dot == std::string::npos ? std::string() : name.substr(dot + 1);
        Condition::Root root{};
        if (head == "subject") {
            root = Condition::Root::subject;
        } else if (head == "resource") {
            root = Condition::Root::resource;
        } else if (head == "approver") {
            root = Condition::Root::approver;
        } else if (head == "env") {
            root = Condition::Root::env;
        } else if (head == "action") {
            root = Condition::Root::action;
        } else {
            (void)fail(token.offset, "unknown name '" + name + "'");
            return std::nullopt;
        }
        if (root == Condition::Root::action) {
            if (!field.empty()) {
                (void)fail(token.offset, "'action' has no fields");
                return std::nullopt;
            }
            return std::pair{root, field};
        }
        if (field.empty() || field.find('.') != std::string::npos) {
            (void)fail(token.offset, "expected " + head + ".<field>");
            return std::nullopt;
        }
        const bool custom_allowed = root == Condition::Root::subject || root == Condition::Root::resource;
        if (!builtin_field(root, field) && !custom_allowed) {
            (void)fail(token.offset, "unknown field '" + name + "'");
            return std::nullopt;
        }
        return std::pair{root, field};
    }

    Index primary(int depth) {
        if (depth > kMaxDepth) {
            return fail(peek().offset, "condition nests too deeply");
        }
        const Token token = take();
        switch (token.kind) {
            case Tok::lparen: {
                const Index inner = expression(depth + 1);
                if (!inner) {
                    return std::nullopt;
                }
                if (!accept(Tok::rparen)) {
                    return fail(peek().offset, "expected ')'");
                }
                return inner;
            }
            case Tok::lbracket: {
                Condition::Node node;
                node.kind = Condition::Kind::list;
                if (!accept(Tok::rbracket)) {
                    while (true) {
                        const Index item = primary(depth + 1);
                        if (!item) {
                            return std::nullopt;
                        }
                        if (out_.nodes_[*item].kind != Condition::Kind::literal) {
                            return fail(token.offset, "list items must be literals");
                        }
                        node.items.push_back(*item);
                        if (accept(Tok::rbracket)) {
                            break;
                        }
                        if (!accept(Tok::comma)) {
                            return fail(peek().offset, "expected ',' or ']'");
                        }
                    }
                }
                return add(std::move(node));
            }
            case Tok::string: return literal(AttrValue{token.text});
            case Tok::number: return number(token, false);
            case Tok::minus: {
                const Token next = take();
                if (next.kind != Tok::number) {
                    return fail(token.offset, "expected a number after '-'");
                }
                return number(next, true);
            }
            case Tok::ident: break;
            default: return fail(token.offset, "expected a value");
        }
        const std::string& name = token.text;
        if (name == "true" || name == "false") {
            return literal(AttrValue{name == "true"});
        }
        if (name == "null") {
            return literal(AttrValue{});
        }
        if (const std::optional<Sensitivity> level = parse_sensitivity(name)) {
            return literal(AttrValue{static_cast<std::int64_t>(*level)});
        }
        if (name == "has" || name == "starts_with") {
            if (!accept(Tok::lparen)) {
                return fail(peek().offset, "expected '(' after " + name);
            }
            Condition::Node node;
            if (name == "has") {
                const Token path = take();
                if (path.kind != Tok::ident) {
                    return fail(path.offset, "has() takes an attribute path");
                }
                const auto resolved = resolve_path(path);
                if (!resolved) {
                    return std::nullopt;
                }
                node.kind = Condition::Kind::has;
                node.root = resolved->first;
                node.field = resolved->second;
            } else {
                const Index text = expression(depth + 1);
                if (!text) {
                    return std::nullopt;
                }
                if (!accept(Tok::comma)) {
                    return fail(peek().offset, "starts_with() takes two arguments");
                }
                const Index prefix = expression(depth + 1);
                if (!prefix) {
                    return std::nullopt;
                }
                node.kind = Condition::Kind::starts_with;
                node.lhs = *text;
                node.rhs = *prefix;
            }
            if (!accept(Tok::rparen)) {
                return fail(peek().offset, "expected ')'");
            }
            return add(std::move(node));
        }
        if (name == "in") {
            return fail(token.offset, "expected a value before 'in'");
        }
        const auto resolved = resolve_path(token);
        if (!resolved) {
            return std::nullopt;
        }
        Condition::Node node;
        node.kind = Condition::Kind::path;
        node.root = resolved->first;
        node.field = resolved->second;
        return add(std::move(node));
    }

    std::vector<Token> tokens_;
    std::size_t pos_{0};
    Condition& out_;
    std::optional<ConditionError> error_;
};

std::variant<Condition, ConditionError> Condition::compile(std::string_view text) {
    if (text.size() > kMaxConditionBytes) {
        return ConditionError{0, "condition is longer than 4096 bytes"};
    }
    auto tokens = lex(text);
    if (auto* failure = std::get_if<ConditionError>(&tokens)) {
        return *failure;
    }
    Condition condition;
    condition.text_ = std::string(text);
    ConditionParser parser(std::move(std::get<std::vector<Token>>(tokens)), condition);
    if (auto failure = parser.parse()) {
        return *failure;
    }
    return condition;
}

// ---------------------------------------------------------------------------------------------
// Evaluation
// ---------------------------------------------------------------------------------------------

namespace {

struct Evaluated {
    AttrValue value;
    std::string error;
    bool unknown{false};  ///< Three-valued logic for partial resources.
};

Evaluated unknown_value() { return {{}, {}, true}; }

/// Row attributes of a partial resource are unknown; type, id and sensitivity are always known.
bool unknown_field(const Condition::Node& node, const ConditionContext& ctx) noexcept {
    return node.root == Condition::Root::resource && ctx.resource->partial && node.field != "type" &&
           node.field != "id" && node.field != "sensitivity";
}

bool numeric(const AttrValue& v) noexcept {
    return std::holds_alternative<std::int64_t>(v) || std::holds_alternative<Amount>(v);
}

Amount as_amount(const AttrValue& v) noexcept {
    if (const auto* i = std::get_if<std::int64_t>(&v)) {
        return Amount{*i, 0};
    }
    return std::get<Amount>(v);
}

bool equal(const AttrValue& a, const AttrValue& b) noexcept {
    if (numeric(a) && numeric(b)) {
        return compare(as_amount(a), as_amount(b)) == 0;
    }
    return a == b;
}

/// -1 / 0 / 1; nullopt with `error` set for incomparable kinds; nullopt without error when
/// either side is null (the comparison is false).
std::optional<int> order(const AttrValue& a, const AttrValue& b, std::string& error) {
    if (std::holds_alternative<std::monostate>(a) || std::holds_alternative<std::monostate>(b)) {
        return std::nullopt;
    }
    if (numeric(a) && numeric(b)) {
        return compare(as_amount(a), as_amount(b));
    }
    const auto* sa = std::get_if<std::string>(&a);
    const auto* sb = std::get_if<std::string>(&b);
    if (sa != nullptr && sb != nullptr) {
        const int c = sa->compare(*sb);
        return c < 0 ? -1 : (c > 0 ? 1 : 0);
    }
    error = "cannot order " + describe(a) + " and " + describe(b);
    return std::nullopt;
}

AttrValue custom(const Attributes& attributes, const std::string& field) {
    const AttrValue* value = attributes.find(field);
    return value == nullptr ? AttrValue{} : *value;
}

AttrValue text_or_null(const std::string& s) { return s.empty() ? AttrValue{} : AttrValue{s}; }

constexpr std::int64_t kMsPerDay = 86'400'000;

std::int64_t floor_div(std::int64_t a, std::int64_t b) noexcept {
    const std::int64_t q = a / b;
    return (a % b != 0 && ((a < 0) != (b < 0))) ? q - 1 : q;
}

AttrValue resolve(const Condition::Node& node, const ConditionContext& ctx) {
    switch (node.root) {
        case Condition::Root::action: return AttrValue{std::string(ctx.action)};
        case Condition::Root::subject: {
            const Principal& s = *ctx.subject;
            if (node.field == "id") {
                return AttrValue{s.subject};
            }
            if (node.field == "tenant") {
                return AttrValue{s.tenant};
            }
            if (node.field == "roles") {
                return AttrValue{*ctx.effective_roles};
            }
            if (node.field == "clearance") {
                return AttrValue{static_cast<std::int64_t>(s.clearance)};
            }
            if (node.field == "mfa") {
                return AttrValue{s.mfa};
            }
            return custom(s.attributes, node.field);
        }
        case Condition::Root::resource: {
            const Resource& r = *ctx.resource;
            if (node.field == "type") {
                return AttrValue{r.type};
            }
            if (node.field == "id") {
                return AttrValue{r.id};
            }
            if (node.field == "tenant") {
                return r.tenant_scoped ? text_or_null(r.tenant) : AttrValue{};
            }
            if (node.field == "sensitivity") {
                return AttrValue{static_cast<std::int64_t>(r.sensitivity)};
            }
            if (node.field == "amount") {
                return r.amount ? AttrValue{*r.amount} : AttrValue{};
            }
            if (node.field == "currency") {
                return text_or_null(r.currency);
            }
            return custom(r.attributes, node.field);
        }
        case Condition::Root::approver:
            if (ctx.approver == nullptr) {
                return AttrValue{};
            }
            return node.field == "id" ? AttrValue{ctx.approver->subject} : AttrValue{ctx.approver->tenant};
        case Condition::Root::env: {
            const Environment& e = *ctx.env;
            if (node.field == "now_ms") {
                return AttrValue{e.now_ms};
            }
            if (node.field == "hour") {
                return AttrValue{floor_div(e.now_ms - floor_div(e.now_ms, kMsPerDay) * kMsPerDay, 3'600'000)};
            }
            if (node.field == "weekday") {
                const std::int64_t days = floor_div(e.now_ms, kMsPerDay);
                return AttrValue{((days % 7) + 7 + 4) % 7};  // 1970-01-01 was a Thursday.
            }
            return text_or_null(e.channel);
        }
    }
    return AttrValue{};
}

class Evaluator {
public:
    Evaluator(const std::vector<Condition::Node>& nodes, const ConditionContext& ctx) : nodes_(nodes), ctx_(ctx) {}

    Evaluated eval(std::uint32_t index) const {
        const Condition::Node& node = nodes_[index];
        switch (node.kind) {
            case Condition::Kind::literal: return {node.literal, {}};
            case Condition::Kind::path:
                if (unknown_field(node, ctx_)) {
                    return unknown_value();
                }
                return {resolve(node, ctx_), {}};
            case Condition::Kind::has:
                if (unknown_field(node, ctx_)) {
                    return unknown_value();
                }
                return {AttrValue{!std::holds_alternative<std::monostate>(resolve(node, ctx_))}, {}};
            case Condition::Kind::list: {
                StringList items;
                for (const std::uint32_t item : node.items) {
                    const auto* s = std::get_if<std::string>(&nodes_[item].literal);
                    if (s == nullptr) {
                        return {{}, "list values other than strings are only valid on the right of 'in'"};
                    }
                    items.push_back(*s);
                }
                return {AttrValue{std::move(items)}, {}};
            }
            case Condition::Kind::starts_with: {
                const Evaluated text = eval(node.lhs);
                const Evaluated prefix = eval(node.rhs);
                if (!text.error.empty() || !prefix.error.empty()) {
                    return {{}, text.error.empty() ? prefix.error : text.error};
                }
                if (text.unknown || prefix.unknown) {
                    return unknown_value();
                }
                const auto* t = std::get_if<std::string>(&text.value);
                const auto* p = std::get_if<std::string>(&prefix.value);
                if (std::holds_alternative<std::monostate>(text.value)) {
                    return {AttrValue{false}, {}};
                }
                if (t == nullptr || p == nullptr) {
                    return {{}, "starts_with() takes strings"};
                }
                return {AttrValue{t->starts_with(*p)}, {}};
            }
            case Condition::Kind::unary: {
                const Evaluated operand = eval(node.lhs);
                if (!operand.error.empty() || operand.unknown) {
                    return operand;
                }
                const auto* b = std::get_if<bool>(&operand.value);
                if (b == nullptr) {
                    return {{}, "'!' needs a boolean, got " + describe(operand.value)};
                }
                return {AttrValue{!*b}, {}};
            }
            case Condition::Kind::binary: return binary(node);
        }
        return {{}, "invalid condition"};
    }

private:
    Evaluated logical(const Condition::Node& node) const {
        const bool is_and = node.op == Condition::Op::and_;
        const auto as_bool = [&](const Evaluated& e, std::optional<bool>& out) -> std::string {
            if (!e.error.empty()) {
                return e.error;
            }
            if (e.unknown) {
                return {};
            }
            const auto* b = std::get_if<bool>(&e.value);
            if (b == nullptr) {
                return std::string(is_and ? "'&&'" : "'||'") + " needs booleans, got " + describe(e.value);
            }
            out = *b;
            return {};
        };
        std::optional<bool> l;
        if (std::string error = as_bool(eval(node.lhs), l); !error.empty()) {
            return {{}, std::move(error)};
        }
        if (l && *l != is_and) {
            return {AttrValue{*l}, {}};  // Short circuit: false && ..., true || ...
        }
        std::optional<bool> r;
        if (std::string error = as_bool(eval(node.rhs), r); !error.empty()) {
            return {{}, std::move(error)};
        }
        if (r && *r != is_and) {
            return {AttrValue{*r}, {}};  // unknown && false, unknown || true
        }
        if (!l || !r) {
            return unknown_value();
        }
        return {AttrValue{*r}, {}};
    }

    Evaluated membership(const Condition::Node& node) const {
        const Evaluated needle = eval(node.lhs);
        if (!needle.error.empty() || needle.unknown) {
            return needle;
        }
        if (std::holds_alternative<std::monostate>(needle.value)) {
            return {AttrValue{false}, {}};
        }
        const Condition::Node& haystack = nodes_[node.rhs];
        if (haystack.kind == Condition::Kind::list) {
            const bool found = std::any_of(haystack.items.begin(), haystack.items.end(), [&](std::uint32_t item) {
                return equal(needle.value, nodes_[item].literal);
            });
            return {AttrValue{found}, {}};
        }
        const Evaluated list = eval(node.rhs);
        if (!list.error.empty() || list.unknown) {
            return list;
        }
        if (std::holds_alternative<std::monostate>(list.value)) {
            return {AttrValue{false}, {}};
        }
        const auto* items = std::get_if<StringList>(&list.value);
        if (items == nullptr) {
            return {{}, "'in' needs a list on the right, got " + describe(list.value)};
        }
        const auto* s = std::get_if<std::string>(&needle.value);
        if (s == nullptr) {
            return {AttrValue{false}, {}};
        }
        return {AttrValue{std::find(items->begin(), items->end(), *s) != items->end()}, {}};
    }

    Evaluated binary(const Condition::Node& node) const {
        switch (node.op) {
            case Condition::Op::and_:
            case Condition::Op::or_: return logical(node);
            case Condition::Op::in: return membership(node);
            default: break;
        }
        const Evaluated lhs = eval(node.lhs);
        if (!lhs.error.empty()) {
            return lhs;
        }
        const Evaluated rhs = eval(node.rhs);
        if (!rhs.error.empty()) {
            return rhs;
        }
        if (lhs.unknown || rhs.unknown) {
            return unknown_value();
        }
        if (node.op == Condition::Op::eq) {
            return {AttrValue{equal(lhs.value, rhs.value)}, {}};
        }
        if (node.op == Condition::Op::ne) {
            return {AttrValue{!equal(lhs.value, rhs.value)}, {}};
        }
        std::string error;
        const std::optional<int> c = order(lhs.value, rhs.value, error);
        if (!error.empty()) {
            return {{}, std::move(error)};
        }
        if (!c) {
            return {AttrValue{false}, {}};
        }
        switch (node.op) {
            case Condition::Op::lt: return {AttrValue{*c < 0}, {}};
            case Condition::Op::le: return {AttrValue{*c <= 0}, {}};
            case Condition::Op::gt: return {AttrValue{*c > 0}, {}};
            case Condition::Op::ge: return {AttrValue{*c >= 0}, {}};
            default: return {{}, "invalid operator"};
        }
    }

    const std::vector<Condition::Node>& nodes_;
    const ConditionContext& ctx_;
};

}  // namespace

ConditionResult Condition::evaluate(const ConditionContext& context) const {
    const Evaluated result = Evaluator(nodes_, context).eval(root_);
    if (!result.error.empty()) {
        return {false, result.error, false};
    }
    if (result.unknown) {
        return {false, {}, true};
    }
    const auto* b = std::get_if<bool>(&result.value);
    if (b == nullptr) {
        return {false, "condition is not boolean: " + describe(result.value), false};
    }
    return {*b, {}, false};
}

}  // namespace blackbox::policy
