// Road network for travel-time (ETA) matching.
//
// Straight-line distance lies about how long a pickup takes: a driver 800 m away
// across a river or a highway may need 6 minutes, while one 1.5 km away on the same
// avenue needs 2. So matching can rank drivers by *driving time* instead.
//
// The graph is built offline from OpenStreetMap by tools/build_road_graph (which
// needs libosmium) and loaded here from a compact binary file (no OSM library at
// run time):
//
//   nodes   intersections (plus extra points on long roads), as float lat/lng
//   edges   directed road segments in CSR form (offset[n+1], target[m]) with a
//           free-flow travel time in deciseconds. One-way streets have one edge.
//
// Query: "how long would each of these drivers take to reach this pickup?" is ONE
// Dijkstra search from the pickup over the REVERSED edges (driver -> pickup), bounded
// by max_s, which stops as soon as every candidate's node is settled. One search
// answers all 16 candidates at once.
//
// Thread safety: the graph is immutable after load; each thread keeps its own
// scratch arrays (thread_local), so any number of matcher threads can query at once.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace ul {

struct GeoPoint {
    double lat, lng;
};

class RoadGraph {
public:
    // --- building (used by the tool and by tests) ---
    struct BuildEdge {
        uint32_t from, to;
        double seconds, meters;
        std::vector<GeoPoint> shape;  // the road's real shape between the two nodes (interior points)
    };
    static RoadGraph from_edges(std::vector<GeoPoint> nodes, const std::vector<BuildEdge>& edges);
    bool save(const std::string& path, std::string* err = nullptr) const;

    // --- loading ---
    bool load(const std::string& path, std::string* err = nullptr);
    bool empty() const { return lat_.empty(); }
    uint32_t node_count() const { return static_cast<uint32_t>(lat_.size()); }
    uint32_t edge_count() const { return static_cast<uint32_t>(target_.size()); }

    // Nearest node (within ~1 km), or UINT32_MAX. `dist_m` = how far the point is from it.
    uint32_t nearest_node(double lat, double lng, double* dist_m = nullptr) const;

    // Driving time in seconds from each source to the target, or -1 if unreachable
    // within max_s. Includes the short stretch from each point to its nearest node.
    void times_to(GeoPoint target, std::span<const GeoPoint> sources, double max_s, std::vector<double>& out) const;
    double time_between(GeoPoint from, GeoPoint to, double max_s = 3600) const;

    // The fastest route itself: a polyline that follows the streets (every bend,
    // from the OSM geometry), so a drawn route or a simulated car never cuts through
    // buildings. `points` starts at the road node nearest `from` and ends at the one
    // nearest `to` (snapped_from / snapped_to).
    struct Route {
        bool found = false;
        double seconds = 0, meters = 0;
        std::vector<GeoPoint> points;
        GeoPoint snapped_from{0, 0}, snapped_to{0, 0};
    };
    Route route(GeoPoint from, GeoPoint to, double max_s = 7200) const;
    bool has_shapes() const { return !shape_lat_.empty(); }

    GeoPoint node_pos(uint32_t i) const { return {lat_[i], lng_[i]}; }
    template <typename Fn>  // fn(from, to, seconds) for every directed edge
    void for_each_edge(Fn&& fn) const {
        for (uint32_t u = 0; u + 1 < offset_.size(); ++u)
            for (uint32_t k = offset_[u]; k < offset_[u + 1]; ++k) fn(u, target_[k], time_ds_[k] / 10.0);
    }

    // Bounding box (for tools / sanity checks).
    void bounds(double& min_lat, double& min_lng, double& max_lat, double& max_lng) const;

    // Statistics of the last query on this thread (for metrics).
    static uint32_t last_settled();

    static constexpr double kAccessSpeedMps = 8.0;  // point -> nearest node, ~30 km/h

private:
    void build_index();
    void build_reverse();
    static int64_t cell_key(int32_t ix, int32_t iy) { return (static_cast<int64_t>(ix) << 32) ^ static_cast<uint32_t>(iy); }

    std::vector<float> lat_, lng_;
    std::vector<uint32_t> offset_, target_, time_ds_;       // forward CSR
    std::vector<uint32_t> roffset_, rtarget_, rtime_ds_;    // reverse CSR (edges into each node)
    std::vector<uint32_t> shape_off_;                        // per forward edge: its slice of shape_lat_/lng_
    std::vector<float> shape_lat_, shape_lng_;
    std::unordered_map<int64_t, std::vector<uint32_t>> grid_;  // ~250 m cells -> nodes
    static constexpr double kCellDeg = 0.0025;
};

}  // namespace ul
