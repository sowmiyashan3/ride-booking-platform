#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <numeric>
#include <random>
#include <unordered_set>

#include "core/matching/assignment.h"

using namespace ul;

namespace {

double total(const std::vector<BatchAssignment>& a) {
    double s = 0;
    for (auto& x : a) s += x.dist_m;
    return s;
}

// Brute force over every way to assign rows to distinct columns (or leave them
// out). Returns (max number of allowed pairs, min total cost for that number).
std::pair<int, double> brute_force(const std::vector<std::vector<double>>& c) {
    int n = static_cast<int>(c.size()), m = static_cast<int>(c[0].size());
    std::pair<int, double> best{-1, 0};
    std::vector<int> choice(static_cast<size_t>(n), -1);
    std::vector<char> used(static_cast<size_t>(m), 0);
    std::function<void(int, int, double)> rec = [&](int i, int cnt, double cost) {
        if (i == n) {
            if (cnt > best.first || (cnt == best.first && cost < best.second - 1e-9)) best = {cnt, cost};
            return;
        }
        rec(i + 1, cnt, cost);  // leave row i unassigned
        for (int j = 0; j < m; ++j)
            if (!used[static_cast<size_t>(j)] && c[static_cast<size_t>(i)][static_cast<size_t>(j)] < kInfeasible) {
                used[static_cast<size_t>(j)] = 1;
                rec(i + 1, cnt + 1, cost + c[static_cast<size_t>(i)][static_cast<size_t>(j)]);
                used[static_cast<size_t>(j)] = 0;
            }
    };
    rec(0, 0, 0);
    return best;
}

}  // namespace

TEST(Assignment, MatchesBruteForceOnRandomMatrices) {
    std::mt19937 rng(11);
    std::uniform_real_distribution<double> cost(0, 100);
    std::uniform_int_distribution<int> dim(1, 6);
    for (int iter = 0; iter < 400; ++iter) {
        int n = dim(rng), m = dim(rng);  // square, wide and tall
        std::vector<std::vector<double>> c(static_cast<size_t>(n), std::vector<double>(static_cast<size_t>(m)));
        for (auto& row : c)
            for (auto& x : row) x = (rng() % 4 == 0) ? kInfeasible : cost(rng);  // 25% of pairs not allowed
        auto a = solve_assignment(c);
        int cnt = 0;
        double sum = 0;
        std::unordered_set<int> cols;
        for (int i = 0; i < n; ++i) {
            int j = a[static_cast<size_t>(i)];
            if (j < 0) continue;
            ASSERT_LT(c[static_cast<size_t>(i)][static_cast<size_t>(j)], kInfeasible) << "used a forbidden pair";
            ASSERT_TRUE(cols.insert(j).second) << "column used twice";
            ++cnt;
            sum += c[static_cast<size_t>(i)][static_cast<size_t>(j)];
        }
        auto [best_cnt, best_cost] = brute_force(c);
        ASSERT_EQ(cnt, best_cnt) << "iteration " << iter;
        ASSERT_NEAR(sum, best_cost, 1e-6) << "iteration " << iter;
    }
}

TEST(Assignment, GreedyTrapSolvedOptimally) {
    // Trip A (first) is 1 km from D1 and 2 km from D2. Trip B is 1 km from D1, 10 km from D2.
    std::vector<BatchTrip> trips = {{1, {{100, 1000}, {200, 2000}}}, {2, {{100, 1000}, {200, 10000}}}};
    auto g = plan_greedy(trips);
    auto b = plan_batch(trips);
    EXPECT_DOUBLE_EQ(total(g), 11000);
    EXPECT_DOUBLE_EQ(total(b), 3000);
    ASSERT_EQ(b.size(), 2u);
}

TEST(Assignment, MaximisesMatchesBeforeDistance) {
    // Greedy gives D1 to trip 1 (closest) and strands trip 2, whose ONLY option is D1.
    std::vector<BatchTrip> trips = {{1, {{100, 100}, {200, 900}}}, {2, {{100, 500}}}};
    EXPECT_EQ(plan_greedy(trips).size(), 1u);
    auto b = plan_batch(trips);
    EXPECT_EQ(b.size(), 2u);  // both trips served
}

