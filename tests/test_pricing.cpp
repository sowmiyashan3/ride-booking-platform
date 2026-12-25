#include <gtest/gtest.h>

#include <thread>

#include "core/geo/geo.h"
#include "core/pricing/fare.h"
#include "core/pricing/surge.h"

using namespace ul;

TEST(Fare, MinimumFareApplies) {
    FareConfig c;
    auto f = estimate_fare(c, 10.0, 100);  // 10 m ride
    EXPECT_EQ(f.fare_cents, c.min_fare_cents + c.booking_fee_cents);
}

TEST(Fare, IntegerMathIsExact) {
    FareConfig c;
    c.road_factor = 1.0;
    c.avg_speed_mps = 10.0;
    auto f = estimate_fare(c, 10000.0, 100);  // 10 km, 1000 s
    EXPECT_EQ(f.distance_m, 10000);
    EXPECT_EQ(f.duration_s, 1000);
    // 250 + 120*10 + 25*1000/60 (=417) = 1867, +150 fee
    EXPECT_EQ(f.fare_cents, 1867 + 150);
}

TEST(Fare, SurgeMultipliesSubtotalNotFee) {
    FareConfig c;
    c.road_factor = 1.0;
    c.avg_speed_mps = 10.0;
    auto base = estimate_fare(c, 10000.0, 100);
    auto surged = estimate_fare(c, 10000.0, 150);
    EXPECT_EQ(surged.fare_cents - c.booking_fee_cents, div_round((base.fare_cents - c.booking_fee_cents) * 150, 100));
    EXPECT_EQ(estimate_fare(c, 10000.0, 50).surge_x100, 100);  // never below 1.0x
}

TEST(Surge, RawMultiplier) {
    SurgeConfig c;
    EXPECT_EQ(raw_surge_x100(0, 10, c), 100);
    EXPECT_EQ(raw_surge_x100(5, 10, c), 100);   // more supply than demand
    EXPECT_EQ(raw_surge_x100(20, 10, c), 150);  // ratio 2 -> 1.5x
    EXPECT_EQ(raw_surge_x100(1000, 1, c), c.cap_x100);
}

TEST(Surge, RisesSmoothlyAndDecays) {
    EpochManager ebr;
    SurgeConfig c;
    SurgeEngine eng(c, ebr);
    geo::Cell zone = geo::cell_of(32.7767, -96.7970, c.resolution);
    int64_t t = 1'000'000;
    for (int i = 0; i < 40; ++i) eng.record_demand(zone, t);
    std::unordered_map<geo::Cell, int> supply{{zone, 10}};  // ratio 4 -> raw 2.5x

    int prev = 100;
    for (int round = 0; round < 10; ++round) {
        eng.recompute(supply, t + round * 5000);
        int m = eng.lookup(zone).mult_x100;
        EXPECT_GE(m, prev);  // monotonic rise toward target, no overshoot
        EXPECT_LE(m, 250);
        prev = m;
    }
    EXPECT_EQ(prev, 250);
    // window passes, demand disappears -> decays back to 1.0x
    for (int round = 0; round < 30; ++round) eng.recompute(supply, t + 400'000 + round * 5000);
    EXPECT_EQ(eng.lookup(zone).mult_x100, 100);
}

TEST(Surge, VersionIncrementsAndReadersAreSafe) {
    EpochManager ebr;
    SurgeEngine eng(SurgeConfig{}, ebr);
    geo::Cell zone = geo::cell_of(32.7767, -96.7970, 7);
    std::atomic<bool> stop{false};
    std::vector<std::thread> readers;
    for (int i = 0; i < 4; ++i)
        readers.emplace_back([&] {
            uint64_t last = 0;
            while (!stop.load()) {
                auto r = eng.lookup(zone);
                ASSERT_GE(r.version, last);  // versions never go backwards
                last = r.version;
            }
        });
    for (int i = 0; i < 2000; ++i) {
        eng.record_demand(zone, 1000 + i);
        eng.recompute({{zone, 1}}, 1000 + i);
    }
    stop = true;
    for (auto& t : readers) t.join();
    EXPECT_EQ(eng.lookup(zone).version, 2000u);
    ebr.try_reclaim();
    EXPECT_LE(ebr.pending(), 1u);  // old snapshots were actually freed
}
