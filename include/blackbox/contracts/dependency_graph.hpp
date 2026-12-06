#pragma once

// Generic directed-graph algorithms used by deployment resolution. Nodes are dense
// indices 0..N-1; graph[u] lists the successors of u. All algorithms are iterative
// (no recursion), so arbitrarily long chains cannot overflow the stack, and all are
// deterministic: results depend only on node indices and successor order.

#include <cstddef>
#include <limits>
#include <vector>

namespace blackbox::contracts::graph {

using AdjacencyList = std::vector<std::vector<std::size_t>>;

/// Depth assigned to nodes that topological_sort() could not order.
inline constexpr std::size_t kUnsortedDepth = std::numeric_limits<std::size_t>::max();

/// Tarjan's strongly connected components algorithm, O(V + E).
///
/// Every node belongs to exactly one component. Components are returned in Tarjan's
/// emission order, which is a reverse topological order of the condensation: if an edge
/// leads from component A to a different component B, B is listed before A. Members of
/// each component are sorted ascending. Note that a single node forms a component even
/// without a self-loop; use has_self_loop() to tell trivial components from cycles.
///
/// Throws std::out_of_range if an edge targets a node outside the graph.
[[nodiscard]] std::vector<std::vector<std::size_t>> strongly_connected_components(const AdjacencyList& graph);

struct TopologicalSort {
    /// Nodes in an order where every edge u -> v has u before v. Among nodes that are
    /// ready at the same time the smallest index is emitted first, so this is the
    /// lexicographically smallest topological order.
    std::vector<std::size_t> order;
    /// Length of the longest path from any source to the node (0 for sources);
    /// kUnsortedDepth for nodes in `unsorted`.
    std::vector<std::size_t> depth;
    /// Nodes on a cycle or reachable from one; these can never be ordered. Ascending.
    std::vector<std::size_t> unsorted;

    [[nodiscard]] bool acyclic() const noexcept { return unsorted.empty(); }
};

/// Kahn's algorithm, O((V + E) log V) with a min-heap for deterministic tie-breaking.
/// Throws std::out_of_range if an edge targets a node outside the graph.
[[nodiscard]] TopologicalSort topological_sort(const AdjacencyList& graph);

/// True if `node` has an edge to itself.
[[nodiscard]] bool has_self_loop(const AdjacencyList& graph, std::size_t node);

/// A shortest cycle through `start`, found by breadth-first search over successors in
/// their listed order. Returned as [start, ..., start]; a self-loop yields [start, start].
/// Empty when `start` lies on no cycle.
[[nodiscard]] std::vector<std::size_t> shortest_cycle_through(const AdjacencyList& graph, std::size_t start);

}  // namespace blackbox::contracts::graph
