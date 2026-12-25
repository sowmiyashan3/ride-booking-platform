#include <gtest/gtest.h>

#include <random>

#include "core/cluster/shard_map.h"

using namespace ul;

namespace {
std::vector<geo::Cell> dallas_cells(int res, int n) {
    std::mt19937 rng(1);
    std::uniform_real_distribution<double> la(32.55, 33.05), ln(-97.1, -96.5);  // ~55 x 55 km
    std::vector<geo::Cell> out;
    for (int i = 0; i < n; ++i) out.push_back(geo::cell_of(la(rng), ln(rng), res));
    return out;
}
}  // namespace

TEST(ShardMap, SingleNodeOwnsEverything) {
    ShardMap m(1, 6);
    EXPECT_FALSE(m.clustered());
    EXPECT_EQ(m.owner_of(32.78, -96.8), 0u);
}

TEST(ShardMap, DeterministicAndSameAnswerAtAnyResolution) {
    ShardMap m(3, 6);
    for (geo::Cell c : dallas_cells(9, 500)) {
        uint32_t o = m.owner_of_cell(c);
        EXPECT_EQ(o, m.owner_of_cell(geo::parent_of(c, 7)));  // a zone and its points agree
        EXPECT_EQ(o, ShardMap(3, 6).owner_of_cell(c));        // any server computes the same
        EXPECT_LT(o, 3u);
    }
}

TEST(ShardMap, SpreadsLoadAndMovesFewCellsWhenANodeIsAdded) {
    auto pts = dallas_cells(9, 20000);
    ShardMap three(3, 6), four(4, 6);
    std::vector<int> per(4, 0);
    int moved = 0, moved_not_to_new = 0;
    for (geo::Cell c : pts) {
        uint32_t a = three.owner_of_cell(c), b = four.owner_of_cell(c);
        ++per[b];
        if (a != b) {
            ++moved;
            if (b != 3) ++moved_not_to_new;
        }
    }
    // Rendezvous hashing: a point only ever moves TO the new node, and about 1/4 of them do.
    EXPECT_EQ(moved_not_to_new, 0);
    EXPECT_GT(moved, 20000 / 4 / 3);
    EXPECT_LT(moved, 20000 / 2);
    for (int n = 0; n < 4; ++n) EXPECT_GT(per[static_cast<size_t>(n)], 20000 / 4 / 4) << "node " << n;
}
