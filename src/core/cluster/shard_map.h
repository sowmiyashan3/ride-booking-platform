// which server owns each H3 cell, rendezvous hashing so adding a node only moves ~1/N of the cells
#pragma once

#include <cstdint>
#include <vector>

#include "core/geo/geo.h"

namespace ul {

class ShardMap {
public:
    ShardMap() = default;
    ShardMap(uint32_t nodes, int resolution) : nodes_(nodes), res_(resolution) {}

    uint32_t nodes() const { return nodes_; }
    int resolution() const { return res_; }
    bool clustered() const { return nodes_ > 1; }

    uint32_t owner_of_cell(geo::Cell any_res_cell) const {
        if (nodes_ <= 1) return 0;
        geo::Cell shard = geo::parent_of(any_res_cell, res_);
        uint32_t best = 0;
        uint64_t best_score = 0;
        for (uint32_t n = 0; n < nodes_; ++n) {
            uint64_t s = mix(shard ^ (0x9E3779B97F4A7C15ull * (n + 1)));
            if (n == 0 || s > best_score) best_score = s, best = n;
        }
        return best;
    }
    uint32_t owner_of(double lat, double lng) const {
        return nodes_ <= 1 ? 0 : owner_of_cell(geo::cell_of(lat, lng, res_));
    }

private:
    static uint64_t mix(uint64_t x) {  // splitmix64 finaliser: good avalanche, cheap
        x += 0x9E3779B97F4A7C15ull;
        x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
        x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
        return x ^ (x >> 31);
    }
    uint32_t nodes_ = 1;
    int res_ = 6;
};

}  // namespace ul
