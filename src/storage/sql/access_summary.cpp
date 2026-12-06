#include "access_summary.hpp"

#include "plan_walk.hpp"

#include <algorithm>
#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>

namespace blackbox::storage::sql {

std::string_view to_string(AccessAction action) noexcept {
    switch (action) {
        case AccessAction::select: return "select";
        case AccessAction::insert: return "insert";
        case AccessAction::update: return "update";
        case AccessAction::delete_: return "delete";
        case AccessAction::create_table: return "create_table";
        case AccessAction::create_index: return "create_index";
    }
    return "unknown";
}

const TableUse* StatementAccess::find(std::string_view table, AccessAction action) const noexcept {
    for (const TableUse& use : tables) {
        if (use.table == table && use.action == action) {
            return &use;
        }
    }
    return nullptr;
}

namespace detail {
namespace {

struct Use {
    std::set<std::string> read;
    std::set<std::string> written;
};

class Summarizer {
public:
    void plan(const PhysicalPlan& node) {
        std::visit([&](const auto& n) { visit(n); }, node.node);
        for_each_physical_expr(node, [&](const BoundExpr& e) { subqueries(e); });
        for_each_physical_input(node, [&](const PhysicalPlan& input) { plan(input); });
    }

    [[nodiscard]] StatementAccess finish() {
        StatementAccess out;
        for (auto& [key, use] : uses_) {
            TableUse table_use;
            table_use.table = key.first;
            table_use.action = key.second;
            table_use.columns_read.assign(use.read.begin(), use.read.end());
            table_use.columns_written.assign(use.written.begin(), use.written.end());
            out.tables.push_back(std::move(table_use));
        }
        return out;
    }

private:
    using Key = std::pair<std::string, AccessAction>;

    Use& use(const TableSchema& table, AccessAction action) { return uses_[Key{table.name, action}]; }

    static void column_refs(const BoundExpr& e, const TableSchema& table, std::set<std::string>& into) {
        if (const auto* ref = std::get_if<BoundColumnRef>(&e.node)) {
            if (ref->index < table.columns.size()) {
                into.insert(table.columns[ref->index].name);
            }
        }
        for_each_child(e, [&](const BoundExpr& child) { column_refs(child, table, into); });
    }

    /// Subquery plans hide inside expressions of any node.
    void subqueries(const BoundExpr& e) {
        if (const auto* sub = std::get_if<BoundSubquery>(&e.node)) {
            if (sub->physical) {
                plan(*sub->physical);
            }
        }
        for_each_child(e, [&](const BoundExpr& child) { subqueries(child); });
    }

    template <typename Scan>
    void scan(const Scan& node, const std::vector<std::uint32_t>& key_columns) {
        const TableSchema& table = *node.table;
        // A for_update scan finds the rows of the statement's UPDATE / DELETE (only ever of its
        // target table): its output feeds the write, not the client, so only what its
        // predicates examine counts as read. A plain scan reads everything it outputs.
        const bool finds_write_rows = node.for_update && write_ && write_->second == &table;
        Use& u = use(table, finds_write_rows ? write_->first : AccessAction::select);
        if (!finds_write_rows) {
            for (const std::uint32_t column : node.columns) {
                if (column < table.columns.size()) {
                    u.read.insert(table.columns[column].name);
                }
            }
        }
        for (const std::uint32_t column : key_columns) {
            if (column < table.columns.size()) {
                u.read.insert(table.columns[column].name);
            }
        }
        if (node.filter) {
            column_refs(*node.filter, table, u.read);
        }
    }

