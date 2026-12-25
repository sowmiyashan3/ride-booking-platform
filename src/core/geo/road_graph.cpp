#include "core/geo/road_graph.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <queue>

#include "core/geo/geo.h"

namespace ul {

namespace {

constexpr char kMagicV1[8] = {'U', 'L', 'R', 'O', 'A', 'D', '1', '\0'};  // nodes + edges
constexpr char kMagic[8] = {'U', 'L', 'R', 'O', 'A', 'D', '2', '\0'};    // + road shapes

struct Scratch {
    std::vector<float> dist;      // seconds; +inf = not reached
    std::vector<uint32_t> touched;
    std::vector<uint8_t> want;    // node is a source we still need
    std::vector<uint32_t> parent; // route(): edge used to reach each node
    uint32_t settled = 0;
};
thread_local Scratch t_scratch;

template <typename T>
bool write_vec(std::FILE* f, const std::vector<T>& v) {
    return v.empty() || std::fwrite(v.data(), sizeof(T), v.size(), f) == v.size();
}
template <typename T>
bool read_vec(std::FILE* f, std::vector<T>& v, std::size_t n) {
    v.resize(n);
    return n == 0 || std::fread(v.data(), sizeof(T), n, f) == n;
}

}  // namespace

RoadGraph RoadGraph::from_edges(std::vector<GeoPoint> nodes, const std::vector<BuildEdge>& edges) {
    RoadGraph g;
    g.lat_.reserve(nodes.size());
    g.lng_.reserve(nodes.size());
    for (auto& p : nodes) {
        g.lat_.push_back(static_cast<float>(p.lat));
        g.lng_.push_back(static_cast<float>(p.lng));
    }
    std::size_t n = nodes.size();
    g.offset_.assign(n + 1, 0);
    for (auto& e : edges) ++g.offset_[e.from + 1];
    for (std::size_t i = 0; i < n; ++i) g.offset_[i + 1] += g.offset_[i];
    g.target_.resize(edges.size());
    g.time_ds_.resize(edges.size());
    std::vector<uint32_t> pos(g.offset_.begin(), g.offset_.end() - 1);
    std::vector<const BuildEdge*> at(edges.size());
    for (auto& e : edges) {
        uint32_t k = pos[e.from]++;
        g.target_[k] = e.to;
        g.time_ds_[k] = std::max<uint32_t>(1, static_cast<uint32_t>(std::lround(e.seconds * 10)));
        at[k] = &e;
    }
    g.shape_off_.assign(1, 0);  // shapes in CSR edge order
    for (auto* e : at) {
        for (auto& p : e->shape) {
            g.shape_lat_.push_back(static_cast<float>(p.lat));
            g.shape_lng_.push_back(static_cast<float>(p.lng));
        }
        g.shape_off_.push_back(static_cast<uint32_t>(g.shape_lat_.size()));
    }
    g.build_reverse();
    g.build_index();
    return g;
}

bool RoadGraph::save(const std::string& path, std::string* err) const {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) {
        if (err) *err = "cannot write " + path;
        return false;
    }
    uint32_t n = node_count(), m = edge_count(), s = static_cast<uint32_t>(shape_lat_.size());
    std::vector<uint32_t> off = shape_off_;
    if (off.size() != std::size_t{m} + 1) off.assign(std::size_t{m} + 1, 0);
    bool ok = std::fwrite(kMagic, 1, 8, f) == 8 && std::fwrite(&n, 4, 1, f) == 1 && std::fwrite(&m, 4, 1, f) == 1 &&
              write_vec(f, lat_) && write_vec(f, lng_) && write_vec(f, offset_) && write_vec(f, target_) &&
              write_vec(f, time_ds_) && std::fwrite(&s, 4, 1, f) == 1 && write_vec(f, off) && write_vec(f, shape_lat_) &&
              write_vec(f, shape_lng_);
    ok = (std::fclose(f) == 0) && ok;
    if (!ok && err) *err = "write failed: " + path;
    return ok;
}

