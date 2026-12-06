#include "codec.hpp"
#include "execution.hpp"

#include <algorithm>
#include <limits>
#include <numeric>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>

namespace blackbox::storage::sql::detail {
namespace {

const Value kNull{NullValue{}};

using Rows = std::vector<std::vector<Value>>;

/// Emits buffered rows a batch at a time.
class RowBuffer {
public:
    Rows rows;

    void clear() {
        rows.clear();
        cursor_ = 0;
    }

    [[nodiscard]] bool exhausted() const noexcept { return cursor_ >= rows.size(); }

    bool emit(std::size_t width, std::size_t batch, DataChunk& out) {
        out.reset(width);
        while (cursor_ < rows.size() && out.size < batch) {
            out.append(std::move(rows[cursor_++]));
        }
        if (cursor_ >= rows.size()) {
            rows.clear();
            cursor_ = 0;
        }
        return out.size > 0;
    }

private:
    std::size_t cursor_{0};
};

std::string encode_values(const std::vector<Value>& values) {
    std::string key;
    for (const Value& v : values) {
        append_key(key, v);
    }
    return key;
}

std::vector<Value> concat(std::vector<Value> left, const std::vector<Value>& right) {
    left.insert(left.end(), right.begin(), right.end());
    return left;
}

/// Drops the rows the session's access controller hides. Runs before any predicate of the
/// statement, so a hidden row can influence neither the result nor an error.
void apply_row_access(const TableSchema& table, DataChunk& rows, ExecutionContext& ctx) {
    if (ctx.access == nullptr || rows.size == 0) {
        return;
    }
    Selection visible;
    for (std::size_t i = 0; i < rows.size; ++i) {
        if (ctx.access->row_visible(table, rows.row(i))) {
            visible.push_back(static_cast<std::uint32_t>(i));
        }
    }
    if (visible.size() != rows.size) {
        rows.keep(visible);
    }
}

/// Fails the statement if the access controller refuses a row write.
void check_write(AccessAction action, const TableSchema& table, const std::vector<Value>* old_row,
                 const std::vector<Value>* new_row, ExecutionContext& ctx) {
    if (ctx.access == nullptr) {
        return;
    }
    if (std::optional<std::string> denied = ctx.access->check_row_write(action, table, old_row, new_row)) {
        raise(SqlErrc::permission_denied, std::move(*denied));
    }
}

/// Applies row access control and a scan's filter to full table rows, then keeps its output columns.
bool finish_scan(const TableSchema& table, DataChunk& rows, const std::optional<BoundExpr>& filter,
                 const std::vector<std::uint32_t>& columns, bool for_update, ExecutionContext& ctx, DataChunk& out) {
    apply_row_access(table, rows, ctx);
    if (filter && rows.size > 0) {
        const Column keep = evaluate_all(*filter, rows, ctx);
        Selection selection;
        for (std::size_t i = 0; i < rows.size; ++i) {
            if (is_true(keep[i])) {
                selection.push_back(static_cast<std::uint32_t>(i));
            }
        }
        rows.keep(selection);
    }
    if (rows.size == 0) {
        return false;
    }
    out.reset(columns.size());
    out.size = rows.size;
    for (std::size_t k = 0; k < columns.size(); ++k) {
        out.columns[k] = rows.columns[columns[k]];
    }
    if (for_update) {
        out.row_keys = std::move(rows.row_keys);
    }
    return true;
}

std::vector<Value> decode_or_fail(const TableSchema& table, std::string_view bytes) {
    auto row = decode_row(bytes, table.columns.size());
    if (!row) {
        raise(SqlErrc::storage_failure, "corrupt row in table \"" + table.name + "\"");
    }
    return std::move(*row);
}

// ---------------------------------------------------------------------------------------------
// Scans
// ---------------------------------------------------------------------------------------------

class SeqScanOp final : public Operator {
public:
    SeqScanOp(const PhysicalSeqScan& node, ExecutionContext& ctx) : node_(node), ctx_(ctx), access_(ctx) {}

    void open() override {
        prefix_ = table_prefix(node_.table->id);
        start_ = prefix_;
        end_ = prefix_successor(prefix_);
        done_ = false;
    }

    bool next(DataChunk& out) override {
        const TableSchema& table = *node_.table;
        while (!done_) {
            const std::vector<TableAccess::Entry> entries = access_.range(start_, end_, ctx_.batch_size);
            done_ = entries.size() < ctx_.batch_size;
            if (entries.empty()) {
                break;
            }
            start_ = entries.back().key + '\0';
            DataChunk rows;
            rows.reset(table.columns.size());
            for (const TableAccess::Entry& entry : entries) {
                rows.append(decode_or_fail(table, entry.value));
                rows.row_keys.push_back(entry.key.substr(prefix_.size()));
            }
            if (finish_scan(table, rows, node_.filter, node_.columns, node_.for_update, ctx_, out)) {
                return true;
            }
        }
        out.reset(node_.columns.size());
        return false;
    }

private:
    const PhysicalSeqScan& node_;
    ExecutionContext& ctx_;
    TableAccess access_;
    std::string prefix_;
    std::string start_;
    std::string end_;
    bool done_{true};
};

class IndexScanOp final : public Operator {
public:
    IndexScanOp(const PhysicalIndexScan& node, ExecutionContext& ctx) : node_(node), ctx_(ctx), access_(ctx) {}

