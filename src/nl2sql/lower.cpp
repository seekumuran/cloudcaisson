// Intent -> IR: name resolution, join paths, typing and value conversion against the live
// catalog. Every ambiguity is reported with its candidates; nothing is guessed.

#include "blackbox/nl2sql/compiler.hpp"

#include "semantic.hpp"
#include "text.hpp"

#include <algorithm>
#include <map>
#include <set>

namespace blackbox::nl2sql {

namespace sql = storage::sql;

namespace {

struct LowerFailure {
    Diagnostic diagnostic;
};

[[noreturn]] void fail(Errc code, Span span, std::string message) {
    throw LowerFailure{Diagnostic{code, std::move(message), span}};
}

// ------------------------------------------------------------------------------- calendar

constexpr std::int64_t kMicrosPerDay = 86'400'000'000;

/// Days since 1970-01-01 of a proleptic Gregorian date (Howard Hinnant's algorithm).
std::int64_t days_from_civil(std::int64_t y, unsigned m, unsigned d) noexcept {
    y -= m <= 2 ? 1 : 0;
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const auto yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? static_cast<unsigned>(-3) : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

struct Civil {
    std::int64_t year;
    unsigned month;
    unsigned day;
};

Civil civil_from_days(std::int64_t z) noexcept {
    z += 719468;
    const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const auto doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned d = doy - (153 * mp + 2) / 5 + 1;
    const unsigned m = mp < 10 ? mp + 3 : mp - 9;
    return Civil{static_cast<std::int64_t>(yoe) + era * 400 + (m <= 2 ? 1 : 0), m, d};
}

unsigned days_in_month(std::int64_t y, unsigned m) noexcept {
    static constexpr unsigned kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    return m == 2 && leap ? 29 : kDays[m - 1];
}

/// `day` shifted by `months` calendar months, clamping the day of month (Mar 31 - 1 month = Feb 28/29).
std::int64_t add_months(std::int64_t day, std::int64_t months) noexcept {
    const Civil c = civil_from_days(day);
    std::int64_t index = c.year * 12 + static_cast<std::int64_t>(c.month) - 1 + months;
    const std::int64_t y = index >= 0 ? index / 12 : (index - 11) / 12;
    const auto m = static_cast<unsigned>(index - y * 12 + 1);
    return days_from_civil(y, m, std::min(c.day, days_in_month(y, m)));
}

std::int64_t floor_div(std::int64_t a, std::int64_t b) noexcept {
    const std::int64_t q = a / b;
    return (a % b != 0 && ((a < 0) != (b < 0))) ? q - 1 : q;
}

std::int64_t parse_day(const std::string& text, Span span) {
    const std::optional<sql::Date> date = sql::parse_date(text);
    if (!date) {
        fail(Errc::invalid_value, span, "'" + text + "' is not a valid YYYY-MM-DD date");
    }
    return date->days;
}

/// Start of the period containing `day` (weeks start on Monday, ISO 8601).
std::int64_t period_start(std::int64_t day, TimeUnit unit) noexcept {
    const Civil c = civil_from_days(day);
    switch (unit) {
        case TimeUnit::day: return day;
        // 1970-01-01 was a Thursday: (day + 3) mod 7 counts days since Monday.
        case TimeUnit::week: return day - (((day + 3) % 7) + 7) % 7;
        case TimeUnit::month: return days_from_civil(c.year, c.month, 1);
        case TimeUnit::year: return days_from_civil(c.year, 1, 1);
    }
    return day;
}

std::int64_t shift(std::int64_t day, TimeUnit unit, std::int64_t n) noexcept {
    switch (unit) {
        case TimeUnit::day: return day + n;
        case TimeUnit::week: return day + 7 * n;
        case TimeUnit::month: return add_months(day, n);
        case TimeUnit::year: return add_months(day, 12 * n);
    }
    return day;
}

// ---------------------------------------------------------------------------------- joins

struct Edge {
    sql::TableId from{0};
    std::size_t fk{0};
    auto operator<=>(const Edge&) const = default;
};
using Path = std::vector<Edge>;

class Lowering {
public:
    Lowering(const SemanticModel& model, const CompilerOptions& options, sql::Timestamp now)
        : model_(model), options_(options), now_(now) {}

    IrQuery run(const Intent& intent) {
        ir_.catalog_version = model_.version();
        base_ = choose_base(intent);
        const auto base_schema = model_.table(base_);
        ir_.sources.push_back(IrSource{base_schema->name, "t0", base_});
        sources_[Path{}] = 0;

        for (const Measure& m : intent.measures) {
            measure(m);
        }
        std::vector<Phrase> outputs = intent.fields;
        if (!intent.group_by.empty()) {
            if (intent.measures.empty()) {
                fail(Errc::unsupported, intent.group_by.front().span,
                     "grouping by '" + intent.group_by.front().text +
                         "' needs something to compute per group (count, total, average, ...)");
            }
            outputs.insert(outputs.end(), intent.group_by.begin(), intent.group_by.end());
        }
        std::set<std::pair<std::uint32_t, std::uint32_t>> seen;
        for (const Phrase& p : outputs) {
            const IrColumn column = resolve(p);
            if (seen.insert({column.source, column.column}).second) {
                ir_.outputs.push_back(IrOutput{column, {}});
            }
        }
        label_outputs();
        ir_.all_columns = ir_.outputs.empty() && ir_.measures.empty();
        for (const Filter& f : intent.filters) {
            filter(f);
        }
        if (intent.time) {
            time(*intent.time);
        }
        for (const Sort& s : intent.sort) {
            order(s);
        }
        if (intent.limit) {
            if (*intent.limit == 0) {
                fail(Errc::invalid_value, {}, "a row limit must be at least 1");
            }
            if (*intent.limit > options_.max_limit) {
                fail(Errc::limit_exceeded, {},
                     "at most " + std::to_string(options_.max_limit) + " rows may be requested, not " +
                         std::to_string(*intent.limit));
            }
            ir_.limit = *intent.limit;
        } else {
            ir_.limit = options_.default_limit;
        }
        ir_.distinct = intent.distinct;
        return std::move(ir_);
    }

private:
    // ------------------------------------------------------------------------- base table

    static void collect(const Intent& intent, std::vector<Phrase>& out) {
        out.insert(out.end(), intent.fields.begin(), intent.fields.end());
        out.insert(out.end(), intent.group_by.begin(), intent.group_by.end());
        for (const Measure& m : intent.measures) {
            if (m.field) {
                out.push_back(*m.field);
            }
        }
        for (const Filter& f : intent.filters) {
            out.push_back(f.field);
        }
        for (const Sort& s : intent.sort) {
            if (s.field) {
                out.push_back(*s.field);
            }
        }
        if (intent.time && intent.time->field) {
            out.push_back(*intent.time->field);
        }
    }

    sql::TableId choose_base(const Intent& intent) {
        if (intent.entity) {
            const std::vector<sql::TableId> tables = model_.tables_for(intent.entity->text);
            if (tables.empty()) {
                fail(Errc::unknown_entity, intent.entity->span, "no table is called '" + intent.entity->text + "'");
            }
            if (tables.size() > 1) {
                std::string names;
                for (const sql::TableId id : tables) {
                    names += (names.empty() ? "" : ", ") + model_.table(id)->name;
                }
                fail(Errc::ambiguous_entity, intent.entity->span,
                     "'" + intent.entity->text + "' could mean any of: " + names);
            }
            return tables.front();
        }
        std::vector<Phrase> phrases;
        collect(intent, phrases);
        if (phrases.empty()) {
            fail(Errc::unknown_entity, {}, "the question does not name anything to query");
        }
        // Every table from which all phrases resolve; prefer the one that owns the most of them.
        std::vector<std::pair<std::size_t, sql::TableId>> fits;
        for (const sql::TableId table : model_.table_ids()) {
            std::size_t direct = 0;
            bool all = true;
            for (const Phrase& p : phrases) {
                const auto options = paths(p, table);
                if (options.size() != 1) {
                    all = false;
                    break;
                }
                if (options.front().second.empty()) {
                    ++direct;
                }
            }
            if (all) {
                fits.emplace_back(direct, table);
            }
        }
        if (fits.empty()) {
            std::string list;
            for (const Phrase& p : phrases) {
                list += (list.empty() ? "'" : ", '") + p.text + "'";
            }
            fail(Errc::unknown_entity, phrases.front().span,
                 "no single table relates " + list + "; name the entity to query");
        }
        std::sort(fits.begin(), fits.end(), [](const auto& a, const auto& b) {
            return a.first != b.first ? a.first > b.first : a.second < b.second;
        });
        if (fits.size() > 1 && fits[0].first == fits[1].first) {
            fail(Errc::ambiguous_entity, phrases.front().span,
                 "both " + model_.table(fits[0].second)->name + " and " + model_.table(fits[1].second)->name +
                     " fit the question; name the entity to query");
        }
        return fits.front().second;
    }

    /// Every simple many-to-one FK path from `from` to `to` (at most max_join_depth edges).
    void walk(sql::TableId at, sql::TableId to, Path& path, std::set<sql::TableId>& visited,
              std::vector<Path>& out) const {
        if (at == to && !path.empty()) {
            out.push_back(path);
            return;
        }
        if (path.size() >= options_.max_join_depth) {
            return;
        }
        const auto schema = model_.table(at);
        for (std::size_t k = 0; k < schema->foreign_keys.size(); ++k) {
            const sql::TableId next = schema->foreign_keys[k].referenced_table;
            if (visited.count(next) != 0 || !model_.table(next)) {
                continue;
            }
            path.push_back(Edge{at, k});
            visited.insert(next);
            walk(next, to, path, visited, out);
            visited.erase(next);
            path.pop_back();
        }
    }

    /// The (column, path) readings of a phrase from `base`: direct columns win outright.
    std::vector<std::pair<ColumnKey, Path>> paths(const Phrase& p, sql::TableId base) const {
        std::vector<std::pair<ColumnKey, Path>> out;
        for (const ColumnKey& key : model_.columns_for(p.text)) {
            if (key.table == base) {
                return {{key, Path{}}};
            }
        }
        for (const ColumnKey& key : model_.columns_for(p.text)) {
            std::vector<Path> found;
            Path path;
            std::set<sql::TableId> visited{base};
            walk(base, key.table, path, visited, found);
            for (Path& f : found) {
                out.emplace_back(key, std::move(f));
            }
        }
        return out;
    }

    IrColumn resolve(const Phrase& p) {
        const std::vector<ColumnKey> candidates = model_.columns_for(p.text);
        if (candidates.empty()) {
            fail(Errc::unknown_field, p.span, "no field is called '" + p.text + "'");
        }
        const auto options = paths(p, base_);
        const std::string base_name = model_.table(base_)->name;
        if (options.empty()) {
            std::string where;
            for (const ColumnKey& key : candidates) {
                where += (where.empty() ? "" : ", ") + model_.describe(key);
            }
            fail(Errc::no_join_path, p.span,
                 "'" + p.text + "' (" + where + ") is not reachable from " + base_name +
                     ": joins follow foreign keys to a single related row, so totals are never multiplied");
        }
        if (options.size() > 1) {
            const bool same_column = std::all_of(options.begin(), options.end(),
                                                 [&](const auto& o) { return o.first == options.front().first; });
            std::string list;
            for (const auto& [key, path] : options) {
                std::string via;
                for (const Edge& e : path) {
                    const auto from = model_.table(e.from);
                    const auto& fk = from->foreign_keys[e.fk];
                    via += (via.empty() ? " via " : " then ") + from->name + "." + from->columns[fk.columns.front()].name;
                }
                list += (list.empty() ? "" : "; ") + model_.describe(key) + via;
            }
            fail(same_column ? Errc::ambiguous_join_path : Errc::ambiguous_field, p.span,
                 "'" + p.text + "' is ambiguous: " + list);
        }
        const auto& [key, path] = options.front();
        const std::uint32_t source = source_for(path);
        const auto table = model_.table(key.table);
        return IrColumn{source, key.column, table->columns[key.column].name, table->columns[key.column].type};
    }

    std::uint32_t source_for(const Path& path) {
        Path prefix;
        std::uint32_t at = 0;
        for (const Edge& e : path) {
            prefix.push_back(e);
            const auto found = sources_.find(prefix);
            if (found != sources_.end()) {
                at = found->second;
                continue;
            }
            const auto from = model_.table(e.from);
            const sql::ForeignKeySchema& fk = from->foreign_keys[e.fk];
            const auto to = model_.table(fk.referenced_table);
            const auto index = static_cast<std::uint32_t>(ir_.sources.size());
            ir_.sources.push_back(IrSource{to->name, "t" + std::to_string(index), to->id});
            IrJoin join;
            join.from = at;
            join.to = index;
            join.from_columns = fk.columns;
            join.to_columns = fk.referenced_columns;
            join.left = std::any_of(fk.columns.begin(), fk.columns.end(),
                                    [&](std::uint32_t c) { return from->columns[c].nullable; });
            // Anything reached through a LEFT join may be missing: keep the rest LEFT too.
            for (const IrJoin& earlier : ir_.joins) {
                if (earlier.to == at && earlier.left) {
                    join.left = true;
                }
            }
            ir_.joins.push_back(std::move(join));
            sources_[prefix] = index;
            at = index;
        }
        return at;
    }

    // ------------------------------------------------------------------------- measures

    void measure(const Measure& m) {
        IrMeasure out;
        out.aggregate = m.aggregate;
        if (m.field) {
            out.column = resolve(*m.field);
            const sql::TypeId type = out.column->type.id;
            const bool ok = [&] {
                switch (m.aggregate) {
                    case Aggregate::sum:
                    case Aggregate::avg: return sql::is_numeric(type);
                    case Aggregate::min:
                    case Aggregate::max: return sql::is_numeric(type) || sql::is_string(type) || sql::is_temporal(type);
                    default: return true;
                }
            }();
            if (!ok) {
                fail(Errc::type_mismatch, m.field->span,
                     std::string(to_string(m.aggregate)) + " needs a numeric field, but '" + m.field->text + "' is " +
                         sql::to_string(out.column->type));
            }
        } else if (m.aggregate != Aggregate::count) {
            fail(Errc::invalid_intent, m.span, std::string(to_string(m.aggregate)) + " needs a field");
        }
        std::string label = m.aggregate == Aggregate::count && !out.column
                                ? std::string("count")
                                : std::string(to_string(m.aggregate)) + "_" + out.column->name;
        out.label = unique_label(label);
        ir_.measures.push_back(std::move(out));
    }

    std::string unique_label(const std::string& wanted) {
        std::string label = wanted;
        for (int n = 2; !labels_.insert(label).second; ++n) {
            label = wanted + "_" + std::to_string(n);
        }
        return label;
    }

    void label_outputs() {
        std::map<std::string, int> uses;
        for (const IrOutput& o : ir_.outputs) {
            ++uses[o.column.name];
        }
        for (IrOutput& o : ir_.outputs) {
            const std::string wanted = uses[o.column.name] > 1 || o.column.source != 0
                                           ? detail::singular(detail::normalize_phrase(ir_.sources[o.column.source].table)) +
                                                 "_" + o.column.name
                                           : o.column.name;
            std::string label = wanted;
            for (char& c : label) {
                if (c == ' ') {
                    c = '_';
                }
            }
            o.label = unique_label(label);
        }
    }

    // -------------------------------------------------------------------------- filters

    sql::Value convert(const IntentValue& v, const IrColumn& column, const std::string& field) {
        const sql::Value text{v.text};
        sql::SqlResult<sql::Value> converted =
            sql::cast_value(text, sql::LogicalType::of(sql::TypeId::text), column.type, sql::CastMode::explicit_);
        if (!converted) {
            fail(Errc::invalid_value, v.span,
                 "'" + v.text + "' is not a valid " + sql::to_string(column.type) + " for '" + field + "'");
        }
        return std::move(converted).value();
    }

    void filter(const Filter& f) {
        IrPredicate p;
        p.column = resolve(f.field);
        p.op = f.op;
        const sql::TypeId type = p.column.type.id;
        const bool text = sql::is_string(type);
        switch (f.op) {
            case CompareOp::is_null:
            case CompareOp::is_not_null: break;
            case CompareOp::contains:
            case CompareOp::starts_with:
            case CompareOp::ends_with: {
                if (!text) {
                    fail(Errc::type_mismatch, f.span,
                         std::string(to_string(f.op)) + " needs a text field, but '" + f.field.text + "' is " +
                             sql::to_string(p.column.type));
                }
                const IntentValue& v = f.values.at(0);
                if (v.text.find_first_of("%_") != std::string::npos) {
                    fail(Errc::unsupported, v.span, "'%' and '_' cannot be searched for");
                }
                p.case_insensitive = !v.exact;
                p.values.push_back(sql::Value{p.case_insensitive ? detail::lower(v.text) : v.text});
                break;
            }
            case CompareOp::lt:
            case CompareOp::le:
            case CompareOp::gt:
            case CompareOp::ge:
            case CompareOp::between:
                if (!(sql::is_numeric(type) || text || sql::is_temporal(type))) {
                    fail(Errc::type_mismatch, f.span,
                         "'" + f.field.text + "' (" + sql::to_string(p.column.type) + ") cannot be ordered");
                }
                [[fallthrough]];
            default:
                // Bare words against text compare case-insensitively; anything quoted, exactly.
                p.case_insensitive = text && (f.op == CompareOp::eq || f.op == CompareOp::ne || f.op == CompareOp::in ||
                                              f.op == CompareOp::not_in) &&
                                     std::any_of(f.values.begin(), f.values.end(), [](const IntentValue& v) { return !v.exact; });
                for (const IntentValue& v : f.values) {
                    sql::Value converted = convert(v, p.column, f.field.text);
                    if (p.case_insensitive) {
                        converted = sql::Value{detail::lower(std::get<std::string>(converted))};
                    }
                    p.values.push_back(std::move(converted));
                }
                if (f.op == CompareOp::between) {
                    const auto c = sql::compare_values(p.values[0], p.values[1]);
                    if (c && *c > 0) {
                        fail(Errc::invalid_value, f.span, "'between' needs the lower bound first");
                    }
                }
                break;
        }
        ir_.predicates.push_back(std::move(p));
    }

    // ----------------------------------------------------------------------------- time

    IrColumn time_column(const std::optional<Phrase>& field, Span span) {
        if (field) {
            IrColumn c = resolve(*field);
            if (!sql::is_temporal(c.type.id)) {
                fail(Errc::type_mismatch, field->span, "'" + field->text + "' is not a date or time");
            }
            return c;
        }
        const std::optional<std::uint32_t> column = model_.time_column(base_);
        if (!column) {
            fail(Errc::unsupported, span,
                 model_.table(base_)->name + " has no single date column to apply a time range to; name the field "
                                             "(e.g. 'created in the last 30 days') or annotate a time column");
        }
        const auto table = model_.table(base_);
        return IrColumn{0, *column, table->columns[*column].name, table->columns[*column].type};
    }

    sql::Value day_value(const IrColumn& column, std::int64_t day) const {
        if (column.type.id == sql::TypeId::date) {
            return sql::Value{sql::Date{static_cast<std::int32_t>(day)}};
        }
        return sql::Value{sql::Timestamp{day * kMicrosPerDay}};
    }

    void time(const TimeRange& t) {
        const IrColumn column = time_column(t.field, t.span);
        const std::int64_t today = floor_div(now_.micros, kMicrosPerDay);
        std::optional<std::int64_t> lo;  // inclusive day
        std::optional<std::int64_t> hi;  // exclusive day
        switch (t.kind) {
            case TimeRange::Kind::last:  // rolling: N units ending today, inclusive
                lo = shift(today, t.unit, -static_cast<std::int64_t>(t.count)) + 1;
                hi = today + 1;
                break;
            case TimeRange::Kind::this_:
                lo = period_start(today, t.unit);
                hi = today + 1;
                break;
            case TimeRange::Kind::previous:
                hi = period_start(today, t.unit);
                lo = period_start(*hi - 1, t.unit);
                break;
            case TimeRange::Kind::today: lo = today; hi = today + 1; break;
            case TimeRange::Kind::yesterday: lo = today - 1; hi = today; break;
            case TimeRange::Kind::since: lo = parse_day(t.from, t.span); break;
            case TimeRange::Kind::before: hi = parse_day(t.to, t.span); break;
            case TimeRange::Kind::after: lo = parse_day(t.from, t.span) + 1; break;
            case TimeRange::Kind::on:
                lo = parse_day(t.from, t.span);
                hi = *lo + 1;
                break;
            case TimeRange::Kind::between:
                lo = parse_day(t.from, t.span);
                hi = parse_day(t.to, t.span) + 1;
                if (*hi <= *lo) {
                    fail(Errc::invalid_value, t.span, "the time range ends before it starts");
                }
                break;
            case TimeRange::Kind::year:
                if (t.count < 1 || t.count > 9999) {
                    fail(Errc::invalid_value, t.span, "year out of range");
                }
                lo = days_from_civil(t.count, 1, 1);
                hi = days_from_civil(static_cast<std::int64_t>(t.count) + 1, 1, 1);
                break;
        }
        if (lo) {
            ir_.predicates.push_back(IrPredicate{column, CompareOp::ge, {day_value(column, *lo)}, false});
        }
        if (hi) {
            ir_.predicates.push_back(IrPredicate{column, CompareOp::lt, {day_value(column, *hi)}, false});
        }
    }

    // ---------------------------------------------------------------------------- order

    void order(const Sort& s) {
        IrOrder o;
        o.descending = s.descending;
        if (s.measure) {
            if (*s.measure >= ir_.measures.size()) {
                fail(Errc::invalid_intent, {}, "sort names measure #" + std::to_string(*s.measure) + ", which does not exist");
            }
            o.measure = s.measure;
        } else {
            const IrColumn column = s.by_time ? time_column(std::nullopt, {}) : resolve(*s.field);
            if (!ir_.measures.empty() &&
                std::none_of(ir_.outputs.begin(), ir_.outputs.end(), [&](const IrOutput& out) {
                    return out.column.source == column.source && out.column.column == column.column;
                })) {
                fail(Errc::unsupported, s.field ? s.field->span : Span{},
                     "with totals, results can only be sorted by a grouped field or a total");
            }
            o.column = column;
        }
        ir_.order.push_back(std::move(o));
    }

    const SemanticModel& model_;
    const CompilerOptions& options_;
    sql::Timestamp now_;
    sql::TableId base_{0};
    IrQuery ir_;
    std::map<Path, std::uint32_t> sources_;
    std::set<std::string> labels_;
};

}  // namespace

Result<IrQuery> Compiler::lower(const Intent& intent, sql::Timestamp now) const {
    Result<std::shared_ptr<const SemanticModel>> lexicon = model();
    if (auto* error = std::get_if<Diagnostic>(&lexicon)) {
        return *error;
    }
    try {
        return Lowering(*std::get<std::shared_ptr<const SemanticModel>>(lexicon), options_, now).run(intent);
    } catch (LowerFailure& failure) {
        return std::move(failure.diagnostic);
    }
}

// ------------------------------------------------------------------------------- printing

std::string to_string(const IrQuery& ir) {
    const auto column = [&](const IrColumn& c) { return ir.sources[c.source].alias + "." + c.name; };
    std::string out = "IR (catalog v" + std::to_string(ir.catalog_version) + ")\n";
    for (std::size_t i = 0; i < ir.sources.size(); ++i) {
        out += "  source " + ir.sources[i].alias + " = " + ir.sources[i].table + "\n";
    }
    for (const IrJoin& j : ir.joins) {
        out += std::string("  ") + (j.left ? "left " : "") + "join " + ir.sources[j.to].alias + " from " +
               ir.sources[j.from].alias + " on fk(" + std::to_string(j.from_columns.size()) + " column(s))\n";
    }
    if (ir.all_columns) {
        out += "  output t0.*\n";
    }
    for (const IrOutput& o : ir.outputs) {
        out += "  output " + column(o.column) + " as " + o.label + " : " + sql::to_string(o.column.type) + "\n";
    }
    for (const IrMeasure& m : ir.measures) {
        out += "  measure " + std::string(to_string(m.aggregate)) + "(" + (m.column ? column(*m.column) : "*") +
               ") as " + m.label + "\n";
    }
    for (const IrPredicate& p : ir.predicates) {
        out += "  where " + std::string(p.case_insensitive ? "lower(" : "") + column(p.column) +
               (p.case_insensitive ? ")" : "") + " " + std::string(to_string(p.op));
        for (const sql::Value& v : p.values) {
            out += " " + sql::format_value(v);
        }
        out += "\n";
    }
    for (const IrOrder& o : ir.order) {
        out += "  order " + (o.column ? column(*o.column) : "#" + std::to_string(o.measure.value_or(0))) +
               (o.descending ? " desc" : " asc") + "\n";
    }
    out += "  limit " + std::to_string(ir.limit) + (ir.distinct ? " distinct" : "") + "\n";
    return out;
}

}  // namespace blackbox::nl2sql
