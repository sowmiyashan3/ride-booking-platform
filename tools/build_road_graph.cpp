// Builds the road graph used for travel-time matching from an OpenStreetMap extract.
//
//   ./build/build_road_graph dallas.osm.pbf data/roads.bin [--bbox min_lat,min_lng,max_lat,max_lng]
//
// Get an extract on your machine, e.g. Dallas from BBBike (download.bbbike.org/osm/bbbike/Dallas/)
// or Texas from Geofabrik, then crop it with --bbox.
//
// What it does:
//   1. keeps drivable ways (highway=motorway ... residential, service; not footways,
//      private roads or roads under construction), with their one-way rules;
//   2. keeps only nodes where roads meet, a way's ends, and a point every ~250 m on
//      long roads, joining the segments in between (far fewer nodes to search);
//   3. gives each edge a free-flow time = length / speed, speed from maxspeed if
//      tagged, otherwise from the road class;
//   4. keeps the largest strongly connected component, so every node can reach
//      every other (no dead islands such as a gated parking lot).
#include <osmium/handler.hpp>
#include <osmium/handler/node_locations_for_ways.hpp>
#include <osmium/index/map/flex_mem.hpp>
#include <osmium/io/any_input.hpp>
#include <osmium/visitor.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/geo/geo.h"
#include "core/geo/road_graph.h"