    void open() override {
        const TableSchema& table = *node_.table;
        const IndexRef& index = node_.index;
        empty_ = false;
        done_ = false;
        std::string prefix = index.primary ? table_prefix(table.id) : index_prefix(table.id, index.name);
        row_prefix_ = table_prefix(table.id);
        for (std::size_t k = 0; k < node_.equal_keys.size(); ++k) {
            const auto key = column_value(node_.equal_keys[k], index.columns[k]);
            if (!key) {
                empty_ = true;  // NULL, or a value the column cannot hold: nothing is equal to it.
                return;
            }
            append_key(prefix, *key);
        }
        start_ = prefix;
        end_ = prefix_successor(prefix);
        if (!node_.lower && !node_.upper) {
            return;
        }
        const std::uint32_t column = index.columns[node_.equal_keys.size()];
        start_ = prefix + '\x01';  // Range predicates never match NULL.
        if (node_.lower) {
            const Bound bound = bound_value(node_.lower->value, column, /*lower=*/true);
            if (bound.empty) {
                empty_ = true;
                return;
            }
            if (bound.value) {
                std::string at = prefix;
                append_key(at, *bound.value);
                start_ = node_.lower->inclusive ? at : prefix_successor(at);
            }
        }
        if (node_.upper) {
            const Bound bound = bound_value(node_.upper->value, column, /*lower=*/false);
            if (bound.empty) {
                empty_ = true;
                return;
            }
            if (bound.value) {
                std::string at = prefix;
                append_key(at, *bound.value);
                end_ = node_.upper->inclusive ? prefix_successor(at) : at;
            }
        }
    }

    bool next(DataChunk& out) override {
        const TableSchema& table = *node_.table;
        while (!empty_ && !done_) {
            const std::vector<TableAccess::Entry> entries = access_.range(start_, end_, ctx_.batch_size);
            done_ = entries.size() < ctx_.batch_size;
            if (entries.empty()) {
                break;
            }
            start_ = entries.back().key + '\0';
            DataChunk rows;
            rows.reset(table.columns.size());
            for (const TableAccess::Entry& entry : entries) {
                if (node_.index.primary) {
                    rows.append(decode_or_fail(table, entry.value));
                    rows.row_keys.push_back(entry.key.substr(row_prefix_.size()));
                    continue;
                }
                auto row = access_.get(table, entry.value);
                if (!row) {
                    raise(SqlErrc::storage_failure, "index \"" + node_.index.name + "\" references a missing row");
                }
                rows.append(std::move(*row));
                rows.row_keys.push_back(entry.value);
            }
            if (finish_scan(table, rows, node_.filter, node_.columns, node_.for_update, ctx_, out)) {
                return true;
            }
        }
        out.reset(node_.columns.size());
        return false;
    }

private:
    struct Bound {
        bool empty{false};           ///< No row can satisfy the bound.
        std::optional<Value> value;  ///< nullopt: the bound does not restrict the range.
    };

    /// The key converted to the column's type; nullopt if it is NULL or out of the column's range.
    std::optional<Value> column_value(const BoundExpr& expr, std::uint32_t column) {
        const Value value = evaluate_scalar(expr, ctx_);
        if (is_null(value)) {
            return std::nullopt;
        }
        SqlResult<Value> converted =
            cast_value(value, expr.type, node_.table->columns[column].type, CastMode::assignment);
        if (!converted) {
            return std::nullopt;
        }
        return std::move(converted).value();
    }

    Bound bound_value(const BoundExpr& expr, std::uint32_t column, bool lower) {
        const Value value = evaluate_scalar(expr, ctx_);
        if (is_null(value)) {
            return Bound{true, std::nullopt};
        }
        const LogicalType& type = node_.table->columns[column].type;
        SqlResult<Value> converted = cast_value(value, expr.type, type, CastMode::assignment);
        if (converted) {
            return Bound{false, std::move(converted).value()};
        }
        // A wider integer outside the column's range: either nothing or everything qualifies.
        const auto* n = std::get_if<std::int64_t>(&value);
        if (n == nullptr || !is_integer(type.id)) {
            raise(SqlErrc::invalid_value, converted.error().message);
        }
        const bool above = *n > 0;
        return lower == above ? Bound{true, std::nullopt} : Bound{false, std::nullopt};
    }

