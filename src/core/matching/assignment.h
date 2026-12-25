// Batch matching: assign a batch of waiting trips to free drivers so that
//   1. as many trips as possible get a driver, and then
//   2. the TOTAL pickup distance is as small as possible.
//
// Greedy matching (each trip takes its nearest free driver in arrival order) is
// fast but can be much worse:
//
//   trip A arrives first, nearest driver D1 (1 km)  -> greedy gives D1 to A
//   trip B arrives next, D1 gone, D2 is 10 km away   -> total 11 km
//   optimal: A takes D2 (2 km), B takes D1 (1 km)    -> total  3 km
//
// This is the "assignment problem" (minimum-cost bipartite matching), solved
// exactly by the Hungarian algorithm in O(n^2 * m). To keep n small, the batch is
// split into connected components first: trips that share no candidate drivers
// can't affect each other, so each group is solved separately.
#pragma once

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace ul {

// Solves min-cost assignment on a rows x cols cost matrix (any shape).
// Returns, for each row, its assigned column or -1. Entries >= kInfeasible mean
// "not allowed": the solver first maximises the number of allowed pairs, then
// minimises their total cost.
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

// Optimal assignment for a batch. Components bigger than `max_component` trips
// fall back to greedy (shortest edges first) to bound the O(n^3) cost.
std::vector<BatchAssignment> plan_batch(const std::vector<BatchTrip>& trips, std::size_t max_component = 400,
                                        BatchStats* stats = nullptr);

// The greedy baseline: trips in the given order (arrival order), each taking its
// nearest still-free candidate. Used for comparison in tests and benchmarks.
std::vector<BatchAssignment> plan_greedy(const std::vector<BatchTrip>& trips);

}  // namespace ul
