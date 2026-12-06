#include "blackbox/contracts/dependency_graph.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <numeric>
#include <queue>
#include <random>
#include <set>
#include <stdexcept>
#include <vector>

namespace {

using namespace blackbox::contracts::graph;
using Components = std::vector<std::vector<std::size_t>>;

// ---------------------------------------------------------------------------- reference implementations

std::vector<std::vector<bool>> reachability(const AdjacencyList& graph) {
    const std::size_t n = graph.size();
    std::vector<std::vector<bool>> reach(n, std::vector<bool>(n, false));
    for (std::size_t s = 0; s < n; ++s) {
        std::queue<std::size_t> frontier;
        frontier.push(s);
        while (!frontier.empty()) {
            const std::size_t u = frontier.front();
            frontier.pop();
            for (const std::size_t v : graph[u]) {
                if (!reach[s][v]) {
                    reach[s][v] = true;
                    frontier.push(v);
                }
            }
        }
    }
    return reach;
}

// SCCs from mutual reachability, as a sorted set of sorted components.
std::set<std::vector<std::size_t>> brute_force_scc(const AdjacencyList& graph) {
    const auto reach = reachability(graph);
    std::set<std::vector<std::size_t>> components;
    for (std::size_t u = 0; u < graph.size(); ++u) {
        std::vector<std::size_t> component{u};
        for (std::size_t v = 0; v < graph.size(); ++v) {
            if (v != u && reach[u][v] && reach[v][u]) {
                component.push_back(v);
            }
        }
        std::sort(component.begin(), component.end());
        components.insert(component);
    }
    return components;
}

AdjacencyList random_graph(std::mt19937_64& rng, std::size_t n, double edge_probability) {
    std::bernoulli_distribution edge(edge_probability);
    AdjacencyList graph(n);
    for (std::size_t u = 0; u < n; ++u) {
        for (std::size_t v = 0; v < n; ++v) {
            if (edge(rng)) {
                graph[u].push_back(v);
            }
        }
    }
    return graph;
}

// A random DAG whose node labels are shuffled so index order is not a valid order.
AdjacencyList random_dag(std::mt19937_64& rng, std::size_t n, double edge_probability) {
    std::vector<std::size_t> label(n);
    std::iota(label.begin(), label.end(), std::size_t{0});
    std::shuffle(label.begin(), label.end(), rng);
    std::bernoulli_distribution edge(edge_probability);
    AdjacencyList graph(n);
    for (std::size_t i = 0; i < n; ++i) {
        for (std::size_t j = i + 1; j < n; ++j) {
            if (edge(rng)) {
                graph[label[i]].push_back(label[j]);
            }
        }
    }
    return graph;
}

bool is_topological(const AdjacencyList& graph, const std::vector<std::size_t>& order) {
    std::vector<std::size_t> position(graph.size());
    for (std::size_t i = 0; i < order.size(); ++i) {
        position[order[i]] = i;
    }
    for (std::size_t u = 0; u < graph.size(); ++u) {
        for (const std::size_t v : graph[u]) {
            if (position[u] >= position[v]) {
                return false;
            }
        }
    }
    return true;
}

AdjacencyList chain(std::size_t n) {
    AdjacencyList graph(n);
    for (std::size_t u = 0; u + 1 < n; ++u) {
        graph[u].push_back(u + 1);
    }
    return graph;
}

AdjacencyList ring(std::size_t n) {
    AdjacencyList graph = chain(n);
    graph[n - 1].push_back(0);
    return graph;
}

// ---------------------------------------------------------------------------- Tarjan SCC

TEST(TarjanScc, EmptyAndTrivialGraphs) {
    EXPECT_TRUE(strongly_connected_components({}).empty());
    EXPECT_EQ(strongly_connected_components({{}}), (Components{{0}}));
    EXPECT_EQ(strongly_connected_components({{0}}), (Components{{0}}));
    EXPECT_TRUE(has_self_loop({{0}}, 0));
    EXPECT_FALSE(has_self_loop({{}}, 0));
}

TEST(TarjanScc, TextbookGraph) {
    // 0->1->2->0 form a cycle; 3<->4 a 2-cycle that feeds it; 5->6->7->5 independent;
    // 6->4 links the last cycle into the second.
    const AdjacencyList graph{{1}, {2}, {0}, {1, 4}, {3, 2}, {6}, {7, 4}, {5}};
    const Components components = strongly_connected_components(graph);
    EXPECT_EQ(components, (Components{{0, 1, 2}, {3, 4}, {5, 6, 7}}));
}

TEST(TarjanScc, EmitsComponentsInReverseTopologicalOrder) {
    std::mt19937_64 rng(42);
    for (int trial = 0; trial < 100; ++trial) {
        const AdjacencyList graph = random_graph(rng, 30, 0.06);
        const Components components = strongly_connected_components(graph);
        std::vector<std::size_t> component_of(graph.size());
        for (std::size_t c = 0; c < components.size(); ++c) {
            for (const std::size_t node : components[c]) {
                component_of[node] = c;
            }
        }
        for (std::size_t u = 0; u < graph.size(); ++u) {
            for (const std::size_t v : graph[u]) {
                EXPECT_GE(component_of[u], component_of[v]) << "edge " << u << "->" << v << " trial " << trial;
            }
        }
    }
}

TEST(TarjanScc, MatchesBruteForceOnRandomGraphs) {
    std::mt19937_64 rng(7);
    for (int trial = 0; trial < 300; ++trial) {
        const std::size_t n = 1 + static_cast<std::size_t>(trial % 40);
        const double density = 0.02 + 0.01 * static_cast<double>(trial % 10);
        const AdjacencyList graph = random_graph(rng, n, density);
        const Components components = strongly_connected_components(graph);

        std::size_t covered = 0;
        for (const auto& component : components) {
            covered += component.size();
            EXPECT_TRUE(std::is_sorted(component.begin(), component.end()));
        }
        EXPECT_EQ(covered, n) << "every node belongs to exactly one component";
        const std::set<std::vector<std::size_t>> actual(components.begin(), components.end());
        EXPECT_EQ(actual, brute_force_scc(graph)) << "trial " << trial;
    }
}

TEST(TarjanScc, IsDeterministic) {
    std::mt19937_64 rng(11);
    const AdjacencyList graph = random_graph(rng, 60, 0.05);
    const Components first = strongly_connected_components(graph);
    for (int i = 0; i < 5; ++i) {
        EXPECT_EQ(strongly_connected_components(graph), first);
    }
}

TEST(TarjanScc, HandlesDeepGraphsWithoutRecursion) {
    constexpr std::size_t kNodes = 200'000;
    const Components chain_components = strongly_connected_components(chain(kNodes));
    ASSERT_EQ(chain_components.size(), kNodes);
    EXPECT_EQ(chain_components.front(), std::vector<std::size_t>{kNodes - 1});  // sink emitted first

    const Components ring_components = strongly_connected_components(ring(kNodes));
    ASSERT_EQ(ring_components.size(), 1u);
    EXPECT_EQ(ring_components[0].size(), kNodes);
}

TEST(TarjanScc, RejectsEdgesOutsideTheGraph) {
    EXPECT_THROW((void)strongly_connected_components({{1}}), std::out_of_range);
    EXPECT_THROW((void)topological_sort({{}, {5}}), std::out_of_range);
    EXPECT_THROW((void)shortest_cycle_through({{}}, 3), std::out_of_range);
}

// ---------------------------------------------------------------------------- Kahn topological sort

TEST(KahnSort, OrdersDiamondWithDepths) {
    // 0 -> {1, 2} -> 3, plus 0 -> 3 directly.
    const TopologicalSort result = topological_sort({{1, 2, 3}, {3}, {3}, {}});
    ASSERT_TRUE(result.acyclic());
    EXPECT_EQ(result.order, (std::vector<std::size_t>{0, 1, 2, 3}));
    EXPECT_EQ(result.depth, (std::vector<std::size_t>{0, 1, 1, 2}));  // longest path, not shortest
}

TEST(KahnSort, BreaksTiesBySmallestIndex) {
    // 3 has no prerequisites but must wait its turn behind 0; 1 becomes ready only after 2.
    const TopologicalSort result = topological_sort({{}, {}, {1}, {}});
    EXPECT_EQ(result.order, (std::vector<std::size_t>{0, 2, 1, 3}));
}

TEST(KahnSort, ProducesLexicographicallySmallestOrder) {
    std::mt19937_64 rng(3);
    for (int trial = 0; trial < 60; ++trial) {
        const std::size_t n = 2 + static_cast<std::size_t>(trial % 6);
        const AdjacencyList graph = random_dag(rng, n, 0.4);
        std::vector<std::size_t> candidate(n);
        std::iota(candidate.begin(), candidate.end(), std::size_t{0});
        std::vector<std::size_t> smallest;
        do {
            if (is_topological(graph, candidate)) {
                smallest = candidate;
                break;
            }
        } while (std::next_permutation(candidate.begin(), candidate.end()));
        const TopologicalSort result = topological_sort(graph);
        ASSERT_TRUE(result.acyclic());
        EXPECT_EQ(result.order, smallest) << "trial " << trial;
    }
}

TEST(KahnSort, DepthIsLongestPathFromASource) {
    std::mt19937_64 rng(5);
    for (int trial = 0; trial < 50; ++trial) {
        const AdjacencyList graph = random_dag(rng, 25, 0.15);
        const TopologicalSort result = topological_sort(graph);
        ASSERT_TRUE(result.acyclic());
        ASSERT_TRUE(is_topological(graph, result.order));
        std::vector<std::size_t> expected(graph.size(), 0);
        for (const std::size_t u : result.order) {
            for (const std::size_t v : graph[u]) {
                expected[v] = std::max(expected[v], expected[u] + 1);
            }
        }
        EXPECT_EQ(result.depth, expected);
    }
}

TEST(KahnSort, CycleLeavesCycleAndDownstreamUnsorted) {
    // 0 -> 1 <-> 2 -> 3; 4 isolated.
    const TopologicalSort result = topological_sort({{1}, {2}, {1, 3}, {}, {}});
    EXPECT_FALSE(result.acyclic());
    EXPECT_EQ(result.order, (std::vector<std::size_t>{0, 4}));
    EXPECT_EQ(result.unsorted, (std::vector<std::size_t>{1, 2, 3}));
    EXPECT_EQ(result.depth[3], kUnsortedDepth);
    EXPECT_EQ(result.depth[4], 0u);
}

TEST(KahnSort, SelfLoopIsUnsortable) {
    const TopologicalSort result = topological_sort({{0}, {}});
    EXPECT_EQ(result.order, std::vector<std::size_t>{1});
    EXPECT_EQ(result.unsorted, std::vector<std::size_t>{0});
}

TEST(KahnSort, UnsortedEqualsNodesReachableFromCycles) {
    std::mt19937_64 rng(9);
    for (int trial = 0; trial < 200; ++trial) {
        const AdjacencyList graph = random_graph(rng, 25, 0.05);
        const auto reach = reachability(graph);
        std::vector<std::size_t> expected;
        for (std::size_t v = 0; v < graph.size(); ++v) {
            bool downstream_of_cycle = false;
            for (std::size_t u = 0; u < graph.size() && !downstream_of_cycle; ++u) {
                const bool u_on_cycle = reach[u][u];
                downstream_of_cycle = u_on_cycle && (u == v || reach[u][v]);
            }
            if (downstream_of_cycle) {
                expected.push_back(v);
            }
        }
        const TopologicalSort result = topological_sort(graph);
        EXPECT_EQ(result.unsorted, expected) << "trial " << trial;
        EXPECT_EQ(result.order.size() + result.unsorted.size(), graph.size());
    }
}

TEST(KahnSort, HandlesLongChains) {
    constexpr std::size_t kNodes = 200'000;
    const TopologicalSort result = topological_sort(chain(kNodes));
    ASSERT_TRUE(result.acyclic());
    EXPECT_EQ(result.depth.back(), kNodes - 1);
    EXPECT_FALSE(topological_sort(ring(kNodes)).acyclic());
}

// ---------------------------------------------------------------------------- cycle extraction

TEST(ShortestCycle, FindsShortestCycleThroughStart) {
    // 0 -> 1 -> 2 -> 3 -> 0 and the shortcut 1 -> 0.
    const AdjacencyList graph{{1}, {2, 0}, {3}, {0}};
    EXPECT_EQ(shortest_cycle_through(graph, 0), (std::vector<std::size_t>{0, 1, 0}));
    EXPECT_EQ(shortest_cycle_through(graph, 2), (std::vector<std::size_t>{2, 3, 0, 1, 2}));
}

TEST(ShortestCycle, SelfLoopAndAcyclicNodes) {
    EXPECT_EQ(shortest_cycle_through({{0, 1}, {}}, 0), (std::vector<std::size_t>{0, 0}));
    EXPECT_TRUE(shortest_cycle_through({{1}, {}}, 0).empty());
    EXPECT_TRUE(shortest_cycle_through({{1}, {2}, {1}}, 0).empty());  // 0 only feeds a cycle
}

TEST(ShortestCycle, EveryCycleIsAValidClosedWalk) {
    std::mt19937_64 rng(13);
    for (int trial = 0; trial < 100; ++trial) {
        const AdjacencyList graph = random_graph(rng, 20, 0.08);
        const auto reach = reachability(graph);
        for (std::size_t start = 0; start < graph.size(); ++start) {
            const auto cycle = shortest_cycle_through(graph, start);
            ASSERT_EQ(cycle.empty(), !reach[start][start]);
            if (cycle.empty()) {
                continue;
            }
            EXPECT_EQ(cycle.front(), start);
            EXPECT_EQ(cycle.back(), start);
            for (std::size_t i = 0; i + 1 < cycle.size(); ++i) {
                const auto& successors = graph[cycle[i]];
                EXPECT_NE(std::find(successors.begin(), successors.end(), cycle[i + 1]), successors.end());
            }
        }
    }
}

TEST(ShortestCycle, LargeRing) {
    constexpr std::size_t kNodes = 100'000;
    const auto cycle = shortest_cycle_through(ring(kNodes), 0);
    ASSERT_EQ(cycle.size(), kNodes + 1);
    EXPECT_EQ(cycle[1], 1u);
    EXPECT_EQ(cycle[kNodes - 1], kNodes - 1);
}

}  // namespace