    const PhysicalIndexScan& node_;
    ExecutionContext& ctx_;
    TableAccess access_;
    std::string row_prefix_;
    std::string start_;
    std::string end_;
    bool empty_{false};
    bool done_{true};
};

// ---------------------------------------------------------------------------------------------
// Row-at-a-batch operators
// ---------------------------------------------------------------------------------------------

class ValuesOp final : public Operator {
public:
    ValuesOp(const PhysicalValues& node, std::size_t width, ExecutionContext& ctx)
        : node_(node), width_(width), ctx_(ctx) {}

    void open() override {
        buffer_.clear();
        for (const std::vector<BoundExpr>& row : node_.rows) {
            std::vector<Value> values;
            for (const BoundExpr& e : row) {
                values.push_back(evaluate_scalar(e, ctx_));
            }
            buffer_.rows.push_back(std::move(values));
        }
    }

    bool next(DataChunk& out) override { return buffer_.emit(width_, ctx_.batch_size, out); }

private:
    const PhysicalValues& node_;
    std::size_t width_;
    ExecutionContext& ctx_;
    RowBuffer buffer_;
};

class FilterOp final : public Operator {
public:
    FilterOp(const PhysicalFilter& node, std::unique_ptr<Operator> input, ExecutionContext& ctx)
        : node_(node), input_(std::move(input)), ctx_(ctx) {}

    void open() override { input_->open(); }
    void close() override { input_->close(); }

    bool next(DataChunk& out) override {
        while (input_->next(out)) {
            const Column keep = evaluate_all(node_.predicate, out, ctx_);
            Selection selection;
            for (std::size_t i = 0; i < out.size; ++i) {
                if (is_true(keep[i])) {
                    selection.push_back(static_cast<std::uint32_t>(i));
                }
            }
            if (selection.size() != out.size) {
                out.keep(selection);
            }
            if (out.size > 0) {
                return true;
            }
        }
        return false;
    }

private:
    const PhysicalFilter& node_;
    std::unique_ptr<Operator> input_;
    ExecutionContext& ctx_;
};

class ProjectOp final : public Operator {
public:
    ProjectOp(const PhysicalProject& node, std::unique_ptr<Operator> input, ExecutionContext& ctx)
        : node_(node), input_(std::move(input)), ctx_(ctx) {}

    void open() override { input_->open(); }
    void close() override { input_->close(); }

    bool next(DataChunk& out) override {
        DataChunk in;
        if (!input_->next(in)) {
            out.reset(node_.exprs.size());
            return false;
        }
        out.reset(node_.exprs.size());
        out.size = in.size;
        for (std::size_t k = 0; k < node_.exprs.size(); ++k) {
            out.columns[k] = evaluate_all(node_.exprs[k], in, ctx_);
        }
        return true;
    }

private:
    const PhysicalProject& node_;
    std::unique_ptr<Operator> input_;
    ExecutionContext& ctx_;
};

class LimitOp final : public Operator {
public:
    LimitOp(const PhysicalLimit& node, std::unique_ptr<Operator> input, ExecutionContext& ctx)
        : node_(node), input_(std::move(input)), ctx_(ctx) {}

    static std::uint64_t count(const std::optional<BoundExpr>& e, std::uint64_t absent, ExecutionContext& ctx) {
        if (!e) {
            return absent;
        }
        const Value v = evaluate_scalar(*e, ctx);
        if (is_null(v)) {
            return absent;
        }
        const std::int64_t n = std::get<std::int64_t>(v);
        if (n < 0) {
            raise(SqlErrc::invalid_value, "LIMIT and OFFSET must not be negative");
        }
        return static_cast<std::uint64_t>(n);
    }

    void open() override {
        input_->open();
        remaining_ = count(node_.limit, std::numeric_limits<std::uint64_t>::max(), ctx_);
        skip_ = count(node_.offset, 0, ctx_);
    }
    void close() override { input_->close(); }

    bool next(DataChunk& out) override {
        while (remaining_ > 0 && input_->next(out)) {
            Selection selection;
            for (std::size_t i = 0; i < out.size && remaining_ > 0; ++i) {
                if (skip_ > 0) {
                    --skip_;
                    continue;
                }
                selection.push_back(static_cast<std::uint32_t>(i));
                --remaining_;
            }
            if (selection.size() != out.size) {
                out.keep(selection);
            }
            if (out.size > 0) {
                return true;
            }
        }
        out.reset(out.columns.size());
        return false;
    }

private:
    const PhysicalLimit& node_;
    std::unique_ptr<Operator> input_;
    ExecutionContext& ctx_;
    std::uint64_t remaining_{0};
    std::uint64_t skip_{0};
};

Rows drain(Operator& input) {
    Rows rows;
    DataChunk chunk;
    while (input.next(chunk)) {
        for (std::size_t r = 0; r < chunk.size; ++r) {
            rows.push_back(chunk.row(r));
        }
    }
    return rows;
}

// ---------------------------------------------------------------------------------------------
// Joins
// ---------------------------------------------------------------------------------------------

/// Shared outer-join bookkeeping: unmatched rows padded with NULLs.
class JoinBase : public Operator {
protected:
    JoinBase(JoinKind kind, std::unique_ptr<Operator> left, std::unique_ptr<Operator> right, std::size_t left_width,
             std::size_t right_width, ExecutionContext& ctx)
        : kind_(kind),
          left_(std::move(left)),
          right_(std::move(right)),
          left_width_(left_width),
          right_width_(right_width),
          ctx_(ctx) {}

