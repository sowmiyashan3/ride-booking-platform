// auto mode: each zone switches between greedy and batch based on demand vs free drivers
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
