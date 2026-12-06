#pragma once

// Query optimizer: typed LogicalPlan -> PhysicalPlan.
//
// The optimizer first gives every column a plan-wide id, so rewrites can move operators and
// predicates freely and positions are only assigned at the end. It runs in three phases:
//
// 1. Rule-based rewrites
//    * Constant folding of predicates (3-valued logic). A filter that is constant FALSE or NULL
//      becomes an empty Values.
//    * Predicate pushdown: WHERE / HAVING / ON conjuncts move as close to the scans as
//      semantics allow. They pass through projections and GROUP BY keys by substituting the
//      defining expressions, and through Sort and Distinct. They go into each side of inner joins.
//      Into the preserved side of LEFT joins only from above, into the nullable side only from
//      ON. They become scan filters. A conjunct over both sides of a cross join turns it into an
//      inner join with that condition.
//    * Outer-join simplification: a LEFT JOIN under a WHERE conjunct that rejects NULLs of its
//      right side becomes an INNER JOIN (enabling further pushdown and reordering). RIGHT joins
//      are mirrored into LEFT joins.
//
// 2. Cost-based choices (using StatisticsCatalog, or the defaults in statistics.hpp)
//    * Cardinality: scans use row counts and per-predicate selectivities (1/NDV for equality,
//      min/max interpolation for ranges, null fractions, IN lists, LIKE prefixes, AND/OR/NOT);
//      joins use 1/max(NDV) per equi-condition; aggregates the product of group NDVs.
//    * Join order: each maximal tree of inner / cross joins is reordered. Up to
//      exhaustive_join_limit relations get dynamic programming over subsets, minimizing the sum
//      of intermediate result sizes and avoiding cross products when the join graph allows.
//      Larger trees are joined greedily.
//    * Access paths: for every scan, a sequential scan is costed against each usable index
//      (PRIMARY KEY, UNIQUE and CREATE INDEX). An index is usable when its leading columns
//      have equality predicates and/or the next column a range predicate whose other side does
//      not depend on the scanned table (constants, parameters, outer-query columns). The
//      cheapest path wins.
//    * Join operators: a hash join (smaller input as the build side) when there are
//      equi-join keys, otherwise a nested-loop join, whichever is costed lower.
//    * Sort followed by Limit becomes TopN.
//
// 3. Projection pruning and emission: every operator outputs only the columns some ancestor
//    needs. Scans read only referenced columns, unused aggregates and projections are dropped,
//    and identity projections disappear. Ids then become positions (see physical_plan.hpp).
//
// Subqueries are optimized recursively. Correlated ones keep their outer references through
// every rewrite, and an outer reference may serve as an index key (a correlated index lookup).

#include "blackbox/storage/sql/logical_plan.hpp"
#include "blackbox/storage/sql/physical_plan.hpp"
#include "blackbox/storage/sql/statistics.hpp"

#include <cstddef>

namespace blackbox::storage::sql {

/// Cost units in the style of PostgreSQL: reading one page sequentially costs 1.
struct CostModel {
    double sequential_page{1.0};
    double random_page{4.0};    ///< One page read through an index.
    double cpu_tuple{0.01};     ///< Processing one row.
    double cpu_index_tuple{0.005};
    double cpu_operator{0.0025};  ///< Evaluating one operator or function.
    double hash_build{0.02};      ///< Inserting one row into a hash table.
    double hash_probe{0.01};      ///< Probing a hash table with one row.
    double page_size{8192.0};
    double row_overhead{24.0};    ///< Bytes of per-row header, for page estimates.
};

struct OptimizerOptions {
    bool predicate_pushdown{true};
    bool projection_pruning{true};
    bool join_reordering{true};
    bool index_selection{true};
    bool hash_joins{true};
    std::size_t exhaustive_join_limit{8};
    CostModel cost;
};

class Optimizer {
public:
    explicit Optimizer(const StatisticsCatalog* statistics = nullptr, OptimizerOptions options = {}) noexcept
        : statistics_(statistics), options_(options) {}

    /// Optimizes a bound plan. The result's output columns equal the logical plan's.
    [[nodiscard]] PhysicalPlan optimize(const LogicalPlan& plan) const;

private:
    const StatisticsCatalog* statistics_;
    OptimizerOptions options_;
};

}  // namespace blackbox::storage::sql