namespace {

// Typical urban free-flow speeds, km/h.
double class_speed_kmh(const std::string& h) {
    static const std::unordered_map<std::string, double> s = {
        {"motorway", 100}, {"motorway_link", 60}, {"trunk", 80},       {"trunk_link", 50},
        {"primary", 60},   {"primary_link", 40},  {"secondary", 50},  {"secondary_link", 35},
        {"tertiary", 40},  {"tertiary_link", 30}, {"unclassified", 35}, {"residential", 30},
        {"living_street", 10}, {"service", 15},   {"road", 30}};
    auto it = s.find(h);
    return it == s.end() ? -1 : it->second;
}

double parse_maxspeed_kmh(const char* v) {
    if (!v) return -1;
    char* end = nullptr;
    double x = std::strtod(v, &end);
    if (end == v || x <= 0) return -1;
    if (std::strstr(end, "mph")) x *= 1.609;
    return x;
}

struct Way {
    std::vector<uint64_t> nodes;
    std::vector<ul::GeoPoint> pts;
    double kmh;
    int dir;  // 0 both, 1 forward only, -1 backward only
};

struct Collector : osmium::handler::Handler {
    std::vector<Way> ways;
    std::unordered_map<uint64_t, uint32_t> uses;  // OSM node id -> number of way references
    bool have_bbox = false;
    double b[4];
    void way(const osmium::Way& w) {
        const char* h = w.tags()["highway"];
        if (!h) return;
        double kmh = class_speed_kmh(h);
        if (kmh < 0) return;
        const char* access = w.tags()["access"];
        const char* mv = w.tags()["motor_vehicle"];
        if ((access && (!std::strcmp(access, "no") || !std::strcmp(access, "private"))) || (mv && !std::strcmp(mv, "no")))
            return;
        if (w.tags().has_tag("area", "yes")) return;
        double ms = parse_maxspeed_kmh(w.tags()["maxspeed"]);
        if (ms > 0) kmh = ms * 0.85;  // signals, turns: rarely at the limit in a city
        Way out;
        out.kmh = kmh;
        const char* ow = w.tags()["oneway"];
        bool implied = !std::strcmp(h, "motorway") || w.tags().has_tag("junction", "roundabout");
        if (ow && (!std::strcmp(ow, "yes") || !std::strcmp(ow, "1") || !std::strcmp(ow, "true"))) out.dir = 1;
        else if (ow && !std::strcmp(ow, "-1")) out.dir = -1;
        else if (ow && !std::strcmp(ow, "no")) out.dir = 0;
        else out.dir = implied ? 1 : 0;
        for (const auto& nr : w.nodes()) {
            if (!nr.location().valid()) continue;
            double lat = nr.location().lat(), lng = nr.location().lon();
            if (have_bbox && (lat < b[0] || lat > b[2] || lng < b[1] || lng > b[3])) {
                if (out.nodes.size() >= 2) ways.push_back(out);  // split where the way leaves the box
                out.nodes.clear();
                out.pts.clear();
                continue;
            }
            out.nodes.push_back(static_cast<uint64_t>(nr.ref()));
            out.pts.push_back({lat, lng});
        }
        if (out.nodes.size() >= 2) ways.push_back(std::move(out));
    }
};

// Kosaraju: largest strongly connected component (iterative, no recursion).
std::vector<char> largest_scc(uint32_t n, const std::vector<ul::RoadGraph::BuildEdge>& edges) {
    std::vector<uint32_t> off(n + 1, 0), roff(n + 1, 0);
    for (auto& e : edges) ++off[e.from + 1], ++roff[e.to + 1];
    for (uint32_t i = 0; i < n; ++i) off[i + 1] += off[i], roff[i + 1] += roff[i];
    std::vector<uint32_t> adj(edges.size()), radj(edges.size());
    {
        auto p = off, rp = roff;
        for (auto& e : edges) adj[p[e.from]++] = e.to, radj[rp[e.to]++] = e.from;
    }
    std::vector<char> seen(n, 0);
    std::vector<uint32_t> order;
    order.reserve(n);
    std::vector<std::pair<uint32_t, uint32_t>> st;
    for (uint32_t s = 0; s < n; ++s) {
        if (seen[s]) continue;
        seen[s] = 1;
        st.push_back({s, off[s]});
        while (!st.empty()) {
            auto& [u, k] = st.back();
            if (k < off[u + 1]) {
                uint32_t v = adj[k++];
                if (!seen[v]) seen[v] = 1, st.push_back({v, off[v]});
            } else {
                order.push_back(u);
                st.pop_back();
            }
        }
    }
    std::vector<int32_t> comp(n, -1);
    std::vector<uint32_t> sizes;
    std::vector<uint32_t> stack;
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
        if (comp[*it] >= 0) continue;
        int32_t c = static_cast<int32_t>(sizes.size());
        sizes.push_back(0);
        stack.push_back(*it);
        comp[*it] = c;
        while (!stack.empty()) {
            uint32_t u = stack.back();
            stack.pop_back();
            ++sizes[static_cast<size_t>(c)];
            for (uint32_t k = roff[u]; k < roff[u + 1]; ++k)
                if (comp[radj[k]] < 0) comp[radj[k]] = c, stack.push_back(radj[k]);
        }
    }
    int32_t best = static_cast<int32_t>(std::max_element(sizes.begin(), sizes.end()) - sizes.begin());
    std::vector<char> keep(n);
    for (uint32_t i = 0; i < n; ++i) keep[i] = comp[i] == best;
    return keep;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s input.osm.pbf output.bin [--bbox min_lat,min_lng,max_lat,max_lng]\n", argv[0]);
        return 2;
    }
    Collector col;
    for (int i = 3; i + 1 < argc; i += 2)
        if (!std::strcmp(argv[i], "--bbox") &&
            std::sscanf(argv[i + 1], "%lf,%lf,%lf,%lf", &col.b[0], &col.b[1], &col.b[2], &col.b[3]) == 4)
            col.have_bbox = true;

    using Index = osmium::index::map::FlexMem<osmium::unsigned_object_id_type, osmium::Location>;
    Index index;
    osmium::handler::NodeLocationsForWays<Index> locations{index};
    locations.ignore_errors();
    osmium::io::Reader reader{argv[1], osmium::osm_entity_bits::node | osmium::osm_entity_bits::way};
    osmium::apply(reader, locations, col);
    reader.close();
    std::printf("drivable ways: %zu\n", col.ways.size());

    for (auto& w : col.ways)
        for (std::size_t i = 0; i < w.nodes.size(); ++i) col.uses[w.nodes[i]] += (i == 0 || i + 1 == w.nodes.size()) ? 2 : 1;

    // Graph nodes: intersections and way ends, plus a point every ~250 m.
    std::unordered_map<uint64_t, uint32_t> id_of;
    std::vector<ul::GeoPoint> nodes;
    std::vector<ul::RoadGraph::BuildEdge> edges;
    auto node = [&](uint64_t osm, ul::GeoPoint p) {
        auto [it, fresh] = id_of.try_emplace(osm, static_cast<uint32_t>(nodes.size()));
        if (fresh) nodes.push_back(p);
        return it->second;
    };
    for (auto& w : col.ways) {
        double mps = w.kmh / 3.6;
        uint32_t from = node(w.nodes[0], w.pts[0]);
        double len = 0;
        std::vector<ul::GeoPoint> shape;  // the bends between two kept nodes, so routes follow the road
        for (std::size_t i = 1; i < w.nodes.size(); ++i) {
            len += ul::geo::haversine_m(w.pts[i - 1].lat, w.pts[i - 1].lng, w.pts[i].lat, w.pts[i].lng);
            bool last = i + 1 == w.nodes.size();
            if (!last && col.uses[w.nodes[i]] < 2 && len < 250) {
                shape.push_back(w.pts[i]);
                continue;
            }
            uint32_t to = node(w.nodes[i], w.pts[i]);
            if (from != to) {
                if (w.dir >= 0) edges.push_back({from, to, len / mps, len, shape});
                if (w.dir <= 0) edges.push_back({to, from, len / mps, len, {shape.rbegin(), shape.rend()}});
            }
            from = to;
            len = 0;
            shape.clear();
        }
    }
    std::printf("graph before cleanup: %zu nodes, %zu edges\n", nodes.size(), edges.size());

    auto keep = largest_scc(static_cast<uint32_t>(nodes.size()), edges);
    std::vector<uint32_t> remap(nodes.size(), UINT32_MAX);
    std::vector<ul::GeoPoint> kept_nodes;
    for (uint32_t i = 0; i < nodes.size(); ++i)
        if (keep[i]) remap[i] = static_cast<uint32_t>(kept_nodes.size()), kept_nodes.push_back(nodes[i]);
    std::vector<ul::RoadGraph::BuildEdge> kept_edges;
    double km = 0;
    for (auto& e : edges)
        if (keep[e.from] && keep[e.to]) {
            kept_edges.push_back({remap[e.from], remap[e.to], e.seconds, e.meters, e.shape});
            km += e.meters / 1000;
        }
    auto g = ul::RoadGraph::from_edges(std::move(kept_nodes), kept_edges);
    std::string err;
    if (!g.save(argv[2], &err)) {
        std::fprintf(stderr, "%s\n", err.c_str());
        return 1;
    }
    double a, b, c, d;
    g.bounds(a, b, c, d);
    std::printf("largest connected network: %u nodes, %u directed edges (%.0f km of lanes)\n", g.node_count(),
                g.edge_count(), km);
    std::printf("bounds: lat %.4f..%.4f  lng %.4f..%.4f\nwrote %s\n", a, c, b, d, argv[2]);
    return 0;
}