    void open_inputs() {
        left_->open();
        right_->open();
        right_rows_ = drain(*right_);
        matched_.assign(right_rows_.size(), false);
        left_done_ = false;
        tail_emitted_ = false;
        output_.clear();
    }

    void close() override {
        left_->close();
        right_->close();
    }

    /// Joins one left chunk into output_.
    virtual void probe(const DataChunk& left) = 0;

    /// Keeps candidates (right row indexes) that satisfy `condition` for left row `l`.
    std::vector<std::size_t> qualify(const DataChunk& left, std::size_t l, const std::vector<std::size_t>& candidates,
                                     const std::optional<BoundExpr>& condition) {
        if (!condition || candidates.empty()) {
            return candidates;
        }
        DataChunk combined;
        combined.reset(left_width_ + right_width_);
        const std::vector<Value> left_row = left.row(l);
        for (const std::size_t r : candidates) {
            combined.append(concat(left_row, right_rows_[r]));
        }
        const Column keep = evaluate_all(*condition, combined, ctx_);
        std::vector<std::size_t> passed;
        for (std::size_t i = 0; i < candidates.size(); ++i) {
            if (is_true(keep[i])) {
                passed.push_back(candidates[i]);
            }
        }
        return passed;
    }

    void emit_matches(const DataChunk& left, std::size_t l, const std::vector<std::size_t>& matches) {
        const std::vector<Value> left_row = left.row(l);
        for (const std::size_t r : matches) {
            output_.rows.push_back(concat(left_row, right_rows_[r]));
            matched_[r] = true;
        }
        if (matches.empty() && (kind_ == JoinKind::left || kind_ == JoinKind::full)) {
            output_.rows.push_back(concat(left_row, std::vector<Value>(right_width_, kNull)));
        }
    }

public:
    bool next(DataChunk& out) override {
        const std::size_t width = left_width_ + right_width_;
        for (;;) {
            if (output_.emit(width, ctx_.batch_size, out)) {
                return true;
            }
            if (left_done_) {
                if (kind_ == JoinKind::full && !tail_emitted_) {
                    tail_emitted_ = true;
                    for (std::size_t r = 0; r < right_rows_.size(); ++r) {
                        if (!matched_[r]) {
                            output_.rows.push_back(concat(std::vector<Value>(left_width_, kNull), right_rows_[r]));
                        }
                    }
                    continue;
                }
                out.reset(width);
                return false;
            }
            DataChunk left;
            if (!left_->next(left)) {
                left_done_ = true;
                continue;
            }
            probe(left);
        }
    }

    JoinKind kind_;
    std::unique_ptr<Operator> left_;
    std::unique_ptr<Operator> right_;
    std::size_t left_width_;
    std::size_t right_width_;
    ExecutionContext& ctx_;
    Rows right_rows_;
    std::vector<bool> matched_;
    RowBuffer output_;
    bool left_done_{false};
    bool tail_emitted_{false};
};

class HashJoinOp final : public JoinBase {
public:
    HashJoinOp(const PhysicalHashJoin& node, std::unique_ptr<Operator> left, std::unique_ptr<Operator> right,
               ExecutionContext& ctx)
        : JoinBase(node.kind, std::move(left), std::move(right), node.left->columns.size(), node.right->columns.size(),
                   ctx),
          node_(node) {}

    void open() override {
        open_inputs();
        table_.clear();
        // Build: hash the right input on its keys (rows with a NULL key never match).
        DataChunk rows;
        rows.reset(right_width_);
        for (const std::vector<Value>& row : right_rows_) {
            rows.append(row);
        }
        std::vector<Column> keys;
        for (const BoundExpr& key : node_.right_keys) {
            keys.push_back(evaluate_all(key, rows, ctx_));
        }
        for (std::size_t r = 0; r < right_rows_.size(); ++r) {
            if (const auto key = hash_key(keys, r)) {
                table_[*key].push_back(r);
            }
        }
    }

private:
    static std::optional<std::string> hash_key(const std::vector<Column>& keys, std::size_t row) {
        std::string key;
        for (const Column& column : keys) {
            if (is_null(column[row])) {
                return std::nullopt;
            }
            append_key(key, column[row]);
        }
        return key;
    }

