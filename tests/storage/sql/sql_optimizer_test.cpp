#include "blackbox/storage/sql/binder.hpp"
#include "blackbox/storage/sql/optimizer.hpp"
#include "blackbox/storage/sql/parser.hpp"
#include "blackbox/storage/sql/statistics.hpp"

#include <gtest/gtest.h>

#include <random>
#include <string>
#include <type_traits>
#include <vector>

namespace blackbox::storage::sql {
namespace {

// ---------------------------------------------------------------------------------------------
// Structural validation: every column reference must point inside the row its operator sees.
// ---------------------------------------------------------------------------------------------

using Row = std::vector<LogicalType>;

Row row_of(const std::vector<OutputColumn>& columns) {
    Row row;
    for (const OutputColumn& column : columns) {
        row.push_back(column.type);
    }
    return row;
}

Row table_row(const TableSchema& table) {
    Row row;
    for (const ColumnSchema& column : table.columns) {
        row.push_back(column.type);
    }
    return row;
}

void validate_plan(const PhysicalPlan& plan, std::vector<Row>& outer);

/// Every column reference must be inside the row its operator evaluates and have that column's
/// type; outer references likewise against the enclosing query's row.
void validate_expr(const BoundExpr& e, const Row& row, std::vector<Row>& outer) {
    if (const auto* column = std::get_if<BoundColumnRef>(&e.node)) {
        ASSERT_LT(column->index, row.size()) << "column " << column->name;
        ASSERT_EQ(to_string(row[column->index]), to_string(e.type)) << "column " << column->name;
    }
    if (const auto* ref = std::get_if<BoundOuterRef>(&e.node)) {
        ASSERT_GE(outer.size(), ref->depth) << "outer reference " << ref->name;
        const Row& enclosing = outer[outer.size() - ref->depth];
        ASSERT_LT(ref->index, enclosing.size()) << "outer reference " << ref->name;
        ASSERT_EQ(to_string(enclosing[ref->index]), to_string(e.type)) << "outer reference " << ref->name;
    }
    if (const auto* subquery = std::get_if<BoundSubquery>(&e.node)) {
        ASSERT_NE(subquery->physical, nullptr) << "subquery was not optimized";
        outer.push_back(row);
        validate_plan(*subquery->physical, outer);
        outer.pop_back();
        if (subquery->kind != SubqueryKind::exists) {
            ASSERT_EQ(subquery->physical->columns.size(), 1U);
        }
    }
    const auto sub = [&](const BoundExpr& child) { validate_expr(child, row, outer); };
    std::visit(
        [&](const auto& node) {
            using N = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<N, BoundUnary> || std::is_same_v<N, BoundCast> ||
                          std::is_same_v<N, BoundIsNull>) {
                sub(*node.operand);
            } else if constexpr (std::is_same_v<N, BoundBinary>) {
                sub(*node.lhs);
                sub(*node.rhs);
            } else if constexpr (std::is_same_v<N, BoundLogical>) {
                for (const BoundExpr& o : node.operands) {
                    sub(o);
                }
            } else if constexpr (std::is_same_v<N, BoundBetween>) {
                sub(*node.operand);
                sub(*node.low);
                sub(*node.high);
            } else if constexpr (std::is_same_v<N, BoundInList>) {
                sub(*node.operand);
                for (const BoundExpr& item : node.items) {
                    sub(item);
                }
            } else if constexpr (std::is_same_v<N, BoundLike>) {
                sub(*node.operand);
                sub(*node.pattern);
            } else if constexpr (std::is_same_v<N, BoundCase>) {
                if (node.operand) {
                    sub(**node.operand);
                }
                for (const BoundWhen& when : node.whens) {
                    sub(*when.condition);
                    sub(*when.result);
                }
                if (node.else_result) {
                    sub(**node.else_result);
                }
            } else if constexpr (std::is_same_v<N, BoundFunction> || std::is_same_v<N, BoundAggregate>) {
                for (const BoundExpr& arg : node.args) {
                    sub(arg);
                }
            } else if constexpr (std::is_same_v<N, BoundSubquery>) {
                if (node.operand) {
                    sub(**node.operand);
                }
            }
        },
        e.node);
}

void validate_all(const std::vector<BoundExpr>& exprs, const Row& row, std::vector<Row>& outer) {
    for (const BoundExpr& e : exprs) {
        validate_expr(e, row, outer);
    }
}

void validate_plan(const PhysicalPlan& plan, std::vector<Row>& outer) {
    const Row none;
    std::visit(
        [&](const auto& node) {
            using N = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<N, PhysicalSeqScan> || std::is_same_v<N, PhysicalIndexScan>) {
                const Row full = table_row(*node.table);
                if (node.filter) {
                    validate_expr(*node.filter, full, outer);
                }
                ASSERT_EQ(plan.columns.size(), node.columns.size());
                for (std::size_t i = 0; i < node.columns.size(); ++i) {
                    ASSERT_LT(node.columns[i], full.size());
                    ASSERT_EQ(plan.columns[i].type, full[node.columns[i]]);
                }
                if constexpr (std::is_same_v<N, PhysicalIndexScan>) {
                    ASSERT_LE(node.equal_keys.size(), node.index.columns.size());
                    validate_all(node.equal_keys, none, outer);  // keys never read the scanned row
                    if (node.lower) {
                        validate_expr(node.lower->value, none, outer);
                    }
                    if (node.upper) {
                        validate_expr(node.upper->value, none, outer);
                    }
                }
            } else if constexpr (std::is_same_v<N, PhysicalValues>) {
                for (const auto& values : node.rows) {
                    ASSERT_EQ(values.size(), plan.columns.size());
                    validate_all(values, none, outer);
                }
            } else if constexpr (std::is_same_v<N, PhysicalHashJoin> || std::is_same_v<N, PhysicalNestedLoopJoin>) {
                validate_plan(*node.left, outer);
                validate_plan(*node.right, outer);
                const Row l = row_of(node.left->columns);
                const Row r = row_of(node.right->columns);
                Row both = l;
                both.insert(both.end(), r.begin(), r.end());
                ASSERT_EQ(row_of(plan.columns), both);
                if constexpr (std::is_same_v<N, PhysicalHashJoin>) {
                    ASSERT_EQ(node.left_keys.size(), node.right_keys.size());
                    ASSERT_FALSE(node.left_keys.empty());
                    validate_all(node.left_keys, l, outer);
                    validate_all(node.right_keys, r, outer);
                    for (std::size_t k = 0; k < node.left_keys.size(); ++k) {
                        ASSERT_EQ(node.left_keys[k].type, node.right_keys[k].type);
                    }
                    if (node.residual) {
                        validate_expr(*node.residual, both, outer);
                    }
                } else if (node.condition) {
                    validate_expr(*node.condition, both, outer);
                }
            } else if constexpr (std::is_same_v<N, PhysicalCreateTable> || std::is_same_v<N, PhysicalCreateIndex>) {
                ASSERT_TRUE(plan.columns.empty());
            } else {
                validate_plan(*node.input, outer);
                const Row in = row_of(node.input->columns);
                if constexpr (std::is_same_v<N, PhysicalFilter>) {
                    validate_expr(node.predicate, in, outer);
                    ASSERT_EQ(row_of(plan.columns), in);
                } else if constexpr (std::is_same_v<N, PhysicalProject>) {
                    validate_all(node.exprs, in, outer);
                    ASSERT_EQ(plan.columns.size(), node.exprs.size());
                    for (std::size_t i = 0; i < node.exprs.size(); ++i) {
                        ASSERT_EQ(plan.columns[i].type, node.exprs[i].type) << plan.columns[i].name;
                    }
                } else if constexpr (std::is_same_v<N, PhysicalHashAggregate>) {
                    validate_all(node.groups, in, outer);
                    validate_all(node.aggregates, in, outer);
                    ASSERT_EQ(plan.columns.size(), node.groups.size() + node.aggregates.size());
                } else if constexpr (std::is_same_v<N, PhysicalSort> || std::is_same_v<N, PhysicalTopN>) {
                    for (const SortKey& key : node.keys) {
                        validate_expr(key.expr, in, outer);
                    }
                    ASSERT_EQ(row_of(plan.columns), in);
                } else if constexpr (std::is_same_v<N, PhysicalInsert>) {
                    ASSERT_EQ(in, table_row(*node.table));
                    validate_all(node.checks, in, outer);
                } else if constexpr (std::is_same_v<N, PhysicalUpdate>) {
                    ASSERT_EQ(in, table_row(*node.table));
                    for (const BoundAssignment& a : node.assignments) {
                        validate_expr(a.value, in, outer);
                        ASSERT_EQ(a.value.type, node.table->columns[a.column].type);
                    }
                    validate_all(node.checks, in, outer);
                } else if constexpr (std::is_same_v<N, PhysicalHashDistinct> || std::is_same_v<N, PhysicalLimit>) {
                    ASSERT_EQ(row_of(plan.columns), in);
                }
            }
        },
        plan.node);
    ASSERT_GE(plan.rows, 0.0);
    ASSERT_GE(plan.cost, 0.0);
}