bool RoadGraph::load(const std::string& path, std::string* err) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        if (err) *err = "cannot open " + path;
        return false;
    }
    char magic[8];
    uint32_t n = 0, m = 0;
    bool ok = std::fread(magic, 1, 8, f) == 8 && std::fread(&n, 4, 1, f) == 1 && std::fread(&m, 4, 1, f) == 1 &&
              n < (1u << 30) && m < (1u << 31);
    bool v2 = ok && std::memcmp(magic, kMagic, 8) == 0, v1 = ok && std::memcmp(magic, kMagicV1, 8) == 0;
    ok = (v1 || v2) && read_vec(f, lat_, n) && read_vec(f, lng_, n) && read_vec(f, offset_, std::size_t{n} + 1) &&
         read_vec(f, target_, m) && read_vec(f, time_ds_, m);
    shape_off_.clear();
    shape_lat_.clear();
    shape_lng_.clear();
    if (ok && v2) {
        uint32_t s = 0;
        ok = std::fread(&s, 4, 1, f) == 1 && s < (1u << 31) && read_vec(f, shape_off_, std::size_t{m} + 1) &&
             read_vec(f, shape_lat_, s) && read_vec(f, shape_lng_, s);
        ok = ok && shape_off_.front() == 0 && shape_off_.back() == s;
        for (uint32_t k = 0; ok && k < m; ++k) ok = shape_off_[k] <= shape_off_[k + 1];
        if (ok && s == 0) shape_off_.clear();
    }
    std::fclose(f);
    if (ok) {  // validate the structure before trusting it
        ok = offset_.front() == 0 && offset_.back() == m;
        for (uint32_t i = 0; ok && i < n; ++i) ok = offset_[i] <= offset_[i + 1];
        for (uint32_t k = 0; ok && k < m; ++k) ok = target_[k] < n;
    }
    if (!ok) {
        if (err) *err = "not a valid road graph: " + path;
        *this = RoadGraph{};
        return false;
    }
    build_reverse();
    build_index();
    return true;
}

void RoadGraph::build_reverse() {
    std::size_t n = lat_.size(), m = target_.size();
    roffset_.assign(n + 1, 0);
    for (std::size_t k = 0; k < m; ++k) ++roffset_[target_[k] + 1];
    for (std::size_t i = 0; i < n; ++i) roffset_[i + 1] += roffset_[i];
    rtarget_.resize(m);
    rtime_ds_.resize(m);
    std::vector<uint32_t> pos(roffset_.begin(), roffset_.end() - 1);
    for (uint32_t u = 0; u < n; ++u)
        for (uint32_t k = offset_[u]; k < offset_[u + 1]; ++k) {
            uint32_t r = pos[target_[k]]++;
            rtarget_[r] = u;  // edge u -> target, stored at target as "from u"
            rtime_ds_[r] = time_ds_[k];
        }
}

void RoadGraph::build_index() {
    grid_.clear();
    for (uint32_t i = 0; i < lat_.size(); ++i) {
        auto ix = static_cast<int32_t>(std::floor(lat_[i] / kCellDeg)), iy = static_cast<int32_t>(std::floor(lng_[i] / kCellDeg));
        grid_[cell_key(ix, iy)].push_back(i);
    }
}