    void visit(const PhysicalSeqScan& node) { scan(node, {}); }
    void visit(const PhysicalIndexScan& node) {
        // Seeking on index columns reveals their values just as a predicate on them does.
        const std::size_t keyed_count = std::min(node.index.columns.size(),
                                                 node.equal_keys.size() + ((node.lower || node.upper) ? 1u : 0u));
        const std::vector<std::uint32_t> keyed(node.index.columns.begin(),
                                               node.index.columns.begin() + static_cast<std::ptrdiff_t>(keyed_count));
        scan(node, keyed);
    }
    void visit(const PhysicalInsert& node) {
        Use& u = use(*node.table, AccessAction::insert);
        for (const ColumnSchema& column : node.table->columns) {
            u.written.insert(column.name);
        }
        for (const BoundExpr& check : node.checks) {
            column_refs(check, *node.table, u.read);
        }
    }
    void visit(const PhysicalUpdate& node) {
        Use& u = use(*node.table, AccessAction::update);
        for (const BoundAssignment& assignment : node.assignments) {
            if (assignment.column < node.table->columns.size()) {
                u.written.insert(node.table->columns[assignment.column].name);
            }
            // Assignments are evaluated over the full table row.
            column_refs(assignment.value, *node.table, u.read);
        }
        for (const BoundExpr& check : node.checks) {
            column_refs(check, *node.table, u.read);
        }
        write_ = {AccessAction::update, node.table.get()};
        filters_above_scan(*node.input, u.read);
    }
    void visit(const PhysicalDelete& node) {
        Use& u = use(*node.table, AccessAction::delete_);
        write_ = {AccessAction::delete_, node.table.get()};
        filters_above_scan(*node.input, u.read);
    }
    template <typename N>
    void visit(const N&) {}

    /// The input of UPDATE / DELETE is the target's for_update scan, possibly under Filters
    /// whose predicates are over the scan's output row: attribute their columns to the write.
    void filters_above_scan(const PhysicalPlan& input, std::set<std::string>& read) {
        std::vector<const BoundExpr*> predicates;
        const PhysicalPlan* at = &input;
        while (const auto* filter = std::get_if<PhysicalFilter>(&at->node)) {
            predicates.push_back(&filter->predicate);
            at = filter->input.get();
        }
        const TableSchema* table = nullptr;
        const std::vector<std::uint32_t>* output = nullptr;
        if (const auto* seq = std::get_if<PhysicalSeqScan>(&at->node)) {
            table = seq->table.get();
            output = &seq->columns;
        } else if (const auto* index = std::get_if<PhysicalIndexScan>(&at->node)) {
            table = index->table.get();
            output = &index->columns;
        }
        if (table == nullptr) {
            return;
        }
        for (const BoundExpr* predicate : predicates) {
            mapped_refs(*predicate, *table, *output, read);
        }
    }

    /// Column refs that are positions in a scan's output row (`output` maps them to table columns).
    static void mapped_refs(const BoundExpr& e, const TableSchema& table, const std::vector<std::uint32_t>& output,
                            std::set<std::string>& into) {
        if (const auto* ref = std::get_if<BoundColumnRef>(&e.node)) {
            if (ref->index < output.size() && output[ref->index] < table.columns.size()) {
                into.insert(table.columns[output[ref->index]].name);
            }
        }
        for_each_child(e, [&](const BoundExpr& child) { mapped_refs(child, table, output, into); });
    }

    std::map<Key, Use> uses_;
    /// The statement's UPDATE / DELETE and its target table.
    std::optional<std::pair<AccessAction, const TableSchema*>> write_;
};

}  // namespace

StatementAccess summarize_access(const PhysicalPlan& plan) {
    Summarizer summarizer;
    summarizer.plan(plan);
    return summarizer.finish();
}

StatementAccess summarize_ddl(const LogicalPlan& plan) {
    StatementAccess out;
    TableUse use;
    if (const auto* create = std::get_if<LogicalCreateTable>(&plan.node)) {
        use.table = create->schema.name;
        use.action = AccessAction::create_table;
        for (const ColumnSchema& column : create->schema.columns) {
            use.columns_written.push_back(column.name);
        }
    } else if (const auto* index = std::get_if<LogicalCreateIndex>(&plan.node)) {
        use.table = index->table->name;
        use.action = AccessAction::create_index;
        // An index materializes (and its uniqueness check reveals) the indexed columns.
        for (const std::uint32_t column : index->index.columns) {
            if (column < index->table->columns.size()) {
                use.columns_read.push_back(index->table->columns[column].name);
            }
        }
    } else {
        return out;
    }
    std::sort(use.columns_read.begin(), use.columns_read.end());
    use.columns_read.erase(std::unique(use.columns_read.begin(), use.columns_read.end()), use.columns_read.end());
    std::sort(use.columns_written.begin(), use.columns_written.end());
    use.columns_written.erase(std::unique(use.columns_written.begin(), use.columns_written.end()),
                              use.columns_written.end());
    out.tables.push_back(std::move(use));
    return out;
}

}  // namespace detail
}  // namespace blackbox::storage::sql
