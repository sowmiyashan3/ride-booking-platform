#include "core/matching/assignment.h"

#include <algorithm>
#include <limits>
#include <numeric>
#include <unordered_map>
#include <unordered_set>

namespace ul {

namespace {

// Hungarian algorithm with potentials (Kuhn–Munkres, the "e-maxx" formulation).
// Requires rows <= cols. a is 1-indexed: a[i][j], i in 1..n, j in 1..m.
//
// Idea: keep a price u[i] per row and v[j] per column such that
// a[i][j] - u[i] - v[j] >= 0 for every cell, with equality on matched cells.
// Each row is added by growing a shortest augmenting path over "tight" cells,
// adjusting prices by the smallest slack (delta) whenever the path gets stuck.
std::vector<int> hungarian(const std::vector<std::vector<double>>& a, int n, int m) {
    const double INF = std::numeric_limits<double>::infinity();
    std::vector<double> u(static_cast<size_t>(n) + 1, 0), v(static_cast<size_t>(m) + 1, 0);
    std::vector<int> p(static_cast<size_t>(m) + 1, 0), way(static_cast<size_t>(m) + 1, 0);
    for (int i = 1; i <= n; ++i) {
        p[0] = i;
        int j0 = 0;
        std::vector<double> minv(static_cast<size_t>(m) + 1, INF);
        std::vector<char> used(static_cast<size_t>(m) + 1, 0);
        do {
            used[static_cast<size_t>(j0)] = 1;
            int i0 = p[static_cast<size_t>(j0)], j1 = 0;
            double delta = INF;
            for (int j = 1; j <= m; ++j) {
                if (used[static_cast<size_t>(j)]) continue;
                double cur = a[static_cast<size_t>(i0)][static_cast<size_t>(j)] - u[static_cast<size_t>(i0)] -
                             v[static_cast<size_t>(j)];
                if (cur < minv[static_cast<size_t>(j)]) {
                    minv[static_cast<size_t>(j)] = cur;
                    way[static_cast<size_t>(j)] = j0;
                }
                if (minv[static_cast<size_t>(j)] < delta) {
                    delta = minv[static_cast<size_t>(j)];
                    j1 = j;
                }
            }
            for (int j = 0; j <= m; ++j) {
                if (used[static_cast<size_t>(j)]) {
                    u[static_cast<size_t>(p[static_cast<size_t>(j)])] += delta;
                    v[static_cast<size_t>(j)] -= delta;
                } else {
                    minv[static_cast<size_t>(j)] -= delta;
                }
            }
            j0 = j1;
        } while (p[static_cast<size_t>(j0)] != 0);
        do {  // flip the augmenting path
            int j1 = way[static_cast<size_t>(j0)];
            p[static_cast<size_t>(j0)] = p[static_cast<size_t>(j1)];
            j0 = j1;
        } while (j0);
    }
    std::vector<int> row_to_col(static_cast<size_t>(n), -1);
    for (int j = 1; j <= m; ++j)
        if (p[static_cast<size_t>(j)] != 0) row_to_col[static_cast<size_t>(p[static_cast<size_t>(j)] - 1)] = j - 1;
    return row_to_col;
}

struct UnionFind {
    std::vector<int> parent;
    explicit UnionFind(std::size_t n) : parent(n) { std::iota(parent.begin(), parent.end(), 0); }
    int find(int x) {
        while (parent[static_cast<size_t>(x)] != x) {
            parent[static_cast<size_t>(x)] = parent[static_cast<size_t>(parent[static_cast<size_t>(x)])];
            x = parent[static_cast<size_t>(x)];
        }
        return x;
    }
    void unite(int a, int b) { parent[static_cast<size_t>(find(a))] = find(b); }
};

// Greedy on a set of trips, shortest edges first (used when a component is huge).
void greedy_shortest_first(const std::vector<const BatchTrip*>& trips, std::vector<BatchAssignment>& out) {
    struct Edge {
        double d;
        std::size_t t;
        uint32_t drv;
    };
    std::vector<Edge> edges;
    for (std::size_t t = 0; t < trips.size(); ++t)
        for (auto& [drv, d] : trips[t]->candidates) edges.push_back({d, t, drv});
    std::sort(edges.begin(), edges.end(), [](const Edge& a, const Edge& b) { return a.d < b.d; });
    std::vector<char> trip_done(trips.size(), 0);
    std::unordered_set<uint32_t> drv_done;
    for (auto& e : edges) {
        if (trip_done[e.t] || drv_done.count(e.drv)) continue;
        trip_done[e.t] = 1;
        drv_done.insert(e.drv);
        out.push_back({trips[e.t]->trip_id, e.drv, e.d});
    }
}

}  // namespace

std::vector<int> solve_assignment(const std::vector<std::vector<double>>& cost) {
    int n = static_cast<int>(cost.size());
    if (n == 0) return {};
    int m = static_cast<int>(cost[0].size());
    if (m == 0) return std::vector<int>(static_cast<size_t>(n), -1);
    bool transpose = n > m;  // the algorithm needs rows <= cols
    int R = transpose ? m : n, C = transpose ? n : m;
    std::vector<std::vector<double>> a(static_cast<size_t>(R) + 1, std::vector<double>(static_cast<size_t>(C) + 1, 0));
    for (int i = 0; i < R; ++i)
        for (int j = 0; j < C; ++j)
            a[static_cast<size_t>(i) + 1][static_cast<size_t>(j) + 1] =
                std::min(kInfeasible, transpose ? cost[static_cast<size_t>(j)][static_cast<size_t>(i)]
                                                : cost[static_cast<size_t>(i)][static_cast<size_t>(j)]);
    std::vector<int> r2c = hungarian(a, R, C);
    std::vector<int> result(static_cast<size_t>(n), -1);
    for (int i = 0; i < R; ++i) {
        int j = r2c[static_cast<size_t>(i)];
        if (j < 0) continue;
        int row = transpose ? j : i, col = transpose ? i : j;
        if (cost[static_cast<size_t>(row)][static_cast<size_t>(col)] >= kInfeasible) continue;  // not allowed
        result[static_cast<size_t>(row)] = col;
    }
    return result;
}

std::vector<BatchAssignment> plan_batch(const std::vector<BatchTrip>& trips, std::size_t max_component,
                                        BatchStats* stats) {
    std::vector<BatchAssignment> out;
    if (trips.empty()) return out;

    // Nodes: trips 0..T-1, then each distinct driver.
    std::unordered_map<uint32_t, int> drv_node;
    for (auto& t : trips)
        for (auto& [d, dist] : t.candidates) drv_node.try_emplace(d, static_cast<int>(trips.size() + drv_node.size()));
    UnionFind uf(trips.size() + drv_node.size());
    for (std::size_t t = 0; t < trips.size(); ++t)
        for (auto& [d, dist] : trips[t].candidates) uf.unite(static_cast<int>(t), drv_node[d]);

    std::unordered_map<int, std::vector<const BatchTrip*>> groups;
    for (std::size_t t = 0; t < trips.size(); ++t)
        if (!trips[t].candidates.empty()) groups[uf.find(static_cast<int>(t))].push_back(&trips[t]);

    BatchStats st;
    st.components = groups.size();
    for (auto& [root, group] : groups) {
        st.largest_component = std::max(st.largest_component, group.size());
        if (group.size() > max_component) {
            ++st.greedy_fallbacks;
            greedy_shortest_first(group, out);
            continue;
        }
        std::vector<uint32_t> cols;
        std::unordered_map<uint32_t, int> col_of;
        for (auto* t : group)
            for (auto& [d, dist] : t->candidates)
                if (col_of.try_emplace(d, static_cast<int>(cols.size())).second) cols.push_back(d);
        std::vector<std::vector<double>> cost(group.size(), std::vector<double>(cols.size(), kInfeasible));
        for (std::size_t r = 0; r < group.size(); ++r)
            for (auto& [d, dist] : group[r]->candidates) {
                double& c = cost[r][static_cast<size_t>(col_of[d])];
                c = std::min(c, dist);
            }
        std::vector<int> a = solve_assignment(cost);
        for (std::size_t r = 0; r < group.size(); ++r)
            if (a[r] >= 0)
                out.push_back({group[r]->trip_id, cols[static_cast<size_t>(a[r])], cost[r][static_cast<size_t>(a[r])]});
    }
    if (stats) *stats = st;
    return out;
}

std::vector<BatchAssignment> plan_greedy(const std::vector<BatchTrip>& trips) {
    std::vector<BatchAssignment> out;
    std::unordered_set<uint32_t> taken;
    for (auto& t : trips) {
        const std::pair<uint32_t, double>* best = nullptr;
        for (auto& c : t.candidates)
            if (!taken.count(c.first) && (!best || c.second < best->second)) best = &c;
        if (best) {
            taken.insert(best->first);
            out.push_back({t.trip_id, best->first, best->second});
        }
    }
    return out;
}

}  // namespace ul