    void probe(const DataChunk& left) override {
        std::vector<Column> keys;
        for (const BoundExpr& key : node_.left_keys) {
            keys.push_back(evaluate_all(key, left, ctx_));
        }
        static const std::vector<std::size_t> kNone;
        for (std::size_t l = 0; l < left.size; ++l) {
            const auto key = hash_key(keys, l);
            const std::vector<std::size_t>* candidates = &kNone;
            if (key) {
                if (const auto it = table_.find(*key); it != table_.end()) {
                    candidates = &it->second;
                }
            }
            emit_matches(left, l, qualify(left, l, *candidates, node_.residual));
        }
    }

    const PhysicalHashJoin& node_;
    std::unordered_map<std::string, std::vector<std::size_t>> table_;
};

class NestedLoopJoinOp final : public JoinBase {
public:
    NestedLoopJoinOp(const PhysicalNestedLoopJoin& node, std::unique_ptr<Operator> left, std::unique_ptr<Operator> right,
                     ExecutionContext& ctx)
        : JoinBase(node.kind, std::move(left), std::move(right), node.left->columns.size(), node.right->columns.size(),
                   ctx),
          node_(node) {}

    void open() override {
        open_inputs();
        everything_.resize(right_rows_.size());
        std::iota(everything_.begin(), everything_.end(), std::size_t{0});
    }

private:
    void probe(const DataChunk& left) override {
        for (std::size_t l = 0; l < left.size; ++l) {
            emit_matches(left, l, qualify(left, l, everything_, node_.condition));
        }
    }

    const PhysicalNestedLoopJoin& node_;
    std::vector<std::size_t> everything_;
};

// ---------------------------------------------------------------------------------------------
// Aggregation, distinct, sorting
// ---------------------------------------------------------------------------------------------

class HashAggregateOp final : public Operator {
public:
    HashAggregateOp(const PhysicalHashAggregate& node, std::unique_ptr<Operator> input, ExecutionContext& ctx)
        : node_(node), input_(std::move(input)), ctx_(ctx) {}

    void open() override {
        input_->open();
        buffer_.clear();
        groups_.clear();
        states_.clear();
        index_.clear();
        DataChunk chunk;
        while (input_->next(chunk)) {
            consume(chunk);
        }
        input_->close();
        if (node_.groups.empty() && groups_.empty()) {
            groups_.emplace_back();
            states_.emplace_back(node_.aggregates.size());
        }
        for (std::size_t g = 0; g < groups_.size(); ++g) {
            std::vector<Value> row = groups_[g];
            for (std::size_t a = 0; a < node_.aggregates.size(); ++a) {
                row.push_back(finish(node_.aggregates[a], states_[g][a]));
            }
            buffer_.rows.push_back(std::move(row));
        }
        groups_.clear();
        states_.clear();
        index_.clear();
    }

    bool next(DataChunk& out) override {
        return buffer_.emit(node_.groups.size() + node_.aggregates.size(), ctx_.batch_size, out);
    }

private:
    struct State {
        std::int64_t count{0};
        bool has_value{false};
        std::int64_t integer_sum{0};
        Decimal decimal_sum{};
        double double_sum{0.0};
        Value extreme{NullValue{}};
        std::set<std::string> seen;  ///< DISTINCT
    };

    void consume(const DataChunk& chunk) {
        std::vector<Column> group_values;
        for (const BoundExpr& group : node_.groups) {
            group_values.push_back(evaluate_all(group, chunk, ctx_));
        }
        std::vector<Column> args;
        for (const BoundExpr& aggregate : node_.aggregates) {
            const auto& call = aggregate.as<BoundAggregate>();
            args.push_back(call.args.empty() ? Column{} : evaluate_all(call.args[0], chunk, ctx_));
        }
        for (std::size_t r = 0; r < chunk.size; ++r) {
            std::vector<Value> key_values;
            for (const Column& column : group_values) {
                key_values.push_back(column[r]);
            }
            const std::string key = encode_values(key_values);
            auto [it, inserted] = index_.emplace(key, groups_.size());
            if (inserted) {
                groups_.push_back(std::move(key_values));
                states_.emplace_back(node_.aggregates.size());
            }
            std::vector<State>& states = states_[it->second];
            for (std::size_t a = 0; a < node_.aggregates.size(); ++a) {
                update(node_.aggregates[a].as<BoundAggregate>(), states[a], args[a].empty() ? kNull : args[a][r]);
            }
        }
    }

    static void update(const BoundAggregate& call, State& state, const Value& value) {
        if (call.function == AggregateFunction::count_star) {
            ++state.count;
            return;
        }
        if (is_null(value)) {
            return;
        }
        if (call.distinct && !state.seen.insert(encode_values({value})).second) {
            return;
        }
        ++state.count;
        switch (call.function) {
            case AggregateFunction::sum:
            case AggregateFunction::avg:
                if (const auto* n = std::get_if<std::int64_t>(&value)) {
                    if (__builtin_add_overflow(state.integer_sum, *n, &state.integer_sum)) {
                        raise(SqlErrc::invalid_value, "BIGINT out of range in " + std::string(to_string(call.function)));
                    }
                } else if (const auto* d = std::get_if<Decimal>(&value)) {
                    state.decimal_sum.scale = d->scale;
                    if (__builtin_add_overflow(state.decimal_sum.unscaled, d->unscaled, &state.decimal_sum.unscaled)) {
                        raise(SqlErrc::invalid_value, "DECIMAL out of range in " + std::string(to_string(call.function)));
                    }
                }
                state.double_sum += numeric_position(value).value_or(0.0);
                state.has_value = true;
                break;
            case AggregateFunction::min:
            case AggregateFunction::max: {
                const int direction = call.function == AggregateFunction::min ? -1 : 1;
                if (!state.has_value || compare_values(value, state.extreme).value_or(0) * direction > 0) {
                    state.extreme = value;
                    state.has_value = true;
                }
                break;
            }
            default: break;
        }
    }

