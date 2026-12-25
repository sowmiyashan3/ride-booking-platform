// bench_core: microbenchmarks for the core data structures (no server needed).
//   ./bench_core [drivers=10000]
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory_resource>
#include <random>
#include <thread>
#include <vector>

#include "core/concurrency/arena.h"
#include "core/concurrency/mpmc_queue.h"
#include "core/geo/geo_index.h"
#include "core/observability/histogram.h"
#include "core/pricing/surge.h"

using namespace ul;
using clk = std::chrono::steady_clock;

static double secs(clk::time_point a) { return std::chrono::duration<double>(clk::now() - a).count(); }

int main(int argc, char** argv) {
    const int drivers = argc > 1 ? std::atoi(argv[1]) : 10000;
    const double lat0 = 32.78, lng0 = -96.80;  // Dallas
    std::mt19937 rng(7);
    std::uniform_real_distribution<double> off(-0.1, 0.1);  // ~20 x 20 km box

    // 1. Queue throughput: 4 producers -> 1 consumer
    {
        BoundedMpmcQueue<uint64_t> q(1 << 16);
        const uint64_t per = 2'000'000;
        auto t0 = clk::now();
        std::vector<std::thread> ps;
        for (int p = 0; p < 4; ++p)
            ps.emplace_back([&] {
                for (uint64_t i = 0; i < per; ++i)
                    while (!q.try_push(i)) {
                    }
            });
        uint64_t got = 0, v;
        while (got < 4 * per)
            if (q.try_pop(v)) ++got;
        for (auto& t : ps) t.join();
        std::printf("[queue]   4 producers -> 1 consumer: %.1f M items/s\n", 4 * per / secs(t0) / 1e6);
    }

    // 2. H3 cell computation
    {
        auto t0 = clk::now();
        uint64_t x = 0;
        const int n = 1'000'000;
        for (int i = 0; i < n; ++i) x ^= geo::cell_of(lat0 + off(rng), lng0 + off(rng), 9);
        std::printf("[h3]      latLngToCell(res 9): %.0f ns/op (%llx)\n", secs(t0) / n * 1e9, (unsigned long long)(x & 0xf));
    }

    // 3. Geo index apply + nearby
    DriverRegistry reg(static_cast<uint32_t>(drivers + 10));
    GeoIndex gi(reg, GeoIndexConfig{});
    {
        auto t0 = clk::now();
        for (int i = 0; i < drivers; ++i) {
            uint32_t idx = *reg.get_or_register(i + 1);
            reg.at(idx).force_state(DriverState::Idle);
            LocationUpdate u;
            u.driver_idx = idx;
            u.seq = 1;
            u.lat = lat0 + off(rng);
            u.lng = lng0 + off(rng);
            u.ts_ms = 1000;
            gi.apply(u);
        }
        std::printf("[geo]     indexed %d drivers: %.0f ns/ping (single thread apply)\n", drivers,
                    secs(t0) / drivers * 1e9);
    }
    {
        Histogram h;
        Arena arena;
        const int n = 20000;
        for (int i = 0; i < n; ++i) {
            std::pmr::vector<Candidate> out(&arena);
            auto t0 = clk::now();
            gi.nearby(lat0 + off(rng) * 0.5, lng0 + off(rng) * 0.5, 15, 16, out);
            h.record(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(clk::now() - t0).count()));
            arena.reset();
        }
        auto s = h.summary();
        std::printf("[geo]     nearby(want=16) over %d drivers: p50=%.1fus p99=%.1fus\n", drivers, s.p50 / 1e3,
                    s.p99 / 1e3);
    }

    // 4. Surge lookup (lock-free, EBR protected)
    {
        EpochManager ebr;
        SurgeEngine eng(SurgeConfig{}, ebr);
        std::unordered_map<geo::Cell, int> supply;
        for (int i = 0; i < 500; ++i) {
            auto z = geo::cell_of(lat0 + off(rng), lng0 + off(rng), 7);
            eng.record_demand(z, 1000);
            supply[z] = 1;
        }
        eng.recompute(supply, 1000);
        geo::Cell z = geo::cell_of(lat0, lng0, 7);
        auto t0 = clk::now();
        const int n = 5'000'000;
        uint64_t acc = 0;
        for (int i = 0; i < n; ++i) acc += eng.lookup(z).mult_x100;
        std::printf("[surge]   lookup: %.0f ns/op (%llu)\n", secs(t0) / n * 1e9, (unsigned long long)(acc % 10));
    }
    return 0;
}
