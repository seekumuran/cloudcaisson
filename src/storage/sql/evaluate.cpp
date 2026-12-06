#include "execution.hpp"
#include "plan_walk.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string>
#include <utility>

namespace blackbox::storage::sql::detail {
namespace {

const Value kNull{NullValue{}};

constexpr std::array<std::int64_t, 19> kPow10 = [] {
    std::array<std::int64_t, 19> table{};
    std::int64_t value = 1;
    for (std::size_t i = 0; i < table.size(); ++i) {
        table[i] = value;
        if (i + 1 < table.size()) {
            value *= 10;
        }
    }
    return table;
}();

std::optional<bool> truth(const Value& v) {
    if (const auto* b = std::get_if<bool>(&v)) {
        return *b;
    }
    return std::nullopt;
}

Value from_truth(std::optional<bool> t) { return t ? Value{*t} : kNull; }

[[noreturn]] void out_of_range(const LogicalType& type) {
    raise(SqlErrc::invalid_value, to_string(type) + " out of range");
}

std::int64_t check_integer(std::int64_t value, const LogicalType& type) {
    if (type.id == TypeId::smallint &&
        (value < std::numeric_limits<std::int16_t>::min() || value > std::numeric_limits<std::int16_t>::max())) {
        out_of_range(type);
    }
    if (type.id == TypeId::integer &&
        (value < std::numeric_limits<std::int32_t>::min() || value > std::numeric_limits<std::int32_t>::max())) {
        out_of_range(type);
    }
    return value;
}

Decimal check_decimal(Decimal value, const LogicalType& type) {
    const std::uint32_t precision = type.id == TypeId::decimal ? std::min<std::uint32_t>(type.length, 18) : 18;
    const std::int64_t limit = kPow10[precision];
    if (value.unscaled >= limit || value.unscaled <= -limit) {
        out_of_range(type);
    }
    return value;
}

double check_double(double value, const LogicalType& type) {
    if (!std::isfinite(value)) {
        raise(SqlErrc::invalid_value, "value out of range: overflow");
    }
    if (type.id == TypeId::real) {
        if (std::fabs(value) > static_cast<double>(std::numeric_limits<float>::max())) {
            raise(SqlErrc::invalid_value, "value out of range: overflow");
        }
        return static_cast<double>(static_cast<float>(value));
    }
    return value;
}

std::int64_t round_div_pow10(std::int64_t value, std::uint32_t digits) {
    if (digits == 0) {
        return value;
    }
    if (digits > 18) {
        return 0;
    }
    const std::int64_t factor = kPow10[digits];
    std::int64_t quotient = value / factor;
    const std::int64_t remainder = value % factor;
    const std::int64_t magnitude = remainder < 0 ? -remainder : remainder;
    if (magnitude >= factor - magnitude) {
        quotient += value < 0 ? -1 : 1;
    }
    return quotient;
}

std::int64_t mul_pow10(std::int64_t value, std::uint32_t digits, const LogicalType& type) {
    if (digits > 18) {
        if (value == 0) {
            return 0;
        }
        out_of_range(type);
    }
    std::int64_t result = 0;
    if (__builtin_mul_overflow(value, kPow10[digits], &result)) {
        out_of_range(type);
    }
    return result;
}

Decimal rescale(Decimal value, std::uint32_t scale, const LogicalType& type) {
    if (scale >= value.scale) {
        return Decimal{mul_pow10(value.unscaled, scale - value.scale, type), scale};
    }
    return Decimal{round_div_pow10(value.unscaled, value.scale - scale), scale};
}

double as_double(const Value& v) { return numeric_position(v).value_or(0.0); }

Value arithmetic(BinaryOp op, const Value& a, const Value& b, const LogicalType& result) {
    if (const auto* x = std::get_if<std::int64_t>(&a)) {
        const std::int64_t y = std::get<std::int64_t>(b);
        std::int64_t r = 0;
        bool overflow = false;
        switch (op) {
            case BinaryOp::add: overflow = __builtin_add_overflow(*x, y, &r); break;
            case BinaryOp::subtract: overflow = __builtin_sub_overflow(*x, y, &r); break;
            case BinaryOp::multiply: overflow = __builtin_mul_overflow(*x, y, &r); break;
            case BinaryOp::divide:
                if (y == 0) {
                    raise(SqlErrc::division_by_zero, "division by zero");
                }
                overflow = *x == std::numeric_limits<std::int64_t>::min() && y == -1;
                r = overflow ? 0 : *x / y;
                break;
            case BinaryOp::modulo:
                if (y == 0) {
                    raise(SqlErrc::division_by_zero, "division by zero");
                }
                r = y == -1 ? 0 : *x % y;
                break;
            default: break;
        }
        if (overflow) {
            out_of_range(result);
        }
        return Value{check_integer(r, result)};
    }
    if (const auto* x = std::get_if<Decimal>(&a)) {
        const Decimal& yv = std::get<Decimal>(b);
        const std::uint32_t scale = std::max(x->scale, yv.scale);
        const Decimal l = rescale(*x, scale, result);
        const Decimal r = rescale(yv, scale, result);
        std::int64_t out = 0;
        switch (op) {
            case BinaryOp::add:
                if (__builtin_add_overflow(l.unscaled, r.unscaled, &out)) {
                    out_of_range(result);
                }
                return Value{check_decimal(Decimal{out, scale}, result)};
            case BinaryOp::subtract:
                if (__builtin_sub_overflow(l.unscaled, r.unscaled, &out)) {
                    out_of_range(result);
                }
                return Value{check_decimal(Decimal{out, scale}, result)};
            case BinaryOp::multiply: {
                if (__builtin_mul_overflow(l.unscaled, r.unscaled, &out)) {
                    out_of_range(result);
                }
                const Decimal product{out, scale * 2};
                return Value{check_decimal(rescale(product, result.scale, result), result)};
            }
            case BinaryOp::divide:
                if (r.unscaled == 0) {
                    raise(SqlErrc::division_by_zero, "division by zero");
                }
                return Value{check_double(static_cast<double>(l.unscaled) / static_cast<double>(r.unscaled), result)};
            case BinaryOp::modulo:
                if (r.unscaled == 0) {
                    raise(SqlErrc::division_by_zero, "division by zero");
                }
                return Value{Decimal{l.unscaled % r.unscaled, scale}};
            default: break;
        }
    }
    const double x = as_double(a);
    const double y = as_double(b);
    double r = 0.0;
    switch (op) {
        case BinaryOp::add: r = x + y; break;
        case BinaryOp::subtract: r = x - y; break;
        case BinaryOp::multiply: r = x * y; break;
        case BinaryOp::divide:
            if (y == 0.0) {
                raise(SqlErrc::division_by_zero, "division by zero");
            }
            r = x / y;
            break;
        default: raise(SqlErrc::type_mismatch, "unsupported floating-point operator");
    }
    return Value{check_double(r, result)};
}

std::size_t code_point_length(std::string_view s, std::size_t at) {
    std::size_t length = 1;
    while (at + length < s.size() && (static_cast<unsigned char>(s[at + length]) & 0xC0U) == 0x80U) {
        ++length;
    }
    return length;
}

/// SQL LIKE: % matches any sequence, _ any one character (code point). No escape character.
bool like(std::string_view text, std::string_view pattern) {
    std::size_t t = 0;
    std::size_t p = 0;
    std::size_t star_p = std::string_view::npos;
    std::size_t star_t = 0;
    while (t < text.size()) {
        if (p < pattern.size() && pattern[p] == '%') {
            star_p = ++p;
            star_t = t;
            continue;
        }
        if (p < pattern.size()) {
            const std::size_t tl = code_point_length(text, t);
            const std::size_t pl = code_point_length(pattern, p);
            if (pattern[p] == '_' || text.substr(t, tl) == pattern.substr(p, pl)) {
                t += tl;
                p += pattern[p] == '_' ? 1 : pl;
                continue;
            }
        }
        if (star_p == std::string_view::npos) {
            return false;
        }
        p = star_p;
        star_t += code_point_length(text, star_t);
        t = star_t;
    }
    while (p < pattern.size() && pattern[p] == '%') {
        ++p;
    }
    return p == pattern.size();
}

std::string substring(const std::string& text, std::int64_t start, std::optional<std::int64_t> length) {
    if (length && *length < 0) {
        raise(SqlErrc::invalid_value, "negative substring length not allowed");
    }
    const auto n = static_cast<std::int64_t>(utf8_length(text));
    std::int64_t end = n + 1;
    if (length) {
        // start + length, saturating.
        end = start > std::numeric_limits<std::int64_t>::max() - *length ? n + 1 : start + *length;
    }
    const std::int64_t from = std::max<std::int64_t>(start, 1);
    const std::int64_t to = std::min(end, n + 1);
    if (to <= from) {
        return {};
    }
    std::size_t at = 0;
    std::int64_t position = 1;
    std::size_t begin_byte = text.size();
    std::size_t end_byte = text.size();
    while (at < text.size()) {
        if (position == from) {
            begin_byte = at;
        }
        if (position == to) {
            end_byte = at;
            break;
        }
        at += code_point_length(text, at);
        ++position;
    }
    return text.substr(begin_byte, end_byte - begin_byte);
}

bool plan_correlated(const PhysicalPlan& plan, std::uint32_t level);

bool expr_correlated(const BoundExpr& e, std::uint32_t level) {
    if (const auto* outer = std::get_if<BoundOuterRef>(&e.node); outer && outer->depth > level) {
        return true;
    }
    if (const auto* subquery = std::get_if<BoundSubquery>(&e.node); subquery && subquery->physical) {
        if (plan_correlated(*subquery->physical, level + 1)) {
            return true;
        }
    }
    bool found = false;
    for_each_child(e, [&](const BoundExpr& child) { found = found || expr_correlated(child, level); });
    return found;
}

bool plan_correlated(const PhysicalPlan& plan, std::uint32_t level) {
    bool found = false;
    for_each_physical_expr(plan, [&](const BoundExpr& e) { found = found || expr_correlated(e, level); });
    for_each_physical_input(plan, [&](const PhysicalPlan& input) { found = found || plan_correlated(input, level); });
    return found;
}

class Evaluator {
public:
    explicit Evaluator(ExecutionContext& ctx) : ctx_(ctx) {}