    static Value finish(const BoundExpr& aggregate, const State& state) {
        const auto& call = aggregate.as<BoundAggregate>();
        switch (call.function) {
            case AggregateFunction::count_star:
            case AggregateFunction::count: return Value{state.count};
            case AggregateFunction::sum: {
                if (!state.has_value) {
                    return kNull;
                }
                const TypeId arg = call.args[0].type.id;
                if (is_integer(arg)) {
                    return Value{state.integer_sum};
                }
                if (arg == TypeId::decimal) {
                    const std::int64_t limit = 1'000'000'000'000'000'000LL;  // 18 digits
                    if (state.decimal_sum.unscaled >= limit || state.decimal_sum.unscaled <= -limit) {
                        raise(SqlErrc::invalid_value, "DECIMAL out of range in sum");
                    }
                    return Value{state.decimal_sum};
                }
                return Value{state.double_sum};
            }
            case AggregateFunction::avg: {
                if (!state.has_value) {
                    return kNull;
                }
                if (is_integer(call.args[0].type.id)) {
                    return Value{static_cast<double>(state.integer_sum) / static_cast<double>(state.count)};
                }
                return Value{state.double_sum / static_cast<double>(state.count)};
            }
            case AggregateFunction::min:
            case AggregateFunction::max: return state.has_value ? state.extreme : kNull;
        }
        return kNull;
    }

    const PhysicalHashAggregate& node_;
    std::unique_ptr<Operator> input_;
    ExecutionContext& ctx_;
    RowBuffer buffer_;
    Rows groups_;
    std::vector<std::vector<State>> states_;
    std::unordered_map<std::string, std::size_t> index_;
};

class HashDistinctOp final : public Operator {
public:
    HashDistinctOp(std::unique_ptr<Operator> input, std::size_t width) : input_(std::move(input)), width_(width) {}

    void open() override {
        input_->open();
        seen_.clear();
    }
    void close() override { input_->close(); }

    bool next(DataChunk& out) override {
        while (input_->next(out)) {
            Selection selection;
            for (std::size_t i = 0; i < out.size; ++i) {
                if (seen_.insert(encode_values(out.row(i))).second) {
                    selection.push_back(static_cast<std::uint32_t>(i));
                }
            }
            out.keep(selection);
            if (out.size > 0) {
                return true;
            }
        }
        out.reset(width_);
        return false;
    }

private:
    std::unique_ptr<Operator> input_;
    std::size_t width_;
    std::set<std::string> seen_;
};

/// ORDER BY semantics: ascending puts NULLs last, descending first (as in PostgreSQL).
bool sort_before(const std::vector<Value>& a, const std::vector<Value>& b, const std::vector<SortKey>& keys) {
    for (std::size_t k = 0; k < keys.size(); ++k) {
        const bool descending = keys[k].order == SortOrder::descending;
        const bool a_null = is_null(a[k]);
        const bool b_null = is_null(b[k]);
        if (a_null || b_null) {
            if (a_null == b_null) {
                continue;
            }
            return descending ? a_null : b_null;
        }
        const int c = compare_values(a[k], b[k]).value_or(0);
        if (c != 0) {
            return descending ? c > 0 : c < 0;
        }
    }
    return false;
}

class SortOp final : public Operator {
public:
    SortOp(const std::vector<SortKey>& keys, std::unique_ptr<Operator> input, std::size_t width,
           std::optional<BoundExpr> limit, std::optional<BoundExpr> offset, ExecutionContext& ctx)
        : keys_(keys),
          input_(std::move(input)),
          width_(width),
          limit_(std::move(limit)),
          offset_(std::move(offset)),
          ctx_(ctx) {}