TEST(Assignment, ComponentsAndFallback) {
    // Two independent neighbourhoods -> two components.
    std::vector<BatchTrip> trips = {{1, {{1, 10}}}, {2, {{1, 20}, {2, 30}}}, {3, {{7, 5}}}, {4, {}}};
    BatchStats st;
    auto b = plan_batch(trips, 400, &st);
    EXPECT_EQ(st.components, 2u);
    EXPECT_EQ(b.size(), 3u);  // trip 4 has no candidates
    // A huge component falls back to greedy but still never double-assigns.
    std::vector<BatchTrip> big;
    for (int t = 0; t < 50; ++t) big.push_back({t, {{static_cast<uint32_t>(t % 10), 1.0 * t}, {99, 5.0}}});
    auto fb = plan_batch(big, 10, &st);
    EXPECT_EQ(st.greedy_fallbacks, 1u);
    std::unordered_set<uint32_t> used;
    for (auto& a : fb) EXPECT_TRUE(used.insert(a.driver_idx).second);
}

// A city-like random batch: batch is never worse than greedy, and usually better.
TEST(Assignment, BatchBeatsGreedyOnRandomCity) {
    std::mt19937 rng(5);
    std::uniform_real_distribution<double> pos(0, 5000);  // 5 x 5 km
    double sum_g = 0, sum_b = 0;
    std::size_t n_g = 0, n_b = 0;
    for (int round = 0; round < 50; ++round) {
        std::vector<std::pair<double, double>> drivers(60);
        for (auto& d : drivers) d = {pos(rng), pos(rng)};
        std::vector<BatchTrip> trips;
        for (int t = 0; t < 40; ++t) {
            double x = pos(rng), y = pos(rng);
            BatchTrip bt{t, {}};
            std::vector<std::pair<double, uint32_t>> near;
            for (uint32_t d = 0; d < drivers.size(); ++d)
                near.push_back({std::hypot(drivers[d].first - x, drivers[d].second - y), d});
            std::sort(near.begin(), near.end());
            for (int k = 0; k < 16; ++k) bt.candidates.push_back({near[static_cast<size_t>(k)].second, near[static_cast<size_t>(k)].first});
            trips.push_back(bt);
        }
        auto g = plan_greedy(trips);
        auto b = plan_batch(trips);
        ASSERT_GE(b.size(), g.size());
        if (b.size() == g.size()) {
            ASSERT_LE(total(b), total(g) + 1e-6);
        }
        sum_g += total(g);
        sum_b += total(b);
        n_g += g.size();
        n_b += b.size();
    }
    double avg_g = sum_g / static_cast<double>(n_g), avg_b = sum_b / static_cast<double>(n_b);
    std::printf("      avg pickup: greedy %.0f m, batch %.0f m (%.1f%% shorter)\n", avg_g, avg_b,
                100 * (avg_g - avg_b) / avg_g);
    EXPECT_LT(avg_b, avg_g);
}

// ---- per-zone greedy/batch choice (auto mode) ---------------------------------

#include "core/matching/zone_modes.h"

TEST(ZoneModes, BatchWhereDriversAreScarceWithHysteresis) {
    ZoneModeConfig cfg{3, 0.5, 0.15};
    std::unordered_set<geo::Cell> batch;
    const geo::Cell downtown = 1, suburb = 2, quiet = 3;
    // 10 trips waiting downtown for 4 free drivers: switch. Suburb: 1 waiting, 30 free: stay greedy.
    auto d = decide_zone_modes(batch, {{downtown, {10, 4}}, {suburb, {1, 30}}}, cfg);
    EXPECT_TRUE(d.batch.count(downtown));
    EXPECT_FALSE(d.batch.count(suburb));
    EXPECT_EQ(d.entered, 1);
    batch = d.batch;
    // Pressure drops to 0.3: between exit (0.15) and enter (0.5) -> downtown keeps batching.
    d = decide_zone_modes(batch, {{downtown, {3, 10}}}, cfg);
    EXPECT_TRUE(d.batch.count(downtown));
    EXPECT_EQ(d.left, 0);
    // The same 0.3 would NOT switch a greedy zone on: that's the hysteresis.
    d = decide_zone_modes({}, {{suburb, {3, 10}}}, cfg);
    EXPECT_TRUE(d.batch.empty());
    // Plenty of drivers again (2 waiting, 40 free): back to greedy.
    d = decide_zone_modes(batch, {{downtown, {2, 40}}}, cfg);
    EXPECT_FALSE(d.batch.count(downtown));
    EXPECT_EQ(d.left, 1);
    // A batching zone with nothing waiting at all goes back too.
    d = decide_zone_modes(batch, {{quiet, {5, 1}}}, cfg);
    EXPECT_FALSE(d.batch.count(downtown));
    EXPECT_TRUE(d.batch.count(quiet));
    // Too few waiting trips never trigger batching, even with zero drivers.
    EXPECT_TRUE(decide_zone_modes({}, {{quiet, {2, 0}}}, cfg).batch.empty());
}