    void eval(const BoundExpr& e, const DataChunk& chunk, const Selection& sel, Column& out) {
        out.assign(chunk.size, kNull);
        if (sel.empty()) {
            return;
        }
        std::visit([&](const auto& node) { run(node, e, chunk, sel, out); }, e.node);
    }

private:
    Column sub(const BoundExpr& e, const DataChunk& chunk, const Selection& sel) {
        Column out;
        eval(e, chunk, sel, out);
        return out;
    }

    void run(const BoundConstant& c, const BoundExpr&, const DataChunk&, const Selection& sel, Column& out) {
        for (const std::uint32_t i : sel) {
            out[i] = c.value;
        }
    }

    void run(const BoundColumnRef& c, const BoundExpr&, const DataChunk& chunk, const Selection& sel, Column& out) {
        const Column& column = chunk.columns.at(c.index);
        for (const std::uint32_t i : sel) {
            out[i] = column[i];
        }
    }

    void run(const BoundOuterRef& o, const BoundExpr&, const DataChunk&, const Selection& sel, Column& out) {
        if (o.depth == 0 || o.depth > ctx_.outer_rows.size()) {
            raise(SqlErrc::storage_failure, "internal error: outer reference without an enclosing row");
        }
        const Value& value = ctx_.outer_rows[ctx_.outer_rows.size() - o.depth]->at(o.index);
        for (const std::uint32_t i : sel) {
            out[i] = value;
        }
    }

