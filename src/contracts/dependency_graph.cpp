#include "blackbox/contracts/dependency_graph.hpp"

#include <algorithm>
#include <functional>
#include <queue>
#include <stdexcept>
#include <string>
#include <utility>

namespace blackbox::contracts::graph {

namespace {

void validate(const AdjacencyList& graph) {
    for (std::size_t u = 0; u < graph.size(); ++u) {
        for (const std::size_t v : graph[u]) {
            if (v >= graph.size()) {
                throw std::out_of_range("edge " + std::to_string(u) + " -> " + std::to_string(v) +
                                        " targets a node outside the graph (size " + std::to_string(graph.size()) +
                                        ")");
            }
        }
    }
}

}  // namespace

std::vector<std::vector<std::size_t>> strongly_connected_components(const AdjacencyList& graph) {
    validate(graph);
    constexpr std::size_t kUnvisited = std::numeric_limits<std::size_t>::max();
    const std::size_t n = graph.size();

    std::vector<std::size_t> index(n, kUnvisited);
    std::vector<std::size_t> lowlink(n, 0);
    std::vector<bool> on_stack(n, false);
    std::vector<std::size_t> stack;
    std::vector<std::vector<std::size_t>> components;

    // Explicit call stack replacing Tarjan's recursive strongconnect(): each frame is a
    // node plus the position of the next successor to examine.
    struct Frame {
        std::size_t node;
        std::size_t next_edge;
    };
    std::vector<Frame> calls;
    std::size_t counter = 0;

    auto visit = [&](std::size_t node) {
        index[node] = counter;
        lowlink[node] = counter;
        ++counter;
        stack.push_back(node);
        on_stack[node] = true;
        calls.push_back(Frame{node, 0});
    };

    for (std::size_t root = 0; root < n; ++root) {
        if (index[root] != kUnvisited) {
            continue;
        }
        visit(root);
        while (!calls.empty()) {
            const std::size_t u = calls.back().node;
            if (calls.back().next_edge < graph[u].size()) {
                const std::size_t v = graph[u][calls.back().next_edge];
                ++calls.back().next_edge;
                if (index[v] == kUnvisited) {
                    visit(v);  // "Recurse"; lowlink[u] is updated when v's frame returns.
                } else if (on_stack[v]) {
                    lowlink[u] = std::min(lowlink[u], index[v]);
                }
                continue;
            }
            // All successors of u explored: u roots a component iff lowlink == index.
            if (lowlink[u] == index[u]) {
                std::vector<std::size_t> component;
                std::size_t member = 0;
                do {
                    member = stack.back();
                    stack.pop_back();
                    on_stack[member] = false;
                    component.push_back(member);
                } while (member != u);
                std::sort(component.begin(), component.end());
                components.push_back(std::move(component));
            }
            calls.pop_back();
            if (!calls.empty()) {
                const std::size_t parent = calls.back().node;
                lowlink[parent] = std::min(lowlink[parent], lowlink[u]);
            }
        }
    }
    return components;
}

TopologicalSort topological_sort(const AdjacencyList& graph) {
    validate(graph);
    const std::size_t n = graph.size();
    TopologicalSort result;
    result.depth.assign(n, 0);
    result.order.reserve(n);

    std::vector<std::size_t> in_degree(n, 0);
    for (const auto& successors : graph) {
        for (const std::size_t v : successors) {
            ++in_degree[v];
        }
    }
    std::priority_queue<std::size_t, std::vector<std::size_t>, std::greater<>> ready;
    for (std::size_t u = 0; u < n; ++u) {
        if (in_degree[u] == 0) {
            ready.push(u);
        }
    }
    while (!ready.empty()) {
        const std::size_t u = ready.top();
        ready.pop();
        result.order.push_back(u);
        for (const std::size_t v : graph[u]) {
            result.depth[v] = std::max(result.depth[v], result.depth[u] + 1);
            if (--in_degree[v] == 0) {
                ready.push(v);
            }
        }
    }
    if (result.order.size() != n) {
        std::vector<bool> sorted(n, false);
        for (const std::size_t u : result.order) {
            sorted[u] = true;
        }
        for (std::size_t u = 0; u < n; ++u) {
            if (!sorted[u]) {
                result.unsorted.push_back(u);
                result.depth[u] = kUnsortedDepth;
            }
        }
    }
    return result;
}

bool has_self_loop(const AdjacencyList& graph, std::size_t node) {
    const auto& successors = graph.at(node);
    return std::find(successors.begin(), successors.end(), node) != successors.end();
}

std::vector<std::size_t> shortest_cycle_through(const AdjacencyList& graph, std::size_t start) {
    validate(graph);
    if (start >= graph.size()) {
        throw std::out_of_range("start node " + std::to_string(start) + " is outside the graph");
    }
    if (has_self_loop(graph, start)) {
        return {start, start};
    }
    constexpr std::size_t kNone = std::numeric_limits<std::size_t>::max();
    std::vector<std::size_t> parent(graph.size(), kNone);
    std::vector<bool> seen(graph.size(), false);
    std::queue<std::size_t> frontier;
    seen[start] = true;
    frontier.push(start);
    while (!frontier.empty()) {
        const std::size_t u = frontier.front();
        frontier.pop();
        for (const std::size_t v : graph[u]) {
            if (v == start) {
                std::vector<std::size_t> cycle{start};
                for (std::size_t node = u; node != start; node = parent[node]) {
                    cycle.push_back(node);
                }
                std::reverse(cycle.begin() + 1, cycle.end());
                cycle.push_back(start);
                return cycle;
            }
            if (!seen[v]) {
                seen[v] = true;
                parent[v] = u;
                frontier.push(v);
            }
        }
    }
    return {};
}

}  // namespace blackbox::contracts::graph
