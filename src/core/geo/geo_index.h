// Sharded, in-memory geospatial index of drivers (the hot path).
//
// Data flow for one location ping:
//   IO thread --try_push--> shard queue (lock-free) --> shard thread (single writer)
//            --> validate (seq, speed) --> update cell map + driver position --> hooks
//
// Design choices:
//   * Drivers are assigned to shards by index, so every ping of one driver is
//     handled by the same thread, in order. That thread is the only writer of the
//     driver's position -> no lock on the write path except the brief shard lock
//     when the driver changes hexagon.
//   * Readers (matching) take a shared lock per shard, per cell lookup.
//   * Shard queues are bounded: if a shard falls behind we drop pings instead of
//     growing memory forever (a newer ping arrives within a second anyway).
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <memory_resource>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "core/concurrency/mpmc_queue.h"
#include "core/geo/driver_registry.h"
#include "core/geo/geo.h"

namespace ul {

struct LocationUpdate {
    enum Kind : uint8_t { Ping = 0, Remove = 1, SessionStart = 2, Restore = 3 };
    uint32_t driver_idx = 0;
    Kind kind = Ping;
    uint64_t seq = 0;
    double lat = 0, lng = 0;
    int64_t ts_ms = 0;     // client timestamp
    uint64_t recv_ns = 0;  // server receive time (for latency)
};

struct Candidate {
    uint32_t driver_idx;
    double dist_m;
};

struct GeoIndexConfig {
    int shards = 4;
    std::size_t queue_capacity = 1 << 16;
    int resolution = 9;
    double max_speed_mps = 70.0;  // ~250 km/h: anything faster is a spoofed/garbage GPS
};

class GeoIndex {
public:
    // Called on the shard thread after a ping was applied.
    // cell_changed: the driver moved into a different hexagon with this ping.
    using AppliedHook = std::function<void(uint32_t driver_idx, const LocationUpdate&, bool cell_changed)>;

    GeoIndex(DriverRegistry& reg, GeoIndexConfig cfg);
    ~GeoIndex();

    void set_applied_hook(AppliedHook h) { hook_ = std::move(h); }

    void start();
    void stop();

    // Any thread. False = shard queue full (ping dropped, counted).
    bool submit(const LocationUpdate& u);

    // Synchronous apply on the caller thread; for tests and recovery before start().
    void apply(const LocationUpdate& u);

    // Idle drivers near (lat,lng), nearest first. Searches hex rings outward until
    // `want` candidates are found (plus one extra ring, for accuracy) or max_k is hit.
    void nearby(double lat, double lng, int max_k, std::size_t want, std::pmr::vector<Candidate>& out) const;

    std::size_t queue_depth() const;
    std::size_t indexed_drivers() const;
    const GeoIndexConfig& config() const { return cfg_; }

private:
    struct Shard {
        explicit Shard(std::size_t cap) : q(cap) {}
        BoundedMpmcQueue<LocationUpdate> q;
        mutable std::shared_mutex mu;
        std::unordered_map<geo::Cell, std::vector<uint32_t>> cells;
        std::thread th;
        // Sleep/wake (see run()): the shard thread sleeps on `signal` (a futex) when
        // idle; producers only pay for a wake-up when `sleeping` is set.
        alignas(64) std::atomic<bool> sleeping{false};
        std::atomic<uint32_t> signal{0};
    };

    int shard_of(uint32_t idx) const { return static_cast<int>(idx % static_cast<uint32_t>(cfg_.shards)); }
    void run(int shard_id);
    void move_cell(Shard& s, uint32_t idx, geo::Cell from, geo::Cell to);

    DriverRegistry& reg_;
    GeoIndexConfig cfg_;
    std::vector<std::unique_ptr<Shard>> shards_;
    AppliedHook hook_;
    std::atomic<bool> running_{false};
};

}  // namespace ul