    void run(const BoundParameter& p, const BoundExpr&, const DataChunk&, const Selection& sel, Column& out) {
        if (p.index == 0 || p.index > ctx_.parameters.size()) {
            raise(SqlErrc::invalid_value, "no value supplied for parameter $" + std::to_string(p.index));
        }
        for (const std::uint32_t i : sel) {
            out[i] = ctx_.parameters[p.index - 1];
        }
    }

    void run(const BoundUnary& u, const BoundExpr& e, const DataChunk& chunk, const Selection& sel, Column& out) {
        const Column operand = sub(*u.operand, chunk, sel);
        for (const std::uint32_t i : sel) {
            const Value& v = operand[i];
            if (is_null(v)) {
                continue;
            }
            if (u.op == UnaryOp::logical_not) {
                out[i] = Value{!std::get<bool>(v)};
            } else if (u.op == UnaryOp::plus) {
                out[i] = v;
            } else if (const auto* n = std::get_if<std::int64_t>(&v)) {
                if (*n == std::numeric_limits<std::int64_t>::min()) {
                    out_of_range(e.type);
                }
                out[i] = Value{check_integer(-*n, e.type)};
            } else if (const auto* d = std::get_if<Decimal>(&v)) {
                out[i] = Value{Decimal{-d->unscaled, d->scale}};
            } else {
                out[i] = Value{-std::get<double>(v)};
            }
        }
    }

