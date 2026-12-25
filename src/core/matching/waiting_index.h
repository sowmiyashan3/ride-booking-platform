// Index of trips that are waiting for a driver, grouped by area.
//
// Event-driven matching needs to answer one question fast:
//   "A driver just became free at (lat, lng). Which nearby trip has waited longest?"
//
// Trips are grouped by H3 resolution-7 zone (~5 km² hexagons). Inside a zone they
// are kept sorted by (created_ms, trip_id), oldest first. A lookup checks the
// driver's zone plus enough rings of neighbouring zones to cover the search radius,
// and returns the oldest trips within range.
//
// Concurrency: zones are spread over 64 striped mutexes. erase() is the CLAIM
// operation: when several threads try to take the same trip, exactly one erase()
// returns true. The index is only a hint; the authoritative "is this trip
// waiting?" flag lives in the dispatcher's Pending record.
#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <map>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/geo/geo.h"

namespace ul {

struct WaitingEntry {
    int64_t created_ms = 0;
    int64_t trip_id = 0;
    double lat = 0, lng = 0;
    geo::Cell zone = 0;
};

class WaitingIndex {
public:
    // max_radius_m: the largest pickup distance we will ever search (decides how
    // many rings of neighbouring zones a lookup must visit).
    explicit WaitingIndex(int resolution = 7, double max_radius_m = 4000, std::size_t scan_per_zone = 64)
        : res_(resolution), scan_per_zone_(scan_per_zone) {
        double edge_km = 1.4;
        getHexagonEdgeLengthAvgKm(resolution, &edge_km);
        // A ring of hexagons extends at least ~1.5 edge lengths further out.
        rings_ = 1 + static_cast<int>(std::ceil(max_radius_m / 1000.0 / (1.5 * edge_km)));
    }

    geo::Cell zone_of(double lat, double lng) const { return geo::cell_of(lat, lng, res_); }
    geo::Cell zone_of_cell(geo::Cell c) const { return geo::parent_of(c, res_); }

    void insert(const WaitingEntry& e) {
        auto& s = stripe(e.zone);
        std::lock_guard<std::mutex> lk(s.mu);
        auto [it, inserted] = s.zones[e.zone].emplace(Key{e.created_ms, e.trip_id}, Pos{e.lat, e.lng});
        if (inserted) size_.fetch_add(1, std::memory_order_relaxed);
    }

    // Claim: true only for the one caller that actually removed the entry.
    bool erase(geo::Cell zone, int64_t created_ms, int64_t trip_id) {
        auto& s = stripe(zone);
        std::lock_guard<std::mutex> lk(s.mu);
        auto zit = s.zones.find(zone);
        if (zit == s.zones.end()) return false;
        if (zit->second.erase(Key{created_ms, trip_id}) == 0) return false;
        if (zit->second.empty()) s.zones.erase(zit);
        size_.fetch_sub(1, std::memory_order_relaxed);
        return true;
    }

    // Oldest waiting trips within max_m of (lat, lng), oldest first, at most `limit`.
    void oldest_near(double lat, double lng, double max_m, std::size_t limit, std::vector<WaitingEntry>& out) const {
        out.clear();
        geo::Cell origin = zone_of(lat, lng);
        if (origin == 0) return;
        std::vector<geo::Cell> zones, r;
        for (int k = 0; k <= rings_; ++k) {
            geo::ring(origin, k, r);
            zones.insert(zones.end(), r.begin(), r.end());
        }
        for (geo::Cell z : zones) {
            auto& s = stripe(z);
            std::lock_guard<std::mutex> lk(s.mu);
            auto zit = s.zones.find(z);
            if (zit == s.zones.end()) continue;
            std::size_t scanned = 0;  // bounded work per zone, even with thousands waiting
            for (auto& [key, pos] : zit->second) {
                if (++scanned > scan_per_zone_) break;
                if (geo::haversine_m(lat, lng, pos.lat, pos.lng) <= max_m)
                    out.push_back({key.first, key.second, pos.lat, pos.lng, z});
            }
        }
        std::sort(out.begin(), out.end(), [](const WaitingEntry& a, const WaitingEntry& b) {
            return a.created_ms != b.created_ms ? a.created_ms < b.created_ms : a.trip_id < b.trip_id;
        });
        if (out.size() > limit) out.resize(limit);
    }

    std::size_t size() const { return size_.load(std::memory_order_relaxed); }
    int rings() const { return rings_; }

private:
    using Key = std::pair<int64_t, int64_t>;  // (created_ms, trip_id): oldest first, unique
    struct Pos {
        double lat, lng;
    };
    static constexpr int kStripes = 64;
    struct Stripe {
        mutable std::mutex mu;
        std::unordered_map<geo::Cell, std::map<Key, Pos>> zones;
    };
    Stripe& stripe(geo::Cell z) const { return stripes_[(z * 0x9E3779B97F4A7C15ull >> 40) % kStripes]; }

    int res_;
    int rings_ = 1;
    std::size_t scan_per_zone_;
    mutable Stripe stripes_[kStripes];
    std::atomic<std::size_t> size_{0};
};

}  // namespace ul
