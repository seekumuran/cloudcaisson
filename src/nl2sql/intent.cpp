#include "blackbox/nl2sql/intent.hpp"

#include "blackbox/contracts/document.hpp"
#include "text.hpp"

#include <algorithm>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>

namespace blackbox::nl2sql {

std::string_view to_string(Errc code) noexcept {
    switch (code) {
        case Errc::mutation_blocked: return "mutation_blocked";
        case Errc::not_understood: return "not_understood";
        case Errc::invalid_intent: return "invalid_intent";
        case Errc::unknown_entity: return "unknown_entity";
        case Errc::ambiguous_entity: return "ambiguous_entity";
        case Errc::unknown_field: return "unknown_field";
        case Errc::ambiguous_field: return "ambiguous_field";
        case Errc::no_join_path: return "no_join_path";
        case Errc::ambiguous_join_path: return "ambiguous_join_path";
        case Errc::type_mismatch: return "type_mismatch";
        case Errc::invalid_value: return "invalid_value";
        case Errc::limit_exceeded: return "limit_exceeded";
        case Errc::table_not_permitted: return "table_not_permitted";
        case Errc::column_denied: return "column_denied";
        case Errc::invalid_policy: return "invalid_policy";
        case Errc::catalog_validation_failed: return "catalog_validation_failed";
        case Errc::stale_catalog: return "stale_catalog";
        case Errc::unsupported: return "unsupported";
        case Errc::execution_failed: return "execution_failed";
    }
    return "unknown";
}

std::string_view to_string(Aggregate aggregate) noexcept {
    switch (aggregate) {
        case Aggregate::count: return "count";
        case Aggregate::count_distinct: return "count_distinct";
        case Aggregate::sum: return "sum";
        case Aggregate::avg: return "avg";
        case Aggregate::min: return "min";
        case Aggregate::max: return "max";
    }
    return "unknown";
}

std::string_view to_string(CompareOp op) noexcept {
    switch (op) {
        case CompareOp::eq: return "eq";
        case CompareOp::ne: return "ne";
        case CompareOp::lt: return "lt";
        case CompareOp::le: return "le";
        case CompareOp::gt: return "gt";
        case CompareOp::ge: return "ge";
        case CompareOp::between: return "between";
        case CompareOp::in: return "in";
        case CompareOp::not_in: return "not_in";
        case CompareOp::contains: return "contains";
        case CompareOp::starts_with: return "starts_with";
        case CompareOp::ends_with: return "ends_with";
        case CompareOp::is_null: return "is_null";
        case CompareOp::is_not_null: return "is_not_null";
    }
    return "unknown";
}

namespace {

using contracts::Node;
using contracts::NodeKind;

struct IntentFailure {
    Diagnostic diagnostic;
};

Span span_of(const Node& node) { return Span{node.location().offset, 0}; }

[[noreturn]] void fail(Errc code, const Node& at, std::string message) {
    throw IntentFailure{Diagnostic{code, std::move(message), span_of(at)}};
}

void only_keys(const Node& mapping, const std::string& where, std::initializer_list<std::string_view> allowed) {
    for (const contracts::Member& member : mapping.members()) {
        if (std::find(allowed.begin(), allowed.end(), member.key) == allowed.end()) {
            fail(Errc::invalid_intent, member.value, where + ": unknown key \"" + member.key + "\"");
        }
    }
}

// Returns `node` itself (it outlives the call); `where` only labels the error. A string_view
// label means a temporary label (path + ".x") binds to no reference parameter, so GCC's
// -Wdangling-reference heuristic has nothing to flag at the call sites.
const Node& expect(const Node& node, NodeKind kind, std::string_view where) {
    if (!node.is(kind)) {
        fail(Errc::invalid_intent, node, std::string(where) + ": expected " + std::string(contracts::to_string(kind)));
    }
    return node;
}

Phrase phrase(const Node& node, const std::string& where) {
    const std::string text = detail::normalize_phrase(expect(node, NodeKind::string, where).as_string());
    if (text.empty()) {
        fail(Errc::invalid_intent, node, where + ": empty name");
    }
    return Phrase{text, span_of(node)};
}

std::vector<Phrase> phrases(const Node& node, const std::string& where) {
    std::vector<Phrase> out;
    for (const Node& item : expect(node, NodeKind::sequence, where).items()) {
        out.push_back(phrase(item, where));
    }
    return out;
}

std::uint64_t unsigned_integer(const Node& node, const std::string& where) {
    if (!node.is(NodeKind::integer) || node.as_integer() < 0) {
        fail(Errc::invalid_intent, node, where + ": expected a non-negative integer");
    }
    return static_cast<std::uint64_t>(node.as_integer());
}

IntentValue value(const Node& node, const std::string& where) {
    switch (node.kind()) {
        case NodeKind::string: return IntentValue{node.as_string(), true, span_of(node)};
        case NodeKind::integer: return IntentValue{std::to_string(node.as_integer()), true, span_of(node)};
        case NodeKind::boolean: return IntentValue{node.as_bool() ? "true" : "false", true, span_of(node)};
        case NodeKind::floating:
            // Binary floating point is not an exact decimal: amounts must be given as strings.
            fail(Errc::invalid_intent, node, where + ": give decimal values as strings, e.g. \"12.50\"");
        default: fail(Errc::invalid_intent, node, where + ": expected a string, integer or boolean");
    }
}

std::optional<Aggregate> aggregate_named(std::string_view name) {
    for (const Aggregate a : {Aggregate::count, Aggregate::count_distinct, Aggregate::sum, Aggregate::avg,
                              Aggregate::min, Aggregate::max}) {
        if (to_string(a) == name) {
            return a;
        }
    }
    return std::nullopt;
}

std::optional<CompareOp> op_named(std::string_view name) {
    for (int i = 0; i <= static_cast<int>(CompareOp::is_not_null); ++i) {
        const auto op = static_cast<CompareOp>(i);
        if (to_string(op) == name) {
            return op;
        }
    }
    return std::nullopt;
}

std::optional<TimeUnit> unit_named(std::string_view name) {
    if (name == "day") {
        return TimeUnit::day;
    }
    if (name == "week") {
        return TimeUnit::week;
    }
    if (name == "month") {
        return TimeUnit::month;
    }
    if (name == "year") {
        return TimeUnit::year;
    }
    return std::nullopt;
}

/// How many values each operator takes: exact count, or 0 meaning "one or more".
std::optional<std::size_t> arity(CompareOp op) {
    switch (op) {
        case CompareOp::is_null:
        case CompareOp::is_not_null: return std::size_t{0};
        case CompareOp::between: return std::size_t{2};
        case CompareOp::in:
        case CompareOp::not_in: return std::nullopt;
        default: return std::size_t{1};
    }
}

Intent parse_root(const Node& root) {
    expect(root, NodeKind::mapping, "intent");
    only_keys(root, "intent",
              {"operation", "entity", "fields", "measures", "group_by", "filters", "time", "sort", "limit", "distinct"});
    const Node* operation = root.find("operation");
    if (operation == nullptr) {
        fail(Errc::invalid_intent, root, "intent: \"operation\" is required (it must be \"read\")");
    }
    const std::string& op = expect(*operation, NodeKind::string, "operation").as_string();
    if (op != "read") {
        fail(Errc::mutation_blocked, *operation,
             "operation \"" + op + "\" is refused: this compiler only produces read-only queries");
    }
    Intent intent;
    if (const Node* entity = root.find("entity")) {
        intent.entity = phrase(*entity, "entity");
    }
    if (const Node* fields = root.find("fields")) {
        intent.fields = phrases(*fields, "fields");
    }
    if (const Node* group = root.find("group_by")) {
        intent.group_by = phrases(*group, "group_by");
    }
    if (const Node* measures = root.find("measures")) {
        for (const Node& m : expect(*measures, NodeKind::sequence, "measures").items()) {
            expect(m, NodeKind::mapping, "measures[]");
            only_keys(m, "measures[]", {"aggregate", "field"});
            const Node* agg = m.find("aggregate");
            if (agg == nullptr) {
                fail(Errc::invalid_intent, m, "measures[]: \"aggregate\" is required");
            }
            const auto aggregate = aggregate_named(expect(*agg, NodeKind::string, "aggregate").as_string());
            if (!aggregate) {
                fail(Errc::invalid_intent, *agg, "unknown aggregate \"" + agg->as_string() + "\"");
            }
            Measure measure;
            measure.aggregate = *aggregate;
            measure.span = span_of(m);
            if (const Node* field = m.find("field")) {
                measure.field = phrase(*field, "measures[].field");
            } else if (*aggregate != Aggregate::count) {
                fail(Errc::invalid_intent, m, std::string(to_string(*aggregate)) + " needs a \"field\"");
            }
            intent.measures.push_back(std::move(measure));
        }
    }
    if (const Node* filters = root.find("filters")) {
        for (const Node& f : expect(*filters, NodeKind::sequence, "filters").items()) {
            expect(f, NodeKind::mapping, "filters[]");
            only_keys(f, "filters[]", {"field", "op", "values"});
            const Node* field = f.find("field");
            const Node* opnode = f.find("op");
            if (field == nullptr || opnode == nullptr) {
                fail(Errc::invalid_intent, f, "filters[]: \"field\" and \"op\" are required");
            }
            const auto cmp = op_named(expect(*opnode, NodeKind::string, "op").as_string());
            if (!cmp) {
                fail(Errc::invalid_intent, *opnode, "unknown operator \"" + opnode->as_string() + "\"");
            }
            Filter filter;
            filter.field = phrase(*field, "filters[].field");
            filter.op = *cmp;
            filter.span = span_of(f);
            if (const Node* values = f.find("values")) {
                for (const Node& v : expect(*values, NodeKind::sequence, "values").items()) {
                    filter.values.push_back(value(v, "values[]"));
                }
            }
            const std::optional<std::size_t> needed = arity(*cmp);
            if ((needed && filter.values.size() != *needed) || (!needed && filter.values.empty())) {
                fail(Errc::invalid_intent, f, "operator " + opnode->as_string() + " takes " +
                                                  (needed ? std::to_string(*needed) : std::string("one or more")) +
                                                  " value(s)");
            }
            intent.filters.push_back(std::move(filter));
        }
    }
    if (const Node* time = root.find("time")) {
        expect(*time, NodeKind::mapping, "time");
        only_keys(*time, "time", {"range", "count", "unit", "from", "to", "field"});
        const Node* range = time->find("range");
        if (range == nullptr) {
            fail(Errc::invalid_intent, *time, "time: \"range\" is required");
        }
        static constexpr std::pair<std::string_view, TimeRange::Kind> kKinds[] = {
            {"last", TimeRange::Kind::last},     {"this", TimeRange::Kind::this_},   {"previous", TimeRange::Kind::previous},
            {"today", TimeRange::Kind::today},   {"yesterday", TimeRange::Kind::yesterday},
            {"since", TimeRange::Kind::since},   {"before", TimeRange::Kind::before}, {"after", TimeRange::Kind::after},
            {"on", TimeRange::Kind::on},         {"between", TimeRange::Kind::between}, {"year", TimeRange::Kind::year},
        };
        const std::string& name = expect(*range, NodeKind::string, "time.range").as_string();
        const auto kind = std::find_if(std::begin(kKinds), std::end(kKinds), [&](const auto& k) { return k.first == name; });
        if (kind == std::end(kKinds)) {
            fail(Errc::invalid_intent, *range, "unknown time range \"" + name + "\"");
        }
        TimeRange t;
        t.kind = kind->second;
        t.span = span_of(*time);
        if (const Node* count = time->find("count")) {
            const std::uint64_t n = unsigned_integer(*count, "time.count");
            if (n == 0 || n > 100000) {
                fail(Errc::invalid_intent, *count, "time.count must be 1..100000");
            }
            t.count = static_cast<std::uint32_t>(n);
        }
        if (const Node* unit = time->find("unit")) {
            const auto u = unit_named(expect(*unit, NodeKind::string, "time.unit").as_string());
            if (!u) {
                fail(Errc::invalid_intent, *unit, "time.unit must be day, week, month or year");
            }
            t.unit = *u;
        }
        if (const Node* from = time->find("from")) {
            t.from = expect(*from, NodeKind::string, "time.from").as_string();
        }
        if (const Node* to = time->find("to")) {
            t.to = expect(*to, NodeKind::string, "time.to").as_string();
        }
        if (const Node* field = time->find("field")) {
            t.field = phrase(*field, "time.field");
        }
        intent.time = std::move(t);
    }
    if (const Node* sort = root.find("sort")) {
        for (const Node& s : expect(*sort, NodeKind::sequence, "sort").items()) {
            expect(s, NodeKind::mapping, "sort[]");
            only_keys(s, "sort[]", {"field", "measure", "descending"});
            Sort key;
            const Node* field = s.find("field");
            const Node* measure = s.find("measure");
            if ((field == nullptr) == (measure == nullptr)) {
                fail(Errc::invalid_intent, s, "sort[]: give exactly one of \"field\" or \"measure\"");
            }
            if (field != nullptr) {
                key.field = phrase(*field, "sort[].field");
            } else {
                key.measure = unsigned_integer(*measure, "sort[].measure");
            }
            if (const Node* desc = s.find("descending")) {
                key.descending = expect(*desc, NodeKind::boolean, "sort[].descending").as_bool();
            }
            intent.sort.push_back(std::move(key));
        }
    }
    if (const Node* limit = root.find("limit")) {
        intent.limit = unsigned_integer(*limit, "limit");
    }
    if (const Node* distinct = root.find("distinct")) {
        intent.distinct = expect(*distinct, NodeKind::boolean, "distinct").as_bool();
    }
    return intent;
}

}  // namespace

Result<Intent> parse_intent_json(std::string_view json) {
    contracts::DocumentResult document = contracts::parse_json(json);
    if (!document.root) {
        Diagnostic d{Errc::invalid_intent, "intent is not valid JSON", {}};
        if (!document.diagnostics.empty()) {
            d.message += ": " + document.diagnostics.front().message;
            d.span.offset = document.diagnostics.front().location.offset;
        }
        return d;
    }
    try {
        return parse_root(*document.root);
    } catch (IntentFailure& failure) {
        return std::move(failure.diagnostic);
    }
}

std::string to_string(const Intent& intent) {
    std::string out = "intent{";
    const auto list = [&](std::string_view name, const std::vector<Phrase>& items) {
        if (items.empty()) {
            return;
        }
        out += " " + std::string(name) + "=[";
        for (std::size_t i = 0; i < items.size(); ++i) {
            out += (i == 0 ? "" : ", ") + items[i].text;
        }
        out += "]";
    };
    if (intent.entity) {
        out += " entity=" + intent.entity->text;
    }
    list("fields", intent.fields);
    if (!intent.measures.empty()) {
        out += " measures=[";
        for (std::size_t i = 0; i < intent.measures.size(); ++i) {
            const Measure& m = intent.measures[i];
            out += (i == 0 ? "" : ", ") + std::string(to_string(m.aggregate)) + "(" + (m.field ? m.field->text : "*") + ")";
        }
        out += "]";
    }
    list("group_by", intent.group_by);
    for (const Filter& f : intent.filters) {
        out += " filter=" + f.field.text + " " + std::string(to_string(f.op));
        for (const IntentValue& v : f.values) {
            out += v.exact ? " '" + v.text + "'" : " " + v.text;
        }
    }
    if (intent.time) {
        static constexpr std::string_view kKinds[] = {"last", "this", "previous", "today", "yesterday", "since",
                                                      "before", "after", "on", "between", "year"};
        static constexpr std::string_view kUnits[] = {"day", "week", "month", "year"};
        const TimeRange& t = *intent.time;
        out += " time=" + std::string(kKinds[static_cast<std::size_t>(t.kind)]) + "(" + std::to_string(t.count) + " " +
               std::string(kUnits[static_cast<std::size_t>(t.unit)]) + (t.from.empty() ? "" : " from " + t.from) +
               (t.to.empty() ? "" : " to " + t.to) + (t.field ? " on " + t.field->text : "") + ")";
    }
    for (const Sort& s : intent.sort) {
        out += " sort=" + (s.field ? s.field->text : s.by_time ? std::string("@time") : "#" + std::to_string(s.measure.value_or(0))) +
               (s.descending ? " desc" : " asc");
    }
    if (intent.limit) {
        out += " limit=" + std::to_string(*intent.limit);
    }
    if (intent.distinct) {
        out += " distinct";
    }
    return out + " }";
}

}  // namespace blackbox::nl2sql
