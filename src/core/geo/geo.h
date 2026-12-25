// Geospatial helpers: haversine distance and thin wrappers over Uber's H3 library.
//
// H3 divides the Earth into hexagons. Resolution 9 hexes are ~0.1 km^2 (edge ~174 m),
// good for "which drivers are near this pickup". Resolution 7 hexes (~5 km^2) are
// used for surge pricing zones.
#pragma once

#include <h3api.h>

#include <cmath>
#include <cstdint>
#include <vector>

namespace ul::geo {

using Cell = uint64_t;  // H3Index

constexpr double kEarthRadiusM = 6371008.8;

inline double haversine_m(double lat1, double lng1, double lat2, double lng2) {
    constexpr double d2r = M_PI / 180.0;
    double dlat = (lat2 - lat1) * d2r, dlng = (lng2 - lng1) * d2r;
    double a = std::sin(dlat / 2) * std::sin(dlat / 2) +
               std::cos(lat1 * d2r) * std::cos(lat2 * d2r) * std::sin(dlng / 2) * std::sin(dlng / 2);
    return 2 * kEarthRadiusM * std::asin(std::sqrt(a));
}

inline bool valid_coord(double lat, double lng) {
    return std::isfinite(lat) && std::isfinite(lng) && lat >= -90 && lat <= 90 && lng >= -180 && lng <= 180;
}

inline Cell cell_of(double lat, double lng, int res) {
    LatLng ll{degsToRads(lat), degsToRads(lng)};
    H3Index out = 0;
    if (latLngToCell(&ll, res, &out) != E_SUCCESS) return 0;
    return out;
}

inline Cell parent_of(Cell c, int res) {
    H3Index out = 0;
    if (cellToParent(c, res, &out) != E_SUCCESS) return 0;
    return out;
}

// Cells exactly k steps away from origin (k = 0 -> the origin itself).
inline void ring(Cell origin, int k, std::vector<Cell>& out) {
    out.clear();
    if (k == 0) {
        out.push_back(origin);
        return;
    }
    out.resize(static_cast<size_t>(6 * k));
    if (gridRingUnsafe(origin, k, reinterpret_cast<H3Index*>(out.data())) == E_SUCCESS) return;
    // Near a pentagon gridRingUnsafe fails: fall back to disk-with-distances.
    int64_t n = 0;
    maxGridDiskSize(k, &n);
    std::vector<H3Index> cells(static_cast<size_t>(n));
    std::vector<int> dist(static_cast<size_t>(n));
    gridDiskDistances(origin, k, cells.data(), dist.data());
    out.clear();
    for (int64_t i = 0; i < n; ++i)
        if (cells[i] != 0 && dist[i] == k) out.push_back(cells[i]);
}

inline void cell_center(Cell c, double& lat, double& lng) {
    LatLng ll;
    cellToLatLng(c, &ll);
    lat = radsToDegs(ll.lat);
    lng = radsToDegs(ll.lng);
}

}  // namespace ul::geo