uint32_t RoadGraph::nearest_node(double lat, double lng, double* dist_m) const {
    auto ix = static_cast<int32_t>(std::floor(lat / kCellDeg)), iy = static_cast<int32_t>(std::floor(lng / kCellDeg));
    uint32_t best = UINT32_MAX;
    double best_d = std::numeric_limits<double>::infinity();
    for (int r = 1; r <= 4; ++r) {  // 3x3 cells, then wider rings up to ~1 km
        for (int dx = -r; dx <= r; ++dx)
            for (int dy = -r; dy <= r; ++dy) {
                if (std::max(std::abs(dx), std::abs(dy)) != r && r > 1) continue;  // ring only
                auto it = grid_.find(cell_key(ix + dx, iy + dy));
                if (it == grid_.end()) continue;
                for (uint32_t v : it->second) {
                    double d = geo::haversine_m(lat, lng, lat_[v], lng_[v]);
                    if (d < best_d) {
                        best_d = d;
                        best = v;
                    }
                }
            }
        // After ring r, any unvisited node is at least r cells away (a cell is narrower
        // east-west by cos(lat)): stop once nothing closer can exist.
        if (best != UINT32_MAX && best_d < r * kCellDeg * 111000 * std::cos(lat * M_PI / 180)) break;
    }
    if (dist_m) *dist_m = best_d;
    return best;
}

void RoadGraph::times_to(GeoPoint target, std::span<const GeoPoint> sources, double max_s, std::vector<double>& out) const {
    out.assign(sources.size(), -1);
    if (empty() || sources.empty()) return;
    double t_off = 0;
    uint32_t t = nearest_node(target.lat, target.lng, &t_off);
    if (t == UINT32_MAX) return;

    Scratch& sc = t_scratch;
    std::size_t n = lat_.size();
    if (sc.dist.size() != n) {
        sc.dist.assign(n, std::numeric_limits<float>::infinity());
        sc.want.assign(n, 0);
    }
    std::vector<uint32_t> src_node(sources.size());
    std::vector<double> src_off(sources.size());
    uint32_t remaining = 0;
    for (std::size_t i = 0; i < sources.size(); ++i) {
        src_node[i] = nearest_node(sources[i].lat, sources[i].lng, &src_off[i]);
        if (src_node[i] != UINT32_MAX && !sc.want[src_node[i]]) {
            sc.want[src_node[i]] = 1;
            ++remaining;
        }
    }

    // Dijkstra from the target over reversed edges, in deciseconds.
    using Item = std::pair<float, uint32_t>;
    std::priority_queue<Item, std::vector<Item>, std::greater<>> pq;
    float limit = static_cast<float>(max_s * 10);
    sc.dist[t] = 0;
    sc.touched.push_back(t);
    pq.push({0.f, t});
    sc.settled = 0;
    while (!pq.empty() && remaining > 0) {
        auto [d, u] = pq.top();
        pq.pop();
        if (d > sc.dist[u]) continue;  // stale entry
        ++sc.settled;
        if (sc.want[u]) {
            sc.want[u] = 2;  // settled: final
            --remaining;
        }
        for (uint32_t k = roffset_[u]; k < roffset_[u + 1]; ++k) {
            uint32_t v = rtarget_[k];
            float nd = d + static_cast<float>(rtime_ds_[k]);
            if (nd < sc.dist[v] && nd <= limit) {
                if (sc.dist[v] == std::numeric_limits<float>::infinity()) sc.touched.push_back(v);
                sc.dist[v] = nd;
                pq.push({nd, v});
            }
        }
    }
    double access_t = t_off / kAccessSpeedMps;
    for (std::size_t i = 0; i < sources.size(); ++i) {
        uint32_t s = src_node[i];
        if (s == UINT32_MAX || sc.want[s] != 2) continue;
        double secs = sc.dist[s] / 10.0 + access_t + src_off[i] / kAccessSpeedMps;
        if (secs <= max_s) out[i] = secs;
    }
    // Reset only what we touched: the next query costs O(visited), not O(n).
    for (uint32_t v : sc.touched) sc.dist[v] = std::numeric_limits<float>::infinity();
    sc.touched.clear();
    for (uint32_t s : src_node)
        if (s != UINT32_MAX) sc.want[s] = 0;
}

double RoadGraph::time_between(GeoPoint from, GeoPoint to, double max_s) const {
    std::vector<double> out;
    GeoPoint src[1] = {from};
    times_to(to, src, max_s, out);
    return out[0];
}

