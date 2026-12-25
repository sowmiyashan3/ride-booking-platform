#include <gtest/gtest.h>

#include <cmath>
#include <cstdio>
#include <limits>
#include <queue>
#include <random>

#include "core/geo/geo.h"
#include "core/geo/road_graph.h"

using namespace ul;

namespace {

// Points along a line of latitude, ~111 m apart in longitude at the equator-ish lat 0.001.
GeoPoint P(double x_km, double y_km) { return {y_km / 111.0, x_km / 111.0}; }

// Two east-west streets 0.4 km apart with a river between them, and ONE bridge
// at the far east end.
//   north street:  N0 - N1 - N2 - N3 - N4 - N5      (y = 0.4 km)
//                                          |  bridge
//   south street:  S0 - S1 - S2 - S3 - S4 - S5      (y = 0)
RoadGraph river_town(double kmh = 36) {
    std::vector<GeoPoint> nodes;
    for (int i = 0; i < 6; ++i) nodes.push_back(P(i, 0.4));  // 0..5 north
    for (int i = 0; i < 6; ++i) nodes.push_back(P(i, 0.0));  // 6..11 south
    std::vector<RoadGraph::BuildEdge> e;
    double mps = kmh / 3.6;
    auto road = [&](uint32_t a, uint32_t b) {
        double m = geo::haversine_m(nodes[a].lat, nodes[a].lng, nodes[b].lat, nodes[b].lng);
        e.push_back({a, b, m / mps, m, {}});
        e.push_back({b, a, m / mps, m, {}});
    };
    for (uint32_t i = 0; i < 5; ++i) road(i, i + 1), road(6 + i, 7 + i);
    road(5, 11);  // the bridge
    return RoadGraph::from_edges(nodes, e);
}

// Independent check: plain forward Dijkstra from `s` (no early exit, no reverse graph).
double reference_seconds(const std::vector<std::vector<std::pair<uint32_t, double>>>& adj, uint32_t s, uint32_t t) {
    std::vector<double> d(adj.size(), std::numeric_limits<double>::infinity());
    using It = std::pair<double, uint32_t>;
    std::priority_queue<It, std::vector<It>, std::greater<>> pq;
    d[s] = 0;
    pq.push({0, s});
    while (!pq.empty()) {
        auto [du, u] = pq.top();
        pq.pop();
        if (du > d[u]) continue;
        for (auto [v, w] : adj[u])
            if (du + w < d[v]) d[v] = du + w, pq.push({d[v], v});
    }
    return d[t];
}

}  // namespace

TEST(RoadGraph, RiverMakesTheCloserDriverSlower) {
    RoadGraph g = river_town();
    GeoPoint pickup = P(0, 0.0);                        // south-west corner (S0)
    std::vector<GeoPoint> drivers = {P(0, 0.4),         // straight north, 400 m away, but across the river
                                     P(2, 0.0)};        // 2 km east on the same street
    std::vector<double> t;
    g.times_to(pickup, drivers, 3600, t);
    ASSERT_GE(t[0], 0);
    ASSERT_GE(t[1], 0);
    EXPECT_GT(t[0], t[1]) << "the driver across the river must drive 5 km east, over the bridge and back";
    EXPECT_NEAR(t[1], 2000 / 10.0, 5);                  // 2 km at 36 km/h = 200 s
    EXPECT_NEAR(t[0], 10400 / 10.0, 15);                // 5 + 0.4 + 5 km = 1040 s
    // With a 10-minute limit the across-the-river driver is simply out of reach.
    g.times_to(pickup, drivers, 600, t);
    EXPECT_EQ(t[0], -1);
    EXPECT_GE(t[1], 0);
}

