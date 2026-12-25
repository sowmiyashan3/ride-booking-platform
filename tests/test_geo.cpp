#include <gtest/gtest.h>

#include <memory_resource>
#include <random>
#include <thread>

#include "core/concurrency/arena.h"
#include "core/geo/geo.h"
#include "core/geo/geo_index.h"
#include "core/observability/metrics.h"

using namespace ul;

TEST(Geo, Haversine) {
    // UT Dallas -> DFW airport, ~ 24.6 km straight line
    double d = geo::haversine_m(32.9857, -96.7502, 32.8998, -97.0403);
    EXPECT_NEAR(d, 28500, 1500);
    EXPECT_NEAR(geo::haversine_m(0, 0, 0, 1), 111195, 10);
}

TEST(Geo, RingSizes) {
    geo::Cell c = geo::cell_of(32.78, -96.80, 9);
    ASSERT_NE(c, 0u);
    std::vector<geo::Cell> r;
    geo::ring(c, 0, r);
    EXPECT_EQ(r.size(), 1u);
    geo::ring(c, 1, r);
    EXPECT_EQ(r.size(), 6u);
    geo::ring(c, 3, r);
    EXPECT_EQ(r.size(), 18u);
}

static LocationUpdate ping(uint32_t idx, uint64_t seq, double lat, double lng, int64_t ts) {
    LocationUpdate u;
    u.driver_idx = idx;
    u.kind = LocationUpdate::Ping;
    u.seq = seq;
    u.lat = lat;
    u.lng = lng;
    u.ts_ms = ts;
    return u;
}

TEST(GeoIndex, NearbyReturnsClosestIdleDriversSorted) {
    DriverRegistry reg(100);
    GeoIndex gi(reg, GeoIndexConfig{});
    const double plat = 32.7767, plng = -96.7970;
    // 10 drivers on a line going east, 100 m apart
    for (int i = 0; i < 10; ++i) {
        uint32_t idx = *reg.get_or_register(100 + i);
        reg.at(idx).force_state(DriverState::Idle);
        gi.apply(ping(idx, 1, plat, plng + 0.00107 * (i + 1), 1000));
    }
    Arena arena;
    std::pmr::vector<Candidate> out(&arena);
    gi.nearby(plat, plng, 10, 3, out);
    ASSERT_EQ(out.size(), 3u);
    EXPECT_EQ(reg.at(out[0].driver_idx).id, 100);
    EXPECT_EQ(reg.at(out[1].driver_idx).id, 101);
    EXPECT_EQ(reg.at(out[2].driver_idx).id, 102);
    EXPECT_LT(out[0].dist_m, out[1].dist_m);

    reg.at(out[0].driver_idx).force_state(DriverState::OnTrip);  // busy drivers are skipped
    gi.nearby(plat, plng, 10, 1, out);
    EXPECT_EQ(reg.at(out[0].driver_idx).id, 101);
}

TEST(GeoIndex, StaleAndSpoofedPingsAreDropped) {
    DriverRegistry reg(10);
    GeoIndex gi(reg, GeoIndexConfig{});
    uint32_t idx = *reg.get_or_register(1);
    auto& m = metrics();
    uint64_t stale0 = m.pings_stale.load(), spoof0 = m.pings_spoof_rejected.load();

    gi.apply(ping(idx, 5, 32.78, -96.80, 10'000));
    gi.apply(ping(idx, 4, 32.79, -96.80, 11'000));  // older seq
    EXPECT_EQ(m.pings_stale.load(), stale0 + 1);
    EXPECT_DOUBLE_EQ(reg.at(idx).read_position().lat, 32.78);

    gi.apply(ping(idx, 6, 33.78, -96.80, 11'000));  // 111 km in 1 s
    EXPECT_EQ(m.pings_spoof_rejected.load(), spoof0 + 1);
    EXPECT_DOUBLE_EQ(reg.at(idx).read_position().lat, 32.78);

    gi.apply(ping(idx, 7, 32.7801, -96.80, 12'000));  // 11 m in 2 s: fine
    EXPECT_DOUBLE_EQ(reg.at(idx).read_position().lat, 32.7801);
}

TEST(GeoIndex, MovingDriverChangesCellAndRemove) {
    DriverRegistry reg(10);
    GeoIndex gi(reg, GeoIndexConfig{});
    uint32_t idx = *reg.get_or_register(7);
    reg.at(idx).force_state(DriverState::Idle);
    gi.apply(ping(idx, 1, 32.78, -96.80, 1000));
    geo::Cell c1 = reg.at(idx).cell.load();
    gi.apply(ping(idx, 2, 32.79, -96.80, 200'000));  // 1.1 km north, long after
    geo::Cell c2 = reg.at(idx).cell.load();
    EXPECT_NE(c1, c2);
    EXPECT_EQ(gi.indexed_drivers(), 1u);

    LocationUpdate rm;
    rm.driver_idx = idx;
    rm.kind = LocationUpdate::Remove;
    gi.apply(rm);
    EXPECT_EQ(gi.indexed_drivers(), 0u);
}

// Threads: 4 shard threads ingest pings from 4 producer threads while readers query.
TEST(GeoIndex, ConcurrentIngestAndQuery) {
    DriverRegistry reg(5000);
    GeoIndexConfig cfg;
    cfg.shards = 4;
    GeoIndex gi(reg, cfg);
    gi.start();
    for (int i = 0; i < 2000; ++i) reg.at(*reg.get_or_register(i)).force_state(DriverState::Idle);
    std::atomic<bool> stop{false};
    std::thread reader([&] {
        Arena arena;
        while (!stop.load()) {
            std::pmr::vector<Candidate> out(&arena);
            gi.nearby(32.78, -96.80, 5, 10, out);
            for (size_t i = 1; i < out.size(); ++i) ASSERT_LE(out[i - 1].dist_m, out[i].dist_m);
            arena.reset();
        }
    });
    std::vector<std::thread> producers;
    for (int p = 0; p < 4; ++p)
        producers.emplace_back([&, p] {
            std::mt19937 rng(p);
            std::uniform_real_distribution<double> jitter(-0.02, 0.02);
            for (uint64_t seq = 1; seq <= 20; ++seq)
                for (int i = p; i < 2000; i += 4) {
                    LocationUpdate u = ping(static_cast<uint32_t>(i), seq, 32.78 + jitter(rng) * 0.01,
                                            -96.80 + jitter(rng) * 0.01, static_cast<int64_t>(seq) * 1000);
                    u.recv_ns = now_ns();
                    while (!gi.submit(u)) std::this_thread::yield();
                }
        });
    for (auto& t : producers) t.join();
    while (gi.queue_depth() > 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    stop = true;
    reader.join();
    gi.stop();
    EXPECT_EQ(gi.indexed_drivers(), 2000u);
}
