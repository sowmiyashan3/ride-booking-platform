// Background threads (pillar 2: dedicated threads for non-request work).
//
//  surge thread: every surge_interval_ms, count idle drivers per res-7 zone and
//                publish a new surge snapshot.
//  flush thread: every redis_flush_interval_ms, write the latest position of every
//                driver that moved to Redis, in one pipelined batch ("group commit").
//                Positions in Redis let a restarted server warm up instantly.
#include <drogon/HttpAppFramework.h>
#include <drogon/nosql/RedisClient.h>
#include <trantor/utils/Logger.h>

#include <chrono>

#include "core/observability/metrics.h"
#include "core/concurrency/thread_name.h"
#include "server/app.h"

namespace ul {

namespace {
// Sleep in small steps so shutdown is quick.
template <typename Pred>
void sleep_while(int ms, Pred running) {
    auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (running() && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
}
}  // namespace

void App::surge_loop() {
    set_thread_name("ul-surge");
    while (bg_running_) {
        sleep_while(cfg.surge_interval_ms, [this] { return bg_running_.load(); });
        if (!bg_running_) break;
        std::unordered_map<geo::Cell, int> supply;
        uint32_t n = drivers.size();
        for (uint32_t i = 0; i < n; ++i) {
            const Driver& d = drivers.at(i);
            if (d.get_state() != DriverState::Idle) continue;
            geo::Cell c = d.cell.load(std::memory_order_acquire);
            if (c) ++supply[geo::parent_of(c, cfg.surge.resolution)];
        }
        surge.recompute(supply, wall_ms());
    }
}

void App::flush_loop() {
    set_thread_name("ul-flush");
    while (bg_running_) {
        sleep_while(cfg.redis_flush_interval_ms, [this] { return bg_running_.load(); });
        drogon::nosql::RedisClientPtr redis;
        try {
            redis = drogon::app().getRedisClient("default");
        } catch (...) {
        }
        if (!redis) continue;
        uint32_t n = drivers.size();
        uint64_t batch = 0;
        for (uint32_t i = 0; i < n; ++i) {
            Driver& d = drivers.at(i);
            if (!d.dirty.exchange(false, std::memory_order_acq_rel)) continue;
            Position p = d.read_position();
            char val[96];
            std::snprintf(val, sizeof val, "%.6f,%.6f,%lld", p.lat, p.lng, static_cast<long long>(p.ts_ms));
            // hiredis pipelines these on the connection: one network flush for the batch
            redis->execCommandAsync([](const drogon::nosql::RedisResult&) {},
                                    [](const std::exception& e) { LOG_WARN << "redis flush: " << e.what(); },
                                    "HSET ul:driver_pos %lld %s", static_cast<long long>(d.id), val);
            ++batch;
        }
        if (batch) {
            metrics().redis_pos_flushed.fetch_add(batch, std::memory_order_relaxed);
            metrics().redis_flush_rounds.fetch_add(1, std::memory_order_relaxed);
            metrics().redis_flush_batch.record(batch);
        }
    }
}

}  // namespace ul
