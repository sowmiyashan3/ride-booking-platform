#include <gtest/gtest.h>

#include <atomic>
#include <thread>
#include <vector>

#include "core/matching/waiting_index.h"

using namespace ul;

namespace {
WaitingEntry entry(WaitingIndex& w, int64_t created, int64_t trip, double lat, double lng) {
    return {created, trip, lat, lng, w.zone_of(lat, lng)};
}
}  // namespace

TEST(WaitingIndex, OldestFirstWithinRange) {
    WaitingIndex w;
    const double lat = 32.7800, lng = -96.8000;
    w.insert(entry(w, 300, 3, lat + 0.001, lng));  // ~110 m away, newest
    w.insert(entry(w, 100, 1, lat + 0.002, lng));  // ~220 m away, oldest
    w.insert(entry(w, 200, 2, lat, lng + 0.001));
    w.insert(entry(w, 50, 9, lat + 0.2, lng));     // ~22 km away: out of range
    std::vector<WaitingEntry> out;
    w.oldest_near(lat, lng, 3000, 10, out);
    ASSERT_EQ(out.size(), 3u);
    EXPECT_EQ(out[0].trip_id, 1);  // oldest first (fairness), not nearest first
    EXPECT_EQ(out[1].trip_id, 2);
    EXPECT_EQ(out[2].trip_id, 3);
    EXPECT_EQ(w.size(), 4u);
}

TEST(WaitingIndex, LimitAndNeighbourZones) {
    WaitingIndex w;
    const double lat = 32.7800, lng = -96.8000;
    for (int i = 0; i < 20; ++i) w.insert(entry(w, i, i + 1, lat + 0.0005 * i, lng + 0.0005 * i));
    std::vector<WaitingEntry> out;
    w.oldest_near(lat, lng, 5000, 5, out);
    ASSERT_EQ(out.size(), 5u);
    EXPECT_EQ(out[0].trip_id, 1);
    // A trip just across a zone border is still found (we also search the 6 neighbours).
    WaitingIndex w2;
    geo::Cell origin = w2.zone_of(lat, lng);
    std::vector<geo::Cell> ring1;
    geo::ring(origin, 1, ring1);
    double nlat, nlng;
    geo::cell_center(ring1[0], nlat, nlng);
    w2.insert({1, 42, nlat, nlng, ring1[0]});
    w2.oldest_near(lat, lng, 10000, 5, out);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].trip_id, 42);
}

TEST(WaitingIndex, EraseIsAClaim) {
    WaitingIndex w;
    auto e = entry(w, 1, 7, 32.78, -96.80);
    w.insert(e);
    EXPECT_TRUE(w.erase(e.zone, e.created_ms, e.trip_id));
    EXPECT_FALSE(w.erase(e.zone, e.created_ms, e.trip_id));  // second claimer loses
    EXPECT_EQ(w.size(), 0u);
}

// Many freed drivers race to claim the same waiting trips: each trip must be
// claimed by exactly one thread.
TEST(WaitingIndex, ConcurrentClaimsExactlyOnce) {
    WaitingIndex w;
    constexpr int kTrips = 2000, kThreads = 8;
    std::vector<WaitingEntry> all;
    for (int i = 0; i < kTrips; ++i) {
        auto e = entry(w, i, i + 1, 32.78 + (i % 50) * 0.0002, -96.80 + (i / 50) * 0.0002);
        all.push_back(e);
        w.insert(e);
    }
    std::vector<std::atomic<int>> claims(kTrips + 1);
    std::vector<std::thread> ts;
    for (int t = 0; t < kThreads; ++t)
        ts.emplace_back([&] {
            std::vector<WaitingEntry> out;
            for (;;) {
                w.oldest_near(32.785, -96.795, 5000, 8, out);
                if (out.empty()) {
                    if (w.size() == 0) return;
                    continue;
                }
                for (auto& e : out)
                    if (w.erase(e.zone, e.created_ms, e.trip_id)) claims[static_cast<size_t>(e.trip_id)]++;
            }
        });
    for (auto& t : ts) t.join();
    for (int i = 1; i <= kTrips; ++i) ASSERT_EQ(claims[static_cast<size_t>(i)].load(), 1) << "trip " << i;
}