    void run(const BoundBinary& b, const BoundExpr& e, const DataChunk& chunk, const Selection& sel, Column& out) {
        const Column lhs = sub(*b.lhs, chunk, sel);
        const Column rhs = sub(*b.rhs, chunk, sel);
        for (const std::uint32_t i : sel) {
            const Value& l = lhs[i];
            const Value& r = rhs[i];
            if (is_null(l) || is_null(r)) {
                continue;
            }
            switch (b.op) {
                case BinaryOp::eq:
                case BinaryOp::neq:
                case BinaryOp::lt:
                case BinaryOp::lt_eq:
                case BinaryOp::gt:
                case BinaryOp::gt_eq: {
                    const auto order = compare_values(l, r);
                    if (!order) {
                        raise(SqlErrc::type_mismatch, "cannot compare " + format_value(l) + " and " + format_value(r));
                    }
                    const int c = *order;
                    const bool result = b.op == BinaryOp::eq      ? c == 0
                                        : b.op == BinaryOp::neq   ? c != 0
                                        : b.op == BinaryOp::lt    ? c < 0
                                        : b.op == BinaryOp::lt_eq ? c <= 0
                                        : b.op == BinaryOp::gt    ? c > 0
                                                                  : c >= 0;
                    out[i] = Value{result};
                    break;
                }
                case BinaryOp::concat: out[i] = Value{std::get<std::string>(l) + std::get<std::string>(r)}; break;
                default: out[i] = arithmetic(b.op, l, r, e.type); break;
            }
        }
    }

    void run(const BoundLogical& l, const BoundExpr&, const DataChunk& chunk, const Selection& sel, Column& out) {
        const bool is_and = l.op == LogicalOp::logical_and;
        std::vector<Column> operands;
        operands.reserve(l.operands.size());
        for (const BoundExpr& operand : l.operands) {
            operands.push_back(sub(operand, chunk, sel));
        }
        for (const std::uint32_t i : sel) {
            bool saw_null = false;
            std::optional<bool> decided;
            for (const Column& operand : operands) {
                const auto t = truth(operand[i]);
                if (!t) {
                    saw_null = true;
                } else if (*t != is_and) {
                    decided = !is_and;  // FALSE in AND, TRUE in OR
                    break;
                }
            }
            out[i] = decided ? Value{*decided} : (saw_null ? kNull : Value{is_and});
        }
    }

    void run(const BoundIsNull& n, const BoundExpr&, const DataChunk& chunk, const Selection& sel, Column& out) {
        const Column operand = sub(*n.operand, chunk, sel);
        for (const std::uint32_t i : sel) {
            out[i] = Value{is_null(operand[i]) != n.negated};
        }
    }

    static std::optional<bool> negate(std::optional<bool> t, bool negated) {
        if (!t || !negated) {
            return t;
        }
        return !*t;
    }

    void run(const BoundBetween& b, const BoundExpr&, const DataChunk& chunk, const Selection& sel, Column& out) {
        const Column operand = sub(*b.operand, chunk, sel);
        const Column low = sub(*b.low, chunk, sel);
        const Column high = sub(*b.high, chunk, sel);
        for (const std::uint32_t i : sel) {
            const auto above = is_null(operand[i]) || is_null(low[i])
                                   ? std::nullopt
                                   : std::optional<bool>(compare_values(operand[i], low[i]).value_or(0) >= 0);
            const auto below = is_null(operand[i]) || is_null(high[i])
                                   ? std::nullopt
                                   : std::optional<bool>(compare_values(operand[i], high[i]).value_or(0) <= 0);
            std::optional<bool> both;
            if ((above && !*above) || (below && !*below)) {
                both = false;
            } else if (above && below) {
                both = true;
            }
            out[i] = from_truth(negate(both, b.negated));
        }
    }

    void run(const BoundInList& in, const BoundExpr&, const DataChunk& chunk, const Selection& sel, Column& out) {
        const Column operand = sub(*in.operand, chunk, sel);
        std::vector<Column> items;
        for (const BoundExpr& item : in.items) {
            items.push_back(sub(item, chunk, sel));
        }
        for (const std::uint32_t i : sel) {
            if (is_null(operand[i])) {
                continue;
            }
            std::optional<bool> result = false;
            for (const Column& item : items) {
                if (is_null(item[i])) {
                    result = std::nullopt;
                } else if (compare_values(operand[i], item[i]) == 0) {
                    result = true;
                    break;
                }
            }
            out[i] = from_truth(negate(result, in.negated));
        }
    }