// ---------------------------------------------------------------------------------------------
// Fixture: a schema with statistics
// ---------------------------------------------------------------------------------------------

Value date(std::string_view text) { return Value{*parse_date(text)}; }

ColumnStatistics column(double distinct, std::optional<Value> min = std::nullopt,
                        std::optional<Value> max = std::nullopt, double nulls = 0.0) {
    return ColumnStatistics{distinct, nulls, std::move(min), std::move(max), 0.0};
}

class SqlOptimizer : public ::testing::Test {
protected:
    void SetUp() override {
        exec("CREATE TABLE users (id BIGINT PRIMARY KEY, name VARCHAR(40) NOT NULL, age SMALLINT, "
             "email TEXT UNIQUE, city TEXT, balance DECIMAL(10, 2))");
        exec("CREATE TABLE orders (id BIGINT PRIMARY KEY, user_id BIGINT NOT NULL REFERENCES users, "
             "total DECIMAL(12, 2) NOT NULL, placed DATE, status TEXT)");
        exec("CREATE INDEX orders_user ON orders (user_id)");
        exec("CREATE INDEX orders_status_placed ON orders (status, placed)");
        exec("CREATE TABLE items (order_id BIGINT, sku TEXT, qty INT)");
        exec("CREATE TABLE countries (code CHAR(2) PRIMARY KEY, name TEXT)");

        stats.set(catalog.find_table("users")->id,
                  TableStatistics{100'000,
                                  {column(100'000, Value{std::int64_t{1}}, Value{std::int64_t{100'000}}),
                                   column(90'000), column(80, Value{std::int64_t{0}}, Value{std::int64_t{99}}, 0.1),
                                   column(100'000), column(50), column(10'000)}});
        stats.set(catalog.find_table("orders")->id,
                  TableStatistics{1'000'000,
                                  {column(1'000'000, Value{std::int64_t{1}}, Value{std::int64_t{1'000'000}}),
                                   column(100'000), column(100'000, Value{Decimal{0, 2}}, Value{Decimal{100'000, 2}}),
                                   column(1'826, date("2020-01-01"), date("2024-12-31")), column(5)}});
        stats.set(catalog.find_table("items")->id,
                  TableStatistics{3'000'000, {column(1'000'000), column(5'000), column(20)}});
        stats.set(catalog.find_table("countries")->id, TableStatistics{200, {column(200), column(200)}});
    }

    void exec(std::string_view sql) {
        const BoundStatement bound = bind(sql);
        if (const auto* table = std::get_if<LogicalCreateTable>(&bound.plan.node)) {
            ASSERT_TRUE(catalog.create_table(table->schema).ok());
        } else {
            const auto& index = std::get<LogicalCreateIndex>(bound.plan.node);
            ASSERT_TRUE(catalog.create_index(index.table->name, index.index).ok());
        }
    }

    BoundStatement bind(std::string_view sql) {
        SqlResult<BoundStatement> result = plan_query(catalog, sql);
        EXPECT_TRUE(result.ok()) << (result.ok() ? "" : format_error(result.error(), sql));
        return result.ok() ? std::move(result).value() : BoundStatement{};
    }

    PhysicalPlan optimize(std::string_view sql, OptimizerOptions options = {}) {
        const BoundStatement bound = bind(sql);
        PhysicalPlan plan = Optimizer(&stats, options).optimize(bound.plan);
        std::vector<Row> outer;
        validate_plan(plan, outer);
        EXPECT_EQ(plan.columns, bound.plan.columns) << sql;
        return plan;
    }

    std::string shape(std::string_view sql, OptimizerOptions options = {}) {
        return explain(optimize(sql, options), /*show_costs=*/false);
    }

    Catalog catalog;
    StatisticsCatalog stats;
};

// ---------------------------------------------------------------------------------------------
// Rule-based rewrites
// ---------------------------------------------------------------------------------------------

TEST_F(SqlOptimizer, PredicatesMoveIntoScansAndColumnsArePruned) {
    EXPECT_EQ(shape("SELECT name FROM users WHERE age > 90 AND city = 'Oslo'"),
              "SeqScan users columns=[name] filter=((CAST(users.age AS INTEGER) > 90) AND (users.city = 'Oslo'))\n");
    OptimizerOptions off;
    off.predicate_pushdown = false;
    off.projection_pruning = false;
    EXPECT_EQ(shape("SELECT name FROM users WHERE age > 90 AND city = 'Oslo'", off),
              "Project [users.name]\n"
              "  Filter ((CAST(users.age AS INTEGER) > 90) AND (users.city = 'Oslo'))\n"
              "    SeqScan users columns=[id, name, age, email, city, balance]\n");
}

TEST_F(SqlOptimizer, ConstantFolding) {
    EXPECT_EQ(shape("SELECT name FROM users WHERE 1 = 0"), "Values (no rows)\n");
    EXPECT_EQ(shape("SELECT name FROM users WHERE NULL AND id > 0"), "Values (no rows)\n");
    EXPECT_EQ(shape("SELECT name FROM users WHERE (1 < 2 OR id > 5) AND NOT FALSE AND id = 3"),
              "IndexScan users index=users_pkey keys=(id = 3) columns=[name]\n");
    // A false ON condition of a LEFT JOIN empties only the nullable side.
    EXPECT_EQ(shape("SELECT u.name, c.name FROM users u LEFT JOIN countries c ON 1 = 2"),
              "NestedLoopJoin LEFT\n"
              "  SeqScan users AS u columns=[name]\n"
              "  Values (no rows)\n");
}

TEST_F(SqlOptimizer, PushdownThroughJoinsAggregatesAndDerivedTables) {
    // Cross join + WHERE equality -> inner hash join; single-table conjuncts reach their scans.
    EXPECT_EQ(shape("SELECT u.name, o.total FROM users u, orders o WHERE o.user_id = u.id AND u.city = 'Oslo' "
                    "AND o.total > 999"),
              "Project [u.name, o.total]\n"
              "  HashJoin INNER keys=[u.id = o.user_id]\n"
              "    SeqScan users AS u columns=[id, name] filter=(u.city = 'Oslo')\n"
              "    SeqScan orders AS o columns=[user_id, total] filter=(o.total > 999.00)\n");
    // Grouping-key predicates go below the aggregate; aggregate predicates stay above it.
    EXPECT_EQ(shape("SELECT * FROM (SELECT city, count(*) AS n FROM users GROUP BY city) t "
                    "WHERE t.city = 'Oslo' AND t.n > 5"),
              "Filter (t.n > 5)\n"
              "  HashAggregate groups=[users.city] aggregates=[count(*)]\n"
              "    SeqScan users columns=[city] filter=(users.city = 'Oslo')\n");
    // Not through LIMIT.
    EXPECT_EQ(shape("SELECT * FROM (SELECT id FROM users LIMIT 10) t WHERE t.id > 5"),
              "Filter (t.id > 5)\n"
              "  Limit limit=10\n"
              "    SeqScan users columns=[id]\n");
    // Computed projections are substituted.
    EXPECT_EQ(shape("SELECT * FROM (SELECT id, age + 1 AS next FROM users) t WHERE t.next = 30"),
              "Project [users.id, (CAST(users.age AS INTEGER) + 1)]\n"
              "  SeqScan users columns=[id, age] filter=((CAST(users.age AS INTEGER) + 1) = 30)\n");
}

TEST_F(SqlOptimizer, OuterJoinRules) {
    // A NULL-rejecting WHERE on the right side turns the LEFT JOIN into an inner join.
    EXPECT_EQ(shape("SELECT u.name FROM users u LEFT JOIN orders o ON o.user_id = u.id WHERE o.total > 999"),
              "Project [u.name]\n"
              "  HashJoin INNER keys=[u.id = o.user_id]\n"
              "    SeqScan users AS u columns=[id, name]\n"
              "    SeqScan orders AS o columns=[user_id] filter=(o.total > 999.00)\n");
    // IS NULL is not NULL-rejecting: the LEFT JOIN stays and the predicate stays above it.
    EXPECT_EQ(shape("SELECT u.name FROM users u LEFT JOIN orders o ON o.user_id = u.id WHERE o.total IS NULL"),
              "Project [u.name]\n"
              "  Filter (o.total IS NULL)\n"
              "    HashJoin LEFT keys=[u.id = o.user_id]\n"
              "      SeqScan users AS u columns=[id, name]\n"
              "      SeqScan orders AS o columns=[user_id, total]\n");
    // ON conditions on the nullable side filter that side; WHERE on the preserved side moves down.
    EXPECT_EQ(shape("SELECT u.name FROM users u LEFT JOIN orders o ON o.user_id = u.id AND o.status = 'open' "
                    "WHERE u.age > 90"),
              "Project [u.name]\n"
              "  HashJoin LEFT keys=[u.id = o.user_id]\n"
              "    SeqScan users AS u columns=[id, name] filter=(CAST(u.age AS INTEGER) > 90)\n"
              "    SeqScan orders AS o columns=[user_id] filter=(o.status = 'open')\n");
    // RIGHT JOIN is planned as the mirrored LEFT JOIN.
    EXPECT_EQ(shape("SELECT c.name FROM users u RIGHT JOIN countries c ON u.city = c.name"),
              "Project [c.name]\n"
              "  HashJoin LEFT keys=[c.name = u.city]\n"
              "    SeqScan countries AS c columns=[name]\n"
              "    SeqScan users AS u columns=[city]\n");
}

TEST_F(SqlOptimizer, RightJoinKeepsLogicalColumnOrder) {
    // Mirroring RIGHT into LEFT swaps the inputs; references above must still find their columns.
    EXPECT_EQ(shape("SELECT c.code, u.email, c.name FROM users u RIGHT JOIN countries c ON u.city = c.name"),
              "Project [c.code, u.email, c.name]\n"
              "  HashJoin LEFT keys=[c.name = u.city]\n"
              "    SeqScan countries AS c columns=[code, name]\n"
              "    SeqScan users AS u columns=[email, city]\n");
}

TEST_F(SqlOptimizer, ProjectionPruningDropsUnusedWork) {
    EXPECT_EQ(shape("SELECT city FROM (SELECT city, count(*), sum(balance) FROM users GROUP BY city) t"),
              "HashAggregate groups=[users.city] aggregates=[]\n"
              "  SeqScan users columns=[city]\n");
    EXPECT_EQ(shape("SELECT count(*) FROM orders"),
              "HashAggregate groups=[] aggregates=[count(*)]\n"
              "  SeqScan orders columns=[]\n");
}

// ---------------------------------------------------------------------------------------------
// Cost-based choices
// ---------------------------------------------------------------------------------------------

TEST_F(SqlOptimizer, IndexSelection) {
    EXPECT_EQ(shape("SELECT name FROM users WHERE id = 42"),
              "IndexScan users index=users_pkey keys=(id = 42) columns=[name]\n");
    EXPECT_EQ(shape("SELECT name FROM users WHERE email = 'a@b.c' AND age > 3"),
              "IndexScan users index=users_key1 keys=(email = 'a@b.c') columns=[name] "
              "filter=(CAST(users.age AS INTEGER) > 3)\n");
    // A narrow range uses the index; a wide one scans.
    EXPECT_EQ(shape("SELECT name FROM users WHERE id BETWEEN 100 AND 200"),
              "IndexScan users index=users_pkey keys=(id >= 100, id <= 200) columns=[name]\n");
    EXPECT_EQ(shape("SELECT name FROM users WHERE id > 10"),
              "SeqScan users columns=[name] filter=(users.id > 10)\n");
    // Composite index: equality on the first column, range on the second.
    EXPECT_EQ(shape("SELECT id FROM orders WHERE status = 'open' AND placed >= '2024-12-01'"),
              "IndexScan orders index=orders_status_placed keys=(status = 'open', placed >= DATE '2024-12-01') "
              "columns=[id]\n");
    // Without its leading column the composite index is unusable.
    EXPECT_EQ(shape("SELECT id FROM orders WHERE placed = '2024-12-01'"),
              "SeqScan orders columns=[id] filter=(orders.placed = DATE '2024-12-01')\n");
    // Parameters are index keys too.
    EXPECT_EQ(shape("SELECT total FROM orders WHERE user_id = ?"),
              "IndexScan orders index=orders_user keys=(user_id = $1) columns=[total]\n");
    OptimizerOptions no_index;
    no_index.index_selection = false;
    EXPECT_EQ(shape("SELECT name FROM users WHERE id = 42", no_index),
              "SeqScan users columns=[name] filter=(users.id = 42)\n");
}

TEST_F(SqlOptimizer, IndexChoiceFollowsStatistics) {
    // A status matching 1 row in 5 is not worth an index; with 100,000 statuses it is.
    EXPECT_EQ(shape("SELECT id FROM orders WHERE status = 'open'"),
              "SeqScan orders columns=[id] filter=(orders.status = 'open')\n");
    TableStatistics skewed = *stats.get(catalog.find_table("orders")->id);
    skewed.columns[4].distinct_count = 100'000;
    stats.set(catalog.find_table("orders")->id, skewed);
    EXPECT_EQ(shape("SELECT id FROM orders WHERE status = 'open'"),
              "IndexScan orders index=orders_status_placed keys=(status = 'open') columns=[id]\n");
    // A value outside the column's [min, max] matches nothing, so the index is cheapest.
    EXPECT_EQ(shape("SELECT name FROM users WHERE age = 120"),
              "SeqScan users columns=[name] filter=(CAST(users.age AS INTEGER) = 120)\n");  // no index on age
    const PhysicalPlan none = optimize("SELECT name FROM users WHERE age = 120");
    EXPECT_LT(none.rows, 1.0);
}

TEST_F(SqlOptimizer, IndexesWithoutStatistics) {
    StatisticsCatalog empty;
    const BoundStatement bound = bind("SELECT name FROM users WHERE id = 42");
    const PhysicalPlan plan = Optimizer(&empty).optimize(bound.plan);
    EXPECT_EQ(explain(plan, false), "IndexScan users index=users_pkey keys=(id = 42) columns=[name]\n");
    EXPECT_EQ(explain(Optimizer().optimize(bind("SELECT name FROM users").plan), false),
              "SeqScan users columns=[name]\n");
}

TEST_F(SqlOptimizer, HashJoinBuildsOnTheSmallerInput) {
    const PhysicalPlan plan = optimize("SELECT u.name, o.total FROM orders o JOIN users u ON o.user_id = u.id "
                                       "WHERE u.city = 'Oslo'");
    // users after the city filter (~2,000 rows) is smaller than orders (1,000,000), so it is
    // the build (right) input whatever the FROM order.
    EXPECT_EQ(explain(plan, false),
              "Project [u.name, o.total]\n"
              "  HashJoin INNER keys=[o.user_id = u.id]\n"
              "    SeqScan orders AS o columns=[user_id, total]\n"
              "    SeqScan users AS u columns=[id, name] filter=(u.city = 'Oslo')\n");
    const auto& join = plan.as<PhysicalProject>().input->as<PhysicalHashJoin>();
    EXPECT_LT(join.right->rows, join.left->rows);
    EXPECT_NEAR(join.right->rows, 2'000.0, 1.0);
    EXPECT_NEAR(plan.rows, 20'000.0, 1.0);  // 1e6 * 2e3 / 1e5
}

TEST_F(SqlOptimizer, NestedLoopForNonEquiJoins) {
    EXPECT_EQ(shape("SELECT u.name FROM users u JOIN countries c ON u.city > c.name"),
              "Project [u.name]\n"
              "  NestedLoopJoin INNER ON (u.city > c.name)\n"
              "    SeqScan users AS u columns=[name, city]\n"
              "    SeqScan countries AS c columns=[name]\n");
    OptimizerOptions no_hash;
    no_hash.hash_joins = false;
    EXPECT_EQ(shape("SELECT u.name FROM users u JOIN orders o ON o.user_id = u.id", no_hash),
              "Project [u.name]\n"
              "  NestedLoopJoin INNER ON (o.user_id = u.id)\n"
              "    SeqScan orders AS o columns=[user_id]\n"
              "    SeqScan users AS u columns=[id, name]\n");
}

TEST_F(SqlOptimizer, JoinReordering) {
    // Written worst-first: the selective users lookup should be joined to orders before the
    // 3,000,000-row items table, not after a huge items x orders join.
    const std::string sql =
        "SELECT i.sku FROM items i JOIN orders o ON i.order_id = o.id JOIN users u ON o.user_id = u.id "
        "WHERE u.id = 7";
    EXPECT_EQ(shape(sql),
              "Project [i.sku]\n"
              "  HashJoin INNER keys=[i.order_id = o.id]\n"
              "    SeqScan items AS i columns=[order_id, sku]\n"
              // One users row: scanning orders against it beats building a hash table.
              "    NestedLoopJoin INNER ON (o.user_id = u.id)\n"
              "      SeqScan orders AS o columns=[id, user_id]\n"
              "      IndexScan users AS u index=users_pkey keys=(id = 7) columns=[id]\n");
    OptimizerOptions fixed;
    fixed.join_reordering = false;
    const PhysicalPlan reordered = optimize(sql);
    const PhysicalPlan unordered = optimize(sql, fixed);
    EXPECT_LT(reordered.cost, unordered.cost);

    // Cross products are avoided when the join graph allows it: countries connects only to
    // users, so it is not joined first with orders.
    const std::string chain = "SELECT 1 FROM countries c, orders o, users u WHERE c.name = u.city AND o.user_id = u.id";
    const PhysicalPlan plan = optimize(chain);
    EXPECT_EQ(explain(plan, false).find("NestedLoopJoin"), std::string::npos);  // no cross product
}

TEST_F(SqlOptimizer, GreedyOrderingForManyTables) {
    std::string sql = "SELECT count(*) FROM users u0";
    for (int i = 1; i < 12; ++i) {
        sql += " JOIN users u" + std::to_string(i) + " ON u" + std::to_string(i) + ".id = u" + std::to_string(i - 1) +
               ".id";
    }
    OptimizerOptions greedy;
    greedy.exhaustive_join_limit = 4;
    const PhysicalPlan plan = optimize(sql, greedy);
    EXPECT_EQ(explain(plan, false).find("NestedLoopJoin"), std::string::npos);
    // 65 tables exceed the bitmask; they are joined in the written order instead.
    std::string many = "SELECT 1 FROM countries c0";
    for (int i = 1; i < 65; ++i) {
        many += " JOIN countries c" + std::to_string(i) + " ON c" + std::to_string(i) + ".code = c0.code";
    }
    ParserOptions parser;
    parser.max_height = 1000;
    SqlResult<Statement> statement = parse_statement(many, parser);
    ASSERT_TRUE(statement.ok());
    SqlResult<BoundStatement> bound = Binder(catalog).bind(statement.value());
    ASSERT_TRUE(bound.ok());
    const PhysicalPlan wide = Optimizer(&stats).optimize(bound.value().plan);
    std::vector<Row> outer;
    validate_plan(wide, outer);
}

TEST_F(SqlOptimizer, TopNAndSorts) {
    EXPECT_EQ(shape("SELECT name FROM users ORDER BY age DESC LIMIT 10"),
              "Project [name]\n"
              "  TopN [users.age DESC] limit=10\n"
              "    SeqScan users columns=[name, age]\n");
    EXPECT_EQ(shape("SELECT name FROM users ORDER BY name"),
              "Sort [name]\n"
              "  SeqScan users columns=[name]\n");
    EXPECT_EQ(shape("SELECT DISTINCT city FROM users LIMIT 3 OFFSET 1"),
              "Limit limit=3 offset=1\n"
              "  HashDistinct\n"
              "    SeqScan users columns=[city]\n");
}

TEST_F(SqlOptimizer, CorrelatedSubqueriesUseIndexes) {
    // The EXISTS filter moves into the users scan; inside, the outer column is the index key.
    EXPECT_EQ(shape("SELECT name FROM users u WHERE u.age > 90 AND EXISTS "
                    "(SELECT 1 FROM orders o WHERE o.user_id = u.id AND o.total > 500)"),
              "SeqScan users AS u columns=[name] filter=((CAST(u.age AS INTEGER) > 90) AND EXISTS(subquery#1))\n"
              "  subquery#1:\n"
              "    Project [1]\n"
              "      IndexScan orders AS o index=orders_user keys=(user_id = ^u.id) columns=[] "
              "filter=(o.total > 500.00)\n");
    // Outer references are positions in the evaluating row: here the full users row (id = 0).
    const PhysicalPlan plan = optimize("SELECT name FROM users u WHERE EXISTS "
                                       "(SELECT 1 FROM orders o WHERE o.user_id = u.id)");
    const auto& scan = plan.as<PhysicalSeqScan>();
    const auto& subquery = scan.filter->as<BoundSubquery>();
    const auto& lookup = subquery.physical->as<PhysicalProject>().input->as<PhysicalIndexScan>();
    EXPECT_EQ(lookup.equal_keys[0].as<BoundOuterRef>().index, 0U);

    // A scalar subquery in the select list reads the projection's input row.
    const PhysicalPlan scalar = optimize("SELECT u.name, (SELECT max(o.total) FROM orders o WHERE o.user_id = u.id) "
                                         "FROM users u WHERE u.city = 'Oslo'");
    EXPECT_NE(explain(scalar, false).find("keys=(user_id = ^u.id)"), std::string::npos);
    // Two levels of correlation survive reordering and pruning.
    (void)optimize("SELECT 1 FROM users u WHERE EXISTS (SELECT 1 FROM orders o WHERE o.user_id = u.id AND EXISTS "
                   "(SELECT 1 FROM items i WHERE i.order_id = o.id AND i.qty > u.age))");
    // Uncorrelated IN subquery.
    (void)optimize("SELECT name FROM users WHERE id IN (SELECT user_id FROM orders WHERE total > 900)");
}

TEST_F(SqlOptimizer, DmlPlans) {
    EXPECT_EQ(shape("UPDATE users SET balance = 0 WHERE id = 7"),
              "Update users set [balance = 0.00]\n"
              "  IndexScan users index=users_pkey keys=(id = 7) "
              "columns=[id, name, age, email, city, balance] for_update\n");
    EXPECT_EQ(shape("DELETE FROM orders WHERE user_id = 5"),
              "Delete from orders\n"
              "  IndexScan orders index=orders_user keys=(user_id = 5) columns=[] for_update\n");
    EXPECT_EQ(shape("DELETE FROM orders WHERE 1 = 0"),
              "Delete from orders\n"
              "  Values (no rows)\n");
    EXPECT_EQ(shape("INSERT INTO countries VALUES ('no', 'Norway')"),
              "Insert into countries\n"
              "  Values ('no', 'Norway')\n");
    EXPECT_EQ(shape("INSERT INTO items (order_id, sku) SELECT id, status FROM orders WHERE id = 1"),
              "Insert into items\n"
              "  Project [id, status, NULL]\n"
              "    IndexScan orders index=orders_pkey keys=(id = 1) columns=[id, status]\n");
    EXPECT_EQ(shape("CREATE INDEX users_city ON users (city)"), "CreateIndex users_city on users [city]\n");
    EXPECT_EQ(shape("CREATE TABLE z (a INT)"), "CreateTable z\n");
}

TEST_F(SqlOptimizer, NewIndexesAreUsedOnceCreated) {
    EXPECT_EQ(shape("SELECT id FROM users WHERE city = 'Oslo' AND age = 30"),
              "SeqScan users columns=[id] filter=((users.city = 'Oslo') AND (CAST(users.age AS INTEGER) = 30))\n");
    exec("CREATE INDEX users_city_age ON users (city, age)");
    EXPECT_EQ(shape("SELECT id FROM users WHERE city = 'Oslo' AND age = 30"),
              "IndexScan users index=users_city_age keys=(city = 'Oslo', age = 30) columns=[id]\n");
}

TEST_F(SqlOptimizer, CostsAreMonotonic) {
    const PhysicalPlan point = optimize("SELECT * FROM orders WHERE id = 1");
    const PhysicalPlan range = optimize("SELECT * FROM orders WHERE id BETWEEN 1 AND 1000");
    const PhysicalPlan full = optimize("SELECT * FROM orders");
    EXPECT_LT(point.cost, range.cost);
    EXPECT_LT(range.cost, full.cost);
    EXPECT_NEAR(full.rows, 1'000'000.0, 0.5);
    EXPECT_NEAR(range.rows, 1'000.0, 5.0);
    const std::string text = explain(point);
    EXPECT_NE(text.find("(rows=1 cost="), std::string::npos) << text;
}

TEST(SqlStatistics, AnalyzeRows) {
    Catalog catalog;
    SqlResult<BoundStatement> bound = plan_query(catalog, "CREATE TABLE t (a INT, b TEXT, c DATE)");
    ASSERT_TRUE(bound.ok());
    ASSERT_TRUE(catalog.create_table(bound.value().plan.as<LogicalCreateTable>().schema).ok());
    const auto table = catalog.find_table("t");
    std::vector<std::vector<Value>> rows{
        {Value{std::int64_t{3}}, Value{std::string("x")}, date("2024-01-02")},
        {Value{std::int64_t{1}}, Value{std::string("yy")}, Value{NullValue{}}},
        {Value{std::int64_t{3}}, Value{NullValue{}}, date("2023-05-06")},
        {Value{NullValue{}}, Value{std::string("x")}, date("2024-01-02")},
    };
    const TableStatistics stats = analyze_rows(*table, rows);
    EXPECT_EQ(stats.row_count, 4.0);
    EXPECT_EQ(stats.columns[0].distinct_count, 2.0);
    EXPECT_EQ(stats.columns[0].null_fraction, 0.25);
    EXPECT_EQ(stats.columns[0].min, Value{std::int64_t{1}});
    EXPECT_EQ(stats.columns[0].max, Value{std::int64_t{3}});
    EXPECT_EQ(stats.columns[1].distinct_count, 2.0);
    EXPECT_NEAR(stats.columns[1].average_width, 4.0 / 3.0, 1e-9);
    EXPECT_EQ(stats.columns[2].min, date("2023-05-06"));
    EXPECT_EQ(stats.columns[2].max, date("2024-01-02"));

    StatisticsCatalog store;
    store.set(table->id, stats);
    EXPECT_EQ(store.get(table->id)->row_count, 4.0);
    store.erase(table->id);
    EXPECT_FALSE(store.get(table->id).has_value());
}

TEST(SqlStatistics, CompareValues) {
    EXPECT_EQ(compare_values(Value{std::int64_t{2}}, Value{Decimal{150, 2}}), 1);
    EXPECT_EQ(compare_values(Value{Decimal{150, 2}}, Value{1.5}), 0);
    EXPECT_EQ(compare_values(Value{std::string("a")}, Value{std::string("b")}), -1);
    EXPECT_EQ(compare_values(Value{Date{1}}, Value{Timestamp{86'400'000'000LL}}), 0);
    EXPECT_FALSE(compare_values(Value{std::string("a")}, Value{std::int64_t{1}}).has_value());
    EXPECT_FALSE(compare_values(Value{NullValue{}}, Value{std::int64_t{1}}).has_value());
}

// ---------------------------------------------------------------------------------------------
// Robustness: every plan the binder accepts optimizes into a structurally valid plan, with and
// without each rule.
// ---------------------------------------------------------------------------------------------

TEST_F(SqlOptimizer, EveryRuleCombinationProducesValidPlans) {
    const std::vector<std::string> corpus{
        "SELECT u.name, count(*) AS n FROM users u JOIN orders o ON o.user_id = u.id GROUP BY u.name "
        "HAVING sum(o.total) > 100 ORDER BY n DESC LIMIT 10",
        "SELECT * FROM users u FULL JOIN orders o ON o.user_id = u.id WHERE u.id IS NULL OR o.total > 5",
        "SELECT k FROM (SELECT id AS k, city FROM users) a JOIN (SELECT user_id AS k FROM orders) b USING (k)",
        "SELECT * FROM users u LEFT JOIN orders o USING (id) RIGHT JOIN items i ON i.order_id = o.id",
        "SELECT DISTINCT u.city, (SELECT count(*) FROM orders o WHERE o.user_id = u.id) FROM users u "
        "WHERE u.id IN (SELECT user_id FROM orders WHERE status = 'x') ORDER BY 1",
        "SELECT CASE WHEN age > 1 THEN name END, coalesce(email, city) FROM users WHERE id BETWEEN ? AND ? "
        "AND name LIKE 'a%' AND age IN (1, 2, 3) AND NOT (city = 'x')",
        "SELECT 1 FROM users a, users b, users c, countries d WHERE a.id = b.id AND b.age = c.age AND d.name = a.city",
        "SELECT city, avg(balance) FROM users GROUP BY city HAVING count(*) > (SELECT count(*) FROM countries)",
        "UPDATE orders SET total = total + 1 WHERE user_id IN (SELECT id FROM users WHERE city = 'Oslo') "
        "AND placed > '2024-01-01'",
        "DELETE FROM items WHERE qty < 0 OR sku IS NULL",
        "INSERT INTO orders (id, user_id, total) SELECT id, id, balance FROM users WHERE balance > 0",
        "SELECT name FROM users WHERE EXISTS (SELECT 1 FROM orders o WHERE o.user_id = users.id AND EXISTS "
        "(SELECT 1 FROM items i WHERE i.order_id = o.id AND i.qty > users.age)) ORDER BY age LIMIT 5",
        "SELECT o.status, count(DISTINCT o.user_id) FROM orders o, items i WHERE i.order_id = o.id "
        "AND i.qty BETWEEN 1 AND 3 GROUP BY o.status",
    };
    for (const std::string& sql : corpus) {
        for (int mask = 0; mask < 32; ++mask) {
            OptimizerOptions options;
            options.predicate_pushdown = (mask & 1) != 0;
            options.projection_pruning = (mask & 2) != 0;
            options.join_reordering = (mask & 4) != 0;
            options.index_selection = (mask & 8) != 0;
            options.hash_joins = (mask & 16) != 0;
            SCOPED_TRACE(sql + " / options " + std::to_string(mask));
            const PhysicalPlan plan = optimize(sql, options);
            EXPECT_FALSE(explain(plan).empty());
        }
    }
}

TEST_F(SqlOptimizer, MutatedQueriesOptimizeSafely) {
    const std::vector<std::string> corpus{
        "SELECT u.name, o.total FROM users u JOIN orders o ON o.user_id = u.id WHERE u.age > 3 AND o.id = 9",
        "SELECT city, count(*) FROM users WHERE id IN (SELECT user_id FROM orders) GROUP BY city ORDER BY 2 LIMIT 4",
        "SELECT * FROM users u WHERE EXISTS (SELECT 1 FROM orders o WHERE o.user_id = u.id AND o.total > u.balance)",
        "UPDATE users SET age = age + 1 WHERE id BETWEEN 3 AND 9 AND city = 'x'",
    };
    std::mt19937 rng(5U);
    const std::string alphabet = "uoi.()=<>,*+-'0123456789 adnty";
    // std::uniform_int_distribution is implementation-defined (libstdc++ and libc++ draw
    // different values), but mt19937's raw output is fixed by the standard: reduce it directly
    // so every platform runs the same mutations and the threshold below means the same thing.
    const auto pick = [&](std::size_t n) {
        const std::size_t draw = rng();
        return draw % n;
    };
    int optimized = 0;
    for (int i = 0; i < 1500; ++i) {
        std::string sql = corpus[pick(corpus.size())];
        for (std::size_t e = 1 + pick(2); e > 0; --e) {
            const std::size_t at = pick(sql.size());
            if (pick(2) == 0) {
                sql.erase(at, 1);
            } else {
                sql.insert(at, 1, alphabet[pick(alphabet.size())]);
            }
        }
        SqlResult<BoundStatement> bound = plan_query(catalog, sql);
        if (!bound.ok()) {
            continue;
        }
        SCOPED_TRACE(sql);
        const PhysicalPlan plan = Optimizer(&stats).optimize(bound.value().plan);
        std::vector<Row> outer;
        validate_plan(plan, outer);
        EXPECT_EQ(plan.columns, bound.value().plan.columns);
        ++optimized;
    }
    EXPECT_GT(optimized, 50);
}

}  // namespace
}  // namespace blackbox::storage::sql
