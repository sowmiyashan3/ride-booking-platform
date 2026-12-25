// Surge pricing per H3 resolution-7 zone (~5 km^2 hexagon).
//
//   demand = fare-quote requests in the zone over the last `window_s` seconds
//   supply = idle drivers in the zone
//   raw    = 1.0 + slope * (demand/supply - 1), clamped to [1.0, cap]
//   smooth = EWMA(raw) so prices don't jump around every few seconds
//   publish only if it moved by >= hysteresis (no flicker between 1.4x and 1.5x)
//
// Pillar 7 (snapshots): the computed table is an immutable, versioned snapshot.
// Readers grab the current pointer with NO lock (protected by EBR, pillar 3),
// and a fare quote records the snapshot version it was priced with.
#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "core/concurrency/ebr.h"
#include "core/geo/geo.h"

namespace ul {

struct SurgeConfig {
    int resolution = 7;
    int window_s = 300;
    double slope = 0.5;
    double alpha = 0.4;       // EWMA weight of the newest reading
    int cap_x100 = 300;       // max 3.0x
    int hysteresis_x100 = 10; // publish changes of >= 0.1x only
    int step_x100 = 10;       // multipliers are rounded to 0.1x
};

int raw_surge_x100(double demand, double supply, const SurgeConfig& cfg);

struct SurgeSnapshot {
    uint64_t version = 0;
    std::unordered_map<geo::Cell, int> mult_x100;  // missing zone = 1.0x
};

class SurgeEngine {
public:
    SurgeEngine(SurgeConfig cfg, EpochManager& ebr);
    ~SurgeEngine();

    // Any thread: a rider asked for a price in this zone.
    void record_demand(geo::Cell zone, int64_t now_ms);

    // Single recompute thread. supply = idle drivers per zone.
    void recompute(const std::unordered_map<geo::Cell, int>& supply, int64_t now_ms);

    struct Reading {
        uint64_t version;
        int mult_x100;
    };
    // Any thread, lock-free.
    Reading lookup(geo::Cell zone) const;

    // Copy of the current table (for /v1/surge).
    SurgeSnapshot snapshot_copy() const;

    const SurgeConfig& config() const { return cfg_; }

private:
    SurgeConfig cfg_;
    EpochManager& ebr_;
    std::atomic<const SurgeSnapshot*> current_;

    static constexpr int kStripes = 16;
    struct DemandStripe {
        std::mutex mu;
        std::unordered_map<geo::Cell, std::deque<int64_t>> events;
    };
    DemandStripe demand_[kStripes];

    std::unordered_map<geo::Cell, double> smoothed_;  // recompute-thread-owned
};

}  // namespace ul