    void run(const BoundLike& l, const BoundExpr&, const DataChunk& chunk, const Selection& sel, Column& out) {
        const Column operand = sub(*l.operand, chunk, sel);
        const Column pattern = sub(*l.pattern, chunk, sel);
        for (const std::uint32_t i : sel) {
            if (is_null(operand[i]) || is_null(pattern[i])) {
                continue;
            }
            out[i] = Value{like(std::get<std::string>(operand[i]), std::get<std::string>(pattern[i])) != l.negated};
        }
    }

    void run(const BoundCase& c, const BoundExpr&, const DataChunk& chunk, const Selection& sel, Column& out) {
        Selection remaining = sel;
        Column operand;
        if (c.operand) {
            operand = sub(**c.operand, chunk, sel);
        }
        for (const BoundWhen& when : c.whens) {
            if (remaining.empty()) {
                break;
            }
            const Column condition = sub(*when.condition, chunk, remaining);
            Selection taken;
            Selection rest;
            for (const std::uint32_t i : remaining) {
                bool hit = false;
                if (c.operand) {
                    hit = !is_null(operand[i]) && !is_null(condition[i]) && compare_values(operand[i], condition[i]) == 0;
                } else {
                    hit = is_true(condition[i]);
                }
                (hit ? taken : rest).push_back(i);
            }
            if (!taken.empty()) {
                const Column result = sub(*when.result, chunk, taken);
                for (const std::uint32_t i : taken) {
                    out[i] = result[i];
                }
            }
            remaining = std::move(rest);
        }
        if (c.else_result && !remaining.empty()) {
            const Column result = sub(**c.else_result, chunk, remaining);
            for (const std::uint32_t i : remaining) {
                out[i] = result[i];
            }
        }
    }

    void run(const BoundCast& c, const BoundExpr& e, const DataChunk& chunk, const Selection& sel, Column& out) {
        const Column operand = sub(*c.operand, chunk, sel);
        const CastMode mode = c.implicit ? CastMode::assignment : CastMode::explicit_;
        for (const std::uint32_t i : sel) {
            SqlResult<Value> converted = cast_value(operand[i], c.operand->type, e.type, mode);
            if (!converted) {
                raise(converted.error().code, converted.error().message);
            }
            out[i] = std::move(converted).value();
        }
    }

    void run(const BoundFunction& f, const BoundExpr& e, const DataChunk& chunk, const Selection& sel, Column& out) {
        std::vector<Column> args;
        for (const BoundExpr& arg : f.args) {
            args.push_back(sub(arg, chunk, sel));
        }
        for (const std::uint32_t i : sel) {
            out[i] = apply(f, e, args, i);
        }
    }