    void open() override {
        input_->open();
        buffer_.clear();
        Rows rows;
        std::vector<std::vector<Value>> sort_keys;
        DataChunk chunk;
        while (input_->next(chunk)) {
            std::vector<Column> columns;
            for (const SortKey& key : keys_) {
                columns.push_back(evaluate_all(key.expr, chunk, ctx_));
            }
            for (std::size_t r = 0; r < chunk.size; ++r) {
                rows.push_back(chunk.row(r));
                std::vector<Value> key;
                for (const Column& column : columns) {
                    key.push_back(column[r]);
                }
                sort_keys.push_back(std::move(key));
            }
        }
        input_->close();
        std::vector<std::size_t> order(rows.size());
        std::iota(order.begin(), order.end(), std::size_t{0});
        const auto before = [&](std::size_t a, std::size_t b) {
            if (sort_before(sort_keys[a], sort_keys[b], keys_)) {
                return true;
            }
            if (sort_before(sort_keys[b], sort_keys[a], keys_)) {
                return false;
            }
            return a < b;  // stable
        };
        std::size_t skip = 0;
        std::size_t take = order.size();
        if (limit_) {
            skip = static_cast<std::size_t>(std::min<std::uint64_t>(count_of(offset_, 0), order.size()));
            const std::uint64_t n = count_of(limit_, std::numeric_limits<std::uint64_t>::max());
            take = static_cast<std::size_t>(std::min<std::uint64_t>(n, order.size() - skip));
            // Top-N: only the first skip + take positions need to be in order.
            std::partial_sort(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(skip + take), order.end(),
                              before);
        } else {
            std::sort(order.begin(), order.end(), before);
        }
        for (std::size_t i = skip; i < skip + take; ++i) {
            buffer_.rows.push_back(std::move(rows[order[i]]));
        }
    }

    bool next(DataChunk& out) override { return buffer_.emit(width_, ctx_.batch_size, out); }

private:
    std::uint64_t count_of(const std::optional<BoundExpr>& e, std::uint64_t absent) {
        return LimitOp::count(e, absent, ctx_);
    }

    const std::vector<SortKey>& keys_;
    std::unique_ptr<Operator> input_;
    std::size_t width_;
    std::optional<BoundExpr> limit_;
    std::optional<BoundExpr> offset_;
    ExecutionContext& ctx_;
    RowBuffer buffer_;
};

// ---------------------------------------------------------------------------------------------
// DML
// ---------------------------------------------------------------------------------------------

std::string check_name(const TableSchema& table, std::size_t i) {
    return table.checks[i].name.value_or(table.name + "_check" + std::to_string(i + 1));
}

void enforce_checks(const std::vector<BoundExpr>& checks, const DataChunk& rows, const TableSchema& table,
                    ExecutionContext& ctx) {
    for (std::size_t c = 0; c < checks.size(); ++c) {
        const Column result = evaluate_all(checks[c], rows, ctx);
        for (std::size_t r = 0; r < rows.size; ++r) {
            if (const auto* b = std::get_if<bool>(&result[r]); b != nullptr && !*b) {
                raise(SqlErrc::check_violation, "new row for table \"" + table.name +
                                                    "\" violates check constraint \"" + check_name(table, c) + "\"");
            }
        }
    }
}

/// Runs the whole DML statement in open() (input fully read first, so a statement never sees
/// its own changes), then reports the row count once.
class DmlOp : public Operator {
public:
    DmlOp(std::unique_ptr<Operator> input, ExecutionContext& ctx) : input_(std::move(input)), ctx_(ctx) {}

    bool next(DataChunk& out) override {
        out.reset(1);
        if (reported_) {
            return false;
        }
        reported_ = true;
        out.append({Value{static_cast<std::int64_t>(count_)}});
        return true;
    }

protected:
    std::vector<DataChunk> read_input() {
        input_->open();
        std::vector<DataChunk> chunks;
        DataChunk chunk;
        while (input_->next(chunk)) {
            chunks.push_back(std::move(chunk));
            chunk = DataChunk{};
        }
        input_->close();
        reported_ = false;
        count_ = 0;
        return chunks;
    }

    std::unique_ptr<Operator> input_;
    ExecutionContext& ctx_;
    std::uint64_t count_{0};
    bool reported_{false};
};

class InsertOp final : public DmlOp {
public:
    InsertOp(const PhysicalInsert& node, std::unique_ptr<Operator> input, ExecutionContext& ctx)
        : DmlOp(std::move(input), ctx), node_(node) {}

    void open() override {
        TableAccess access(ctx_);
        for (const DataChunk& chunk : read_input()) {
            enforce_checks(node_.checks, chunk, *node_.table, ctx_);
            for (std::size_t r = 0; r < chunk.size; ++r) {
                const std::vector<Value> row = chunk.row(r);
                check_write(AccessAction::insert, *node_.table, nullptr, &row, ctx_);
                access.insert(node_.table, row);
                ++count_;
            }
        }
    }

private:
    const PhysicalInsert& node_;
};

class UpdateOp final : public DmlOp {
public:
    UpdateOp(const PhysicalUpdate& node, std::unique_ptr<Operator> input, ExecutionContext& ctx)
        : DmlOp(std::move(input), ctx), node_(node) {}

