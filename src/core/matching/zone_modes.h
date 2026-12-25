// Per-zone choice between greedy and batch matching ("matching_mode": "auto").
//
// Batch matching only pays off where drivers are scarce (README: -34% pickup distance
// with few drivers, -3% with plenty, always ~1-2 s extra wait). Real cities are both
// at once: downtown at 6 pm is scarce, the suburbs are not. So each H3 zone decides
// for itself, every batch window:
//
//   demand   = trips that needed a driver in the last window (new ones + any still
//              unassigned). NOT "trips waiting": greedy hands every trip to SOME
//              driver at once, even one 5 km away, so scarcity shows up as long
//              pickups, not as a queue.
//   pressure = demand / free drivers in the zone and its ring of neighbours
//
//   greedy -> batch   when demand >= min_waiting AND pressure >= enter_ratio
//   batch  -> greedy  when demand == 0          OR  pressure <  exit_ratio
//
// Two thresholds (hysteresis) keep a zone from flipping every 2 s when it sits right
// at the boundary.
#pragma once

#include <cstdint>
#include <unordered_map>
#include <unordered_set>

#include "core/geo/geo.h"

namespace ul {

struct ZoneModeConfig {
    int min_waiting = 3;
    double enter_ratio = 0.2;
    double exit_ratio = 0.05;
};

struct ZoneLoad {
    int waiting = 0;      // demand: trips in this zone that needed a driver this window
    int idle_nearby = 0;  // free drivers in this zone + neighbouring zones
};

struct ZoneDecision {
    std::unordered_set<geo::Cell> batch;  // zones in batch mode after this round
    int entered = 0, left = 0;
};

inline ZoneDecision decide_zone_modes(const std::unordered_set<geo::Cell>& current,
                                      const std::unordered_map<geo::Cell, ZoneLoad>& load, const ZoneModeConfig& cfg) {
    ZoneDecision d;
    auto pressure = [](const ZoneLoad& l) { return static_cast<double>(l.waiting) / (l.idle_nearby > 0 ? l.idle_nearby : 1); };
    for (geo::Cell z : current) {  // zones already batching: stay unless the pressure is gone
        auto it = load.find(z);
        bool stay = it != load.end() && it->second.waiting > 0 && pressure(it->second) >= cfg.exit_ratio;
        if (stay) d.batch.insert(z);
        else ++d.left;
    }
    for (auto& [z, l] : load) {  // greedy zones: switch when trips pile up
        if (current.count(z)) continue;
        if (l.waiting >= cfg.min_waiting && pressure(l) >= cfg.enter_ratio) {
            d.batch.insert(z);
            ++d.entered;
        }
    }
    return d;
}

}  // namespace ul