void RoadGraph::bounds(double& min_lat, double& min_lng, double& max_lat, double& max_lng) const {
    min_lat = min_lng = std::numeric_limits<double>::infinity();
    max_lat = max_lng = -std::numeric_limits<double>::infinity();
    for (std::size_t i = 0; i < lat_.size(); ++i) {
        min_lat = std::min<double>(min_lat, lat_[i]);
        max_lat = std::max<double>(max_lat, lat_[i]);
        min_lng = std::min<double>(min_lng, lng_[i]);
        max_lng = std::max<double>(max_lng, lng_[i]);
    }
}

RoadGraph::Route RoadGraph::route(GeoPoint from, GeoPoint to, double max_s) const {
    Route r;
    if (empty()) return r;
    double off_s = 0, off_t = 0;
    uint32_t s = nearest_node(from.lat, from.lng, &off_s), t = nearest_node(to.lat, to.lng, &off_t);
    if (s == UINT32_MAX || t == UINT32_MAX) return r;
    r.snapped_from = node_pos(s);
    r.snapped_to = node_pos(t);
    Scratch& sc = t_scratch;
    std::size_t n = lat_.size();
    if (sc.dist.size() != n) {
        sc.dist.assign(n, std::numeric_limits<float>::infinity());
        sc.want.assign(n, 0);
    }
    if (sc.parent.size() != n) sc.parent.assign(n, UINT32_MAX);
    using Item = std::pair<float, uint32_t>;
    std::priority_queue<Item, std::vector<Item>, std::greater<>> pq;
    float limit = static_cast<float>(max_s * 10);
    sc.dist[s] = 0;
    sc.parent[s] = UINT32_MAX;
    sc.touched.push_back(s);
    pq.push({0.f, s});
    bool reached = s == t;
    while (!pq.empty() && !reached) {  // plain forward Dijkstra, stop when the target is settled
        auto [d, u] = pq.top();
        pq.pop();
        if (d > sc.dist[u]) continue;
        if (u == t) {
            reached = true;
            break;
        }
        for (uint32_t k = offset_[u]; k < offset_[u + 1]; ++k) {
            uint32_t v = target_[k];
            float nd = d + static_cast<float>(time_ds_[k]);
            if (nd < sc.dist[v] && nd <= limit) {
                if (sc.dist[v] == std::numeric_limits<float>::infinity()) sc.touched.push_back(v);
                sc.dist[v] = nd;
                sc.parent[v] = k;
                pq.push({nd, v});
            }
        }
    }
    if (reached) {
        std::vector<uint32_t> path_edges;  // walk back from t through parent edges
        for (uint32_t v = t; v != s;) {
            uint32_t k = sc.parent[v];
            path_edges.push_back(k);
            v = static_cast<uint32_t>(std::upper_bound(offset_.begin(), offset_.end(), k) - offset_.begin() - 1);
        }
        std::reverse(path_edges.begin(), path_edges.end());
        r.points.push_back(node_pos(s));
        for (uint32_t k : path_edges) {
            if (!shape_off_.empty())
                for (uint32_t i = shape_off_[k]; i < shape_off_[k + 1]; ++i) r.points.push_back({shape_lat_[i], shape_lng_[i]});
            r.points.push_back(node_pos(target_[k]));
        }
        for (std::size_t i = 1; i < r.points.size(); ++i)
            r.meters += geo::haversine_m(r.points[i - 1].lat, r.points[i - 1].lng, r.points[i].lat, r.points[i].lng);
        r.seconds = sc.dist[t] / 10.0 + (off_s + off_t) / kAccessSpeedMps;
        r.found = true;
    }
    for (uint32_t v : sc.touched) sc.dist[v] = std::numeric_limits<float>::infinity();
    sc.touched.clear();
    return r;
}

uint32_t RoadGraph::last_settled() { return t_scratch.settled; }

}  // namespace ul
