// batch matching: serve as many trips as possible, then minimise total pickup distance (Hungarian)
#pragma once

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace ul {

// min-cost assignment for any matrix shape, costs >= kInfeasible mean not allowed
inline constexpr double kInfeasible = 1e12;
std::vector<int> solve_assignment(const std::vector<std::vector<double>>& cost);

struct BatchTrip {
    int64_t trip_id;
    std::vector<std::pair<uint32_t, double>> candidates;  // (driver index, pickup distance in meters)
};

struct BatchAssignment {
    int64_t trip_id;
    uint32_t driver_idx;
    double dist_m;
};

struct BatchStats {
    std::size_t components = 0, largest_component = 0, greedy_fallbacks = 0;
};

// optimal assignment per component, very big components fall back to greedy
std::vector<BatchAssignment> plan_batch(const std::vector<BatchTrip>& trips, std::size_t max_component = 400,
                                        BatchStats* stats = nullptr);

// greedy baseline for tests and benchmarks: each trip takes its nearest free driver
std::vector<BatchAssignment> plan_greedy(const std::vector<BatchTrip>& trips);

}  // namespace ul