    Value apply(const BoundFunction& f, const BoundExpr& e, const std::vector<Column>& args, std::uint32_t i) {
        if (f.function == ScalarFunction::now) {
            return Value{ctx_.now};
        }
        if (f.function == ScalarFunction::coalesce) {
            for (const Column& arg : args) {
                if (!is_null(arg[i])) {
                    return arg[i];
                }
            }
            return kNull;
        }
        if (f.function == ScalarFunction::nullif) {
            if (!is_null(args[0][i]) && !is_null(args[1][i]) && compare_values(args[0][i], args[1][i]) == 0) {
                return kNull;
            }
            return args[0][i];
        }
        for (const Column& arg : args) {
            if (is_null(arg[i])) {
                return kNull;  // Every other function is strict.
            }
        }
        const Value& x = args[0][i];
        switch (f.function) {
            case ScalarFunction::abs:
                if (const auto* n = std::get_if<std::int64_t>(&x)) {
                    if (*n == std::numeric_limits<std::int64_t>::min()) {
                        out_of_range(e.type);
                    }
                    return Value{check_integer(*n < 0 ? -*n : *n, e.type)};
                }
                if (const auto* d = std::get_if<Decimal>(&x)) {
                    return Value{Decimal{d->unscaled < 0 ? -d->unscaled : d->unscaled, d->scale}};
                }
                return Value{std::fabs(std::get<double>(x))};
            case ScalarFunction::round: {
                const std::int64_t digits = args.size() > 1 ? std::get<std::int64_t>(args[1][i]) : 0;
                return round(x, digits, args.size() > 1, e.type);
            }
            case ScalarFunction::lower:
            case ScalarFunction::upper: {
                std::string text = std::get<std::string>(x);
                for (char& c : text) {
                    if (f.function == ScalarFunction::lower && c >= 'A' && c <= 'Z') {
                        c = static_cast<char>(c - 'A' + 'a');
                    } else if (f.function == ScalarFunction::upper && c >= 'a' && c <= 'z') {
                        c = static_cast<char>(c - 'a' + 'A');
                    }
                }
                return Value{std::move(text)};
            }
            case ScalarFunction::trim: {
                const std::string& text = std::get<std::string>(x);
                const std::size_t first = text.find_first_not_of(' ');
                if (first == std::string::npos) {
                    return Value{std::string()};
                }
                return Value{text.substr(first, text.find_last_not_of(' ') - first + 1)};
            }
            case ScalarFunction::length:
                return Value{static_cast<std::int64_t>(utf8_length(std::get<std::string>(x)))};
            case ScalarFunction::octet_length:
                if (const auto* bytes = std::get_if<std::vector<std::uint8_t>>(&x)) {
                    return Value{static_cast<std::int64_t>(bytes->size())};
                }
                return Value{static_cast<std::int64_t>(std::get<std::string>(x).size())};
            case ScalarFunction::substr: {
                std::optional<std::int64_t> length;
                if (args.size() > 2) {
                    length = std::get<std::int64_t>(args[2][i]);
                }
                return Value{substring(std::get<std::string>(x), std::get<std::int64_t>(args[1][i]), length)};
            }
            default: break;
        }
        raise(SqlErrc::unknown_function, "function cannot be evaluated here");
    }

    static Value round(const Value& x, std::int64_t digits, bool explicit_digits, const LogicalType& type) {
        if (const auto* n = std::get_if<std::int64_t>(&x)) {
            if (digits >= 0) {
                return x;
            }
            if (-digits > 18) {
                return Value{std::int64_t{0}};
            }
            const auto places = static_cast<std::uint32_t>(-digits);
            return Value{check_integer(mul_pow10(round_div_pow10(*n, places), places, type), type)};
        }
        if (const auto* d = std::get_if<Decimal>(&x)) {
            if (!explicit_digits) {
                return Value{check_decimal(Decimal{round_div_pow10(d->unscaled, d->scale), 0}, type)};
            }
            if (digits >= static_cast<std::int64_t>(d->scale)) {
                return x;
            }
            const auto drop = static_cast<std::uint32_t>(static_cast<std::int64_t>(d->scale) - digits);
            if (drop > 18) {
                return Value{Decimal{0, d->scale}};
            }
            return Value{check_decimal(Decimal{mul_pow10(round_div_pow10(d->unscaled, drop), drop, type), d->scale}, type)};
        }
        const double factor = std::pow(10.0, static_cast<double>(digits));
        return Value{check_double(std::round(std::get<double>(x) * factor) / factor, type)};
    }

    void run(const BoundAggregate&, const BoundExpr&, const DataChunk&, const Selection&, Column&) {
        raise(SqlErrc::aggregate_misuse, "internal error: aggregate evaluated outside an aggregation");
    }

    void run(const BoundSubquery& s, const BoundExpr&, const DataChunk& chunk, const Selection& sel, Column& out) {
        if (!s.physical) {
            raise(SqlErrc::unsupported, "internal error: subquery has no physical plan");
        }
        Column operand;
        if (s.operand) {
            operand = sub(**s.operand, chunk, sel);
        }
        auto memo = ctx_.correlated.find(&s);
        if (memo == ctx_.correlated.end()) {
            memo = ctx_.correlated.emplace(&s, plan_correlated(*s.physical, 0)).first;
        }
        const bool correlated = memo->second;
        for (const std::uint32_t i : sel) {
            std::vector<Value> row;
            const SubqueryResult* result = nullptr;
            SubqueryResult local;
            if (correlated) {
                row = chunk.row(i);
                ctx_.outer_rows.push_back(&row);
                try {
                    local = execute(s);
                } catch (...) {
                    ctx_.outer_rows.pop_back();
                    throw;
                }
                ctx_.outer_rows.pop_back();
                result = &local;
            } else {
                auto cached = ctx_.subquery_cache.find(&s);
                if (cached == ctx_.subquery_cache.end()) {
                    cached = ctx_.subquery_cache.emplace(&s, execute(s)).first;
                }
                result = &cached->second;
            }
            out[i] = finish(s, *result, s.operand ? operand[i] : kNull);
        }
    }