    void open() override {
        TableAccess access(ctx_);
        for (const DataChunk& chunk : read_input()) {
            if (chunk.row_keys.size() != chunk.size) {
                raise(SqlErrc::storage_failure, "internal error: UPDATE input lacks row identities");
            }
            DataChunk updated = chunk;
            updated.row_keys.clear();
            for (const BoundAssignment& assignment : node_.assignments) {
                updated.columns[assignment.column] = evaluate_all(assignment.value, chunk, ctx_);
            }
            enforce_checks(node_.checks, updated, *node_.table, ctx_);
            for (std::size_t r = 0; r < chunk.size; ++r) {
                const std::vector<Value> old_row = chunk.row(r);
                const std::vector<Value> new_row = updated.row(r);
                check_write(AccessAction::update, *node_.table, &old_row, &new_row, ctx_);
                access.update(node_.table, chunk.row_keys[r], old_row, new_row);
                ++count_;
            }
        }
    }

private:
    const PhysicalUpdate& node_;
};

class DeleteOp final : public DmlOp {
public:
    DeleteOp(const PhysicalDelete& node, std::unique_ptr<Operator> input, ExecutionContext& ctx)
        : DmlOp(std::move(input), ctx), node_(node) {}

    void open() override {
        TableAccess access(ctx_);
        for (const DataChunk& chunk : read_input()) {
            if (chunk.row_keys.size() != chunk.size) {
                raise(SqlErrc::storage_failure, "internal error: DELETE input lacks row identities");
            }
            for (const std::string& key : chunk.row_keys) {
                // The scan may have pruned every column: re-read the row to maintain its indexes.
                const auto row = access.get(*node_.table, key);
                if (!row) {
                    continue;
                }
                check_write(AccessAction::delete_, *node_.table, &*row, nullptr, ctx_);
                access.erase(node_.table, key, *row);
                ++count_;
            }
        }
    }

private:
    const PhysicalDelete& node_;
};

}  // namespace

std::unique_ptr<Operator> build_operator(const PhysicalPlan& plan, ExecutionContext& ctx) {
    const std::size_t width = plan.columns.size();
    return std::visit(
        [&](const auto& node) -> std::unique_ptr<Operator> {
            using N = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<N, PhysicalSeqScan>) {
                return std::make_unique<SeqScanOp>(node, ctx);
            } else if constexpr (std::is_same_v<N, PhysicalIndexScan>) {
                return std::make_unique<IndexScanOp>(node, ctx);
            } else if constexpr (std::is_same_v<N, PhysicalValues>) {
                return std::make_unique<ValuesOp>(node, width, ctx);
            } else if constexpr (std::is_same_v<N, PhysicalFilter>) {
                return std::make_unique<FilterOp>(node, build_operator(*node.input, ctx), ctx);
            } else if constexpr (std::is_same_v<N, PhysicalProject>) {
                return std::make_unique<ProjectOp>(node, build_operator(*node.input, ctx), ctx);
            } else if constexpr (std::is_same_v<N, PhysicalHashJoin>) {
                return std::make_unique<HashJoinOp>(node, build_operator(*node.left, ctx),
                                                    build_operator(*node.right, ctx), ctx);
            } else if constexpr (std::is_same_v<N, PhysicalNestedLoopJoin>) {
                return std::make_unique<NestedLoopJoinOp>(node, build_operator(*node.left, ctx),
                                                          build_operator(*node.right, ctx), ctx);
            } else if constexpr (std::is_same_v<N, PhysicalHashAggregate>) {
                return std::make_unique<HashAggregateOp>(node, build_operator(*node.input, ctx), ctx);
            } else if constexpr (std::is_same_v<N, PhysicalHashDistinct>) {
                return std::make_unique<HashDistinctOp>(build_operator(*node.input, ctx), width);
            } else if constexpr (std::is_same_v<N, PhysicalSort>) {
                return std::make_unique<SortOp>(node.keys, build_operator(*node.input, ctx), width, std::nullopt,
                                                std::nullopt, ctx);
            } else if constexpr (std::is_same_v<N, PhysicalTopN>) {
                return std::make_unique<SortOp>(node.keys, build_operator(*node.input, ctx), width, node.limit,
                                                node.offset, ctx);
            } else if constexpr (std::is_same_v<N, PhysicalLimit>) {
                return std::make_unique<LimitOp>(node, build_operator(*node.input, ctx), ctx);
            } else if constexpr (std::is_same_v<N, PhysicalInsert>) {
                return std::make_unique<InsertOp>(node, build_operator(*node.input, ctx), ctx);
            } else if constexpr (std::is_same_v<N, PhysicalUpdate>) {
                return std::make_unique<UpdateOp>(node, build_operator(*node.input, ctx), ctx);
            } else if constexpr (std::is_same_v<N, PhysicalDelete>) {
                return std::make_unique<DeleteOp>(node, build_operator(*node.input, ctx), ctx);
            } else {
                raise(SqlErrc::unsupported, "DDL is executed by the session, not the operator tree");
            }
        },
        plan.node);
}

}  // namespace blackbox::storage::sql::detail