TEST(RoadGraph, OneWayStreetsAreRespected) {
    std::vector<GeoPoint> nodes = {P(0, 0), P(1, 0), P(1, 1), P(0, 1)};  // a square block
    std::vector<RoadGraph::BuildEdge> e;
    auto one = [&](uint32_t a, uint32_t b) {
        double m = geo::haversine_m(nodes[a].lat, nodes[a].lng, nodes[b].lat, nodes[b].lng);
        e.push_back({a, b, m / 10.0, m, {}});
    };
    one(0, 1), one(1, 2), one(2, 3), one(3, 0);  // a one-way loop, counter-clockwise
    RoadGraph g = RoadGraph::from_edges(nodes, e);
    double fwd = g.time_between(nodes[0], nodes[1]);  // with the flow: 1 km
    double back = g.time_between(nodes[1], nodes[0]);  // against it: all the way round, 3 km
    EXPECT_NEAR(fwd, 100, 2);
    EXPECT_NEAR(back, 300, 4);
}

TEST(RoadGraph, SaveLoadRoundTripAndRejectsCorruptFiles) {
    RoadGraph g = river_town();
    std::string path = ::testing::TempDir() + "roads_test.bin";
    ASSERT_TRUE(g.save(path));
    RoadGraph h;
    ASSERT_TRUE(h.load(path));
    EXPECT_EQ(h.node_count(), g.node_count());
    EXPECT_EQ(h.edge_count(), g.edge_count());
    EXPECT_NEAR(h.time_between(P(0, 0), P(3, 0)), g.time_between(P(0, 0), P(3, 0)), 0.01);
    // Flip a target index past the node count: load must refuse rather than crash later.
    std::FILE* f = std::fopen(path.c_str(), "r+b");
    ASSERT_TRUE(f);
    // header 16 bytes, lat[n] + lng[n] floats, offset[n+1]: then target[0]
    std::fseek(f, static_cast<long>(16 + 8 * g.node_count() + 4 * (g.node_count() + 1)), SEEK_SET);
    uint32_t bad = 1u << 29;
    std::fwrite(&bad, 4, 1, f);
    std::fclose(f);
    RoadGraph broken;
    std::string err;
    EXPECT_FALSE(broken.load(path, &err));
    EXPECT_FALSE(err.empty());
    EXPECT_FALSE(RoadGraph().load("/nonexistent/roads.bin"));
}

TEST(RoadGraph, FarFromAnyRoadIsUnreachable) {
    RoadGraph g = river_town();
    EXPECT_EQ(g.time_between(P(0, 0), P(50, 50)), -1);  // 70 km from the network
}

// Real OpenStreetMap data (central Helsinki): the reverse, early-exit, multi-source
// search must give exactly what an independent plain forward Dijkstra gives.
TEST(RoadGraph, RealNetworkMatchesIndependentDijkstra) {
    RoadGraph g;
    std::string path = std::string(UL_TEST_DATA_DIR) + "/roads-helsinki.bin";
    ASSERT_TRUE(g.load(path)) << path;
    ASSERT_GT(g.node_count(), 500u);
    std::vector<std::vector<std::pair<uint32_t, double>>> adj(g.node_count());
    g.for_each_edge([&](uint32_t u, uint32_t v, double s) { adj[u].push_back({v, s}); });
    std::mt19937 rng(7);
    std::uniform_int_distribution<uint32_t> pick(0, g.node_count() - 1);
    for (int i = 0; i < 200; ++i) {
        uint32_t s = pick(rng), t = pick(rng);
        double expect = reference_seconds(adj, s, t);  // largest SCC: always reachable
        ASSERT_TRUE(std::isfinite(expect));
        double got = g.time_between(g.node_pos(s), g.node_pos(t));
        // Node positions are stored as float, so a query point is within centimetres
        // of its node: allow that sliver of "access" time.
        EXPECT_NEAR(got, expect, 0.05) << "from node " << s << " to " << t;
    }
}

TEST(RoadGraph, MultiSourceQueryEqualsSingleQueries) {
    RoadGraph g;
    ASSERT_TRUE(g.load(std::string(UL_TEST_DATA_DIR) + "/roads-helsinki.bin"));
    double a, b, c, d;
    g.bounds(a, b, c, d);
    std::mt19937 rng(3);
    std::uniform_real_distribution<double> la(a, c), ln(b, d);
    for (int round = 0; round < 20; ++round) {
        GeoPoint target{la(rng), ln(rng)};
        std::vector<GeoPoint> srcs;
        for (int k = 0; k < 16; ++k) srcs.push_back({la(rng), ln(rng)});
        std::vector<double> many;
        g.times_to(target, srcs, 3600, many);
        for (int k = 0; k < 16; ++k) EXPECT_NEAR(many[static_cast<size_t>(k)], g.time_between(srcs[static_cast<size_t>(k)], target), 1e-6);
    }
}