    SubqueryResult execute(const BoundSubquery& s) {
        // EXISTS needs one row and a scalar subquery two (to detect a cardinality error).
        const std::size_t enough = s.kind == SubqueryKind::exists ? 1
                                   : s.kind == SubqueryKind::scalar ? 2
                                                                    : std::numeric_limits<std::size_t>::max();
        SubqueryResult result;
        std::unique_ptr<Operator> op = build_operator(*s.physical, ctx_);
        op->open();
        DataChunk chunk;
        while (result.rows < enough && op->next(chunk)) {
            for (std::size_t r = 0; r < chunk.size && result.rows < enough; ++r) {
                result.first_column.push_back(chunk.columns.empty() ? kNull : chunk.columns[0][r]);
                ++result.rows;
            }
        }
        op->close();
        return result;
    }

    static Value finish(const BoundSubquery& s, const SubqueryResult& result, const Value& operand) {
        switch (s.kind) {
            case SubqueryKind::exists: return Value{result.rows > 0};
            case SubqueryKind::scalar:
                if (result.rows > 1) {
                    raise(SqlErrc::cardinality_violation, "more than one row returned by a subquery used as an expression");
                }
                return result.rows == 0 ? kNull : result.first_column[0];
            case SubqueryKind::in: break;
        }
        if (result.rows == 0) {
            return Value{s.negated};
        }
        if (is_null(operand)) {
            return kNull;
        }
        std::optional<bool> found = false;
        for (const Value& v : result.first_column) {
            if (is_null(v)) {
                found = std::nullopt;
            } else if (compare_values(operand, v) == 0) {
                found = true;
                break;
            }
        }
        return from_truth(negate(found, s.negated));
    }

    ExecutionContext& ctx_;
};

}  // namespace

std::vector<Value> DataChunk::row(std::size_t i) const {
    std::vector<Value> out;
    out.reserve(columns.size());
    for (const Column& column : columns) {
        out.push_back(column[i]);
    }
    return out;
}

void DataChunk::append(std::vector<Value> row) {
    for (std::size_t c = 0; c < columns.size(); ++c) {
        columns[c].push_back(std::move(row[c]));
    }
    ++size;
}

void DataChunk::keep(const Selection& selection) {
    for (Column& column : columns) {
        Column kept;
        kept.reserve(selection.size());
        for (const std::uint32_t i : selection) {
            kept.push_back(std::move(column[i]));
        }
        column = std::move(kept);
    }
    if (!row_keys.empty()) {
        std::vector<std::string> kept;
        for (const std::uint32_t i : selection) {
            kept.push_back(std::move(row_keys[i]));
        }
        row_keys = std::move(kept);
    }
    size = selection.size();
}

Selection all_rows(std::size_t size) {
    Selection selection(size);
    for (std::size_t i = 0; i < size; ++i) {
        selection[i] = static_cast<std::uint32_t>(i);
    }
    return selection;
}

void evaluate(const BoundExpr& e, const DataChunk& chunk, const Selection& selection, Column& out,
              ExecutionContext& ctx) {
    Evaluator(ctx).eval(e, chunk, selection, out);
}

Column evaluate_all(const BoundExpr& e, const DataChunk& chunk, ExecutionContext& ctx) {
    Column out;
    evaluate(e, chunk, all_rows(chunk.size), out, ctx);
    return out;
}

Value evaluate_scalar(const BoundExpr& e, ExecutionContext& ctx) {
    DataChunk single;
    single.size = 1;
    Column out;
    evaluate(e, single, Selection{0}, out, ctx);
    return out[0];
}

std::vector<std::vector<Value>> run_plan(const PhysicalPlan& plan, ExecutionContext& ctx) {
    std::unique_ptr<Operator> op = build_operator(plan, ctx);
    op->open();
    std::vector<std::vector<Value>> rows;
    DataChunk chunk;
    while (op->next(chunk)) {
        for (std::size_t r = 0; r < chunk.size; ++r) {
            rows.push_back(chunk.row(r));
        }
    }
    op->close();
    return rows;
}

}  // namespace blackbox::storage::sql::detail
