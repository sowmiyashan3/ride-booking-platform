// The server's shared state: one App object, created at startup, that every
// handler, WebSocket controller and background thread talks to.
#pragma once

#include <drogon/WebSocketConnection.h>
#include <json/json.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

#include "core/auth/revocation.h"
#include "core/concurrency/ebr.h"
#include "core/concurrency/sharded_lru.h"
#include "core/geo/driver_registry.h"
#include "core/geo/geo_index.h"
#include "core/geo/road_graph.h"
#include "core/pricing/fare.h"
#include "core/pricing/surge.h"
#include "core/storage/trace_archiver.h"
#include "server/cluster.h"

namespace ul {

class TripRepo;
class Dispatcher;

struct ServerConfig {
    uint32_t max_drivers = 200000;
    GeoIndexConfig geo;
    SurgeConfig surge;
    FareConfig fare;
    ArchiverConfig archiver;
    bool archiver_enabled = true;

    int surge_interval_ms = 5000;
    int redis_flush_interval_ms = 1000;
    int offer_timeout_ms = 15000;
    int match_timeout_ms = 60000;
    int matcher_threads = 4;        // worker threads that run matching in parallel
    int sweep_interval_ms = 1000;   // how often expiry / safety net bookkeeping runs
    int safety_net_ms = 10000;      // re-search a long-waiting trip this often (catches idle drivers drifting into range)
    double max_pickup_m = 5000;     // max driver->pickup distance, used by BOTH matching directions
    int max_ring_k = 15;            // res-9 rings: ~2.6 km radius
    int candidates_per_round = 16;
    // "greedy": match each trip the moment it arrives (event-driven, lowest latency).
    // "auto":   EXPERIMENTAL (rarely triggers, see DESIGN §7.9): each H3 zone picks greedy or batch every batch_window_ms, by how many
    //           trips wait per free driver (batch where drivers are scarce).
    // "batch":  collect trips for batch_window_ms, then solve one optimal assignment
    //           (Hungarian) that minimises TOTAL pickup distance. Trades ~window/2 of
    //           extra wait for shorter pickups when drivers are scarce.
    std::string matching_mode = "greedy";
    int batch_window_ms = 2000;
    int batch_candidates = 16;         // nearest free drivers considered per trip
    int batch_max_component = 400;     // larger connected groups fall back to greedy
    bool batch_mode() const { return matching_mode == "batch"; }
    bool auto_mode() const { return matching_mode == "auto"; }  // per-zone greedy/batch (core/matching/zone_modes.h)
    int auto_min_waiting = 3;
    double auto_enter_ratio = 0.2, auto_exit_ratio = 0.05;  // measured: busy zones' pressure p50 0.10, p90 0.51
    // Road network (built by tools/build_road_graph). With pickup_cost "eta", drivers
    // are ranked by driving time on it instead of straight-line distance.
    std::string road_graph;           // path to roads.bin; empty = no road network
    double map_center_lat = 32.7800, map_center_lng = -96.8000;  // web apps' start view without a road graph
    std::string pickup_cost = "eta";  // "eta" (needs road_graph) or "distance"
    double max_pickup_s = 900;        // never offer a pickup longer than 15 min of driving
    int quote_ttl_s = 120;
    std::size_t idempotency_cache = 100000;
    // Authentication (JWT, HS256). The secret can be overridden with the
    // UL_JWT_SECRET environment variable so it never has to sit in a config file.
    bool auth_enabled = true;
    std::string jwt_secret = "change-me-dev-secret-0123456789abcdef";
    int64_t token_ttl_s = 900;              // access tokens are short-lived: 15 minutes
    int64_t refresh_token_ttl_s = 2592000;  // refresh tokens: 30 days, rotated on every use
    int revocation_sync_ms = 1000;          // how often to pull the shared revocation list from Redis
    bool dev_tokens_enabled = true;  // POST /v1/auth/dev-token (stand-in for a login service)
    ClusterConfig cluster;           // several nodes, each owning part of the city (server/cluster.h)
    bool map_demo_enabled = true;   // GET /v1/map/snapshot (exposes all driver positions: demo only)

    static ServerConfig from_json(const Json::Value& j);
};

// Thread-safe map: key -> live WebSocket connection (striped locks).
class ConnMap {
public:
    void set(int64_t key, const drogon::WebSocketConnectionPtr& c);
    // Removes only if the stored connection is `c` (a reconnect may have replaced it).
    bool erase(int64_t key, const drogon::WebSocketConnectionPtr& c);
    drogon::WebSocketConnectionPtr get(int64_t key) const;
    std::size_t size() const;
    // Calls fn(key, conn) for every connection (stripe by stripe; fn must not call back into this map).
    template <typename Fn>
    void for_each(Fn&& fn) const {
        for (auto& s : stripes_) {
            std::lock_guard<std::mutex> lk(s.mu);
            for (auto& [k, c] : s.m) fn(k, c);
        }
    }

private:
    static constexpr int kStripes = 32;
    struct Stripe {
        mutable std::mutex mu;
        std::unordered_map<int64_t, drogon::WebSocketConnectionPtr> m;
    };
    Stripe& stripe(int64_t k) const { return stripes_[static_cast<uint64_t>(k) * 0x9E3779B97F4A7C15ull >> 59]; }
    mutable Stripe stripes_[kStripes];
};

class App {
public:
    static void init(const ServerConfig& cfg);
    static App& get();

    void on_started();       // called by Drogon once the event loops run
    void begin_shutdown();   // on SIGINT/SIGTERM, BEFORE Drogon tears down DB/Redis clients
    void shutdown();         // after Drogon's loops stopped: flush the trace archive

    ServerConfig cfg;
    DriverRegistry drivers;
    GeoIndex geo;
    RoadGraph roads;  // empty unless cfg.road_graph is set
    EpochManager ebr;
    SurgeEngine surge;
    std::unique_ptr<TraceArchiver> archiver;
    ConnMap driver_conns;  // key: driver index
    ConnMap rider_conns;   // key: rider id
    ShardedLru<std::string, std::string> idem_cache;  // "rider:key" -> response body
    std::unique_ptr<TripRepo> repo;
    std::unique_ptr<Dispatcher> dispatcher;
    std::atomic<bool> ready{false};
    auth::RevocationList revocations;  // revoked tokens / users (synced from Redis)
    Cluster cluster;                   // single node unless cfg.cluster.nodes has 2+ entries

    void mark_driver_offline_if_idle(uint32_t idx);

private:
    explicit App(const ServerConfig& c);
    void start_background();
    void stop_background();
    void surge_loop();
    void flush_loop();

    std::atomic<bool> bg_running_{false};
    std::thread surge_thread_, flush_thread_;
};

void register_http_routes();
void run_recovery();  // async; sets App::ready when done

}  // namespace ul