TEST(RoadGraph, RouteFollowsTheRoadsAndAroundTheRiver) {
    RoadGraph g = river_town();
    // From the north bank to the south bank directly opposite: the route must go
    // east to the bridge and back (5 + 0.4 + 5 km), never straight across the water.
    auto r = g.route(P(0, 0.4), P(0, 0.0));
    ASSERT_TRUE(r.found);
    EXPECT_NEAR(r.meters, 10400, 60);
    EXPECT_NEAR(r.seconds, r.meters / 10.0, 5);
    // Every step of the line is a real road segment (both banks, or the bridge at x=5 km).
    for (std::size_t i = 1; i < r.points.size(); ++i) {
        bool north = std::abs(r.points[i].lat - P(0, 0.4).lat) < 1e-6 && std::abs(r.points[i - 1].lat - P(0, 0.4).lat) < 1e-6;
        bool south = std::abs(r.points[i].lat) < 1e-6 && std::abs(r.points[i - 1].lat) < 1e-6;
        bool bridge = std::abs(r.points[i].lng - P(5, 0).lng) < 1e-6 && std::abs(r.points[i - 1].lng - P(5, 0).lng) < 1e-6;
        EXPECT_TRUE(north || south || bridge) << "segment " << i << " leaves the roads";
    }
}

TEST(RoadGraph, RouteKeepsTheRoadShapeAndSurvivesSaveLoad) {
    // One curved road (a quarter circle), stored as a single edge with interior shape points.
    std::vector<GeoPoint> nodes = {P(0, 0), P(1, 1)};
    std::vector<GeoPoint> bend;
    for (int i = 1; i < 10; ++i) {
        double a = M_PI / 2 * i / 10;
        bend.push_back(P(1 - std::cos(a), std::sin(a)));
    }
    double m = 1000 * M_PI / 2;
    std::vector<RoadGraph::BuildEdge> e = {{0, 1, m / 10, m, bend},
                                           {1, 0, m / 10, m, std::vector<GeoPoint>(bend.rbegin(), bend.rend())}};
    RoadGraph g = RoadGraph::from_edges(nodes, e);
    std::string path = ::testing::TempDir() + "roads_shape.bin";
    ASSERT_TRUE(g.save(path));
    RoadGraph h;
    ASSERT_TRUE(h.load(path));
    EXPECT_TRUE(h.has_shapes());
    auto r = h.route(nodes[0], nodes[1]);
    ASSERT_TRUE(r.found);
    EXPECT_EQ(r.points.size(), 11u);           // both ends + 9 bend points
    EXPECT_NEAR(r.meters, m, 25);               // the arc (~1571 m), not the 1414 m chord
    auto back = h.route(nodes[1], nodes[0]);
    EXPECT_NEAR(back.points[1].lat, bend.back().lat, 1e-6);  // reverse direction, reversed shape
}

TEST(RoadGraph, RouteOnRealNetworkAgreesWithTravelTime) {
    RoadGraph g;
    ASSERT_TRUE(g.load(std::string(UL_TEST_DATA_DIR) + "/roads-helsinki.bin"));
    std::mt19937 rng(9);
    std::uniform_int_distribution<uint32_t> pick(0, g.node_count() - 1);
    for (int i = 0; i < 50; ++i) {
        GeoPoint a = g.node_pos(pick(rng)), b = g.node_pos(pick(rng));
        auto r = g.route(a, b);
        ASSERT_TRUE(r.found);
        EXPECT_NEAR(r.seconds, g.time_between(a, b), 0.05);  // forward route == reverse search
        double crow = geo::haversine_m(a.lat, a.lng, b.lat, b.lng);
        EXPECT_GE(r.meters + 1, crow);  // a road route can't be shorter than the straight line
    }
}
