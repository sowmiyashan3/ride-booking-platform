#include "server/app.h"

#include <drogon/HttpAppFramework.h>
#include <trantor/utils/Logger.h>

#include <cstdlib>
#include <stdexcept>

#include "core/observability/metrics.h"
#include "server/auth.h"
#include "server/dispatcher.h"
#include "server/trip_repo.h"

namespace ul {

namespace {
std::unique_ptr<App> g_app;

template <typename T>
void read(const Json::Value& j, const char* key, T& out) {
    if (!j.isMember(key)) return;
    if constexpr (std::is_same_v<T, bool>) out = j[key].asBool();
    else if constexpr (std::is_same_v<T, std::string>) out = j[key].asString();
    else if constexpr (std::is_floating_point_v<T>) out = static_cast<T>(j[key].asDouble());
    else out = static_cast<T>(j[key].asInt64());
}
}  // namespace

ServerConfig ServerConfig::from_json(const Json::Value& j) {
    ServerConfig c;
    read(j, "max_drivers", c.max_drivers);
    read(j, "geo_shards", c.geo.shards);
    read(j, "geo_queue_capacity", c.geo.queue_capacity);
    read(j, "geo_resolution", c.geo.resolution);
    read(j, "max_speed_mps", c.geo.max_speed_mps);
    read(j, "surge_resolution", c.surge.resolution);
    read(j, "surge_window_s", c.surge.window_s);
    read(j, "surge_cap_x100", c.surge.cap_x100);
    read(j, "surge_interval_ms", c.surge_interval_ms);
    read(j, "redis_flush_interval_ms", c.redis_flush_interval_ms);
    read(j, "offer_timeout_ms", c.offer_timeout_ms);
    read(j, "match_timeout_ms", c.match_timeout_ms);
    read(j, "matcher_threads", c.matcher_threads);
    read(j, "sweep_interval_ms", c.sweep_interval_ms);
    read(j, "safety_net_ms", c.safety_net_ms);
    read(j, "max_pickup_m", c.max_pickup_m);
    read(j, "max_ring_k", c.max_ring_k);
    read(j, "candidates_per_round", c.candidates_per_round);
    read(j, "matching_mode", c.matching_mode);
    read(j, "batch_window_ms", c.batch_window_ms);
    read(j, "batch_candidates", c.batch_candidates);
    read(j, "batch_max_component", c.batch_max_component);
    read(j, "road_graph", c.road_graph);
    read(j, "map_center_lat", c.map_center_lat);
    read(j, "map_center_lng", c.map_center_lng);
    read(j, "pickup_cost", c.pickup_cost);
    read(j, "max_pickup_s", c.max_pickup_s);
    if (c.pickup_cost != "eta" && c.pickup_cost != "distance")
        throw std::runtime_error("pickup_cost must be \"eta\" or \"distance\"");
    read(j, "auto_min_waiting", c.auto_min_waiting);
    read(j, "auto_enter_ratio", c.auto_enter_ratio);
    read(j, "auto_exit_ratio", c.auto_exit_ratio);
    if (c.matching_mode != "greedy" && c.matching_mode != "batch" && c.matching_mode != "auto")
        throw std::runtime_error("matching_mode must be \"greedy\", \"batch\" or \"auto\"");
    if (c.auto_exit_ratio >= c.auto_enter_ratio)
        throw std::runtime_error("auto_exit_ratio must be below auto_enter_ratio (hysteresis)");
    read(j, "quote_ttl_s", c.quote_ttl_s);
    read(j, "idempotency_cache", c.idempotency_cache);
    read(j, "map_demo_enabled", c.map_demo_enabled);
    read(j, "auth_enabled", c.auth_enabled);
    read(j, "jwt_secret", c.jwt_secret);
    read(j, "token_ttl_s", c.token_ttl_s);
    read(j, "refresh_token_ttl_s", c.refresh_token_ttl_s);
    read(j, "revocation_sync_ms", c.revocation_sync_ms);
    read(j, "dev_tokens_enabled", c.dev_tokens_enabled);
    if (const char* env = std::getenv("UL_JWT_SECRET"); env && *env) c.jwt_secret = env;
    if (j.isMember("cluster")) {
        const auto& cl = j["cluster"];
        read(cl, "node_id", c.cluster.node_id);
        read(cl, "shard_resolution", c.cluster.shard_resolution);
        for (const auto& u : cl["nodes"]) c.cluster.nodes.push_back(u.asString());
    }
    if (const char* env = std::getenv("UL_NODE_ID"); env && *env) c.cluster.node_id = std::atoi(env);
    read(j, "archiver_enabled", c.archiver_enabled);
    read(j, "trace_dir", c.archiver.dir);
    read(j, "trace_use_io_uring", c.archiver.use_io_uring);
    read(j, "trace_use_odirect", c.archiver.use_odirect);
    read(j, "trace_lz4", c.archiver.lz4);
    read(j, "trace_fsync_interval_ms", c.archiver.fsync_interval_ms);
    if (j.isMember("fare")) {
        const auto& f = j["fare"];
        read(f, "base_cents", c.fare.base_cents);
        read(f, "per_km_cents", c.fare.per_km_cents);
        read(f, "per_min_cents", c.fare.per_min_cents);
        read(f, "min_fare_cents", c.fare.min_fare_cents);
        read(f, "booking_fee_cents", c.fare.booking_fee_cents);
    }
    return c;
}

// ---------------------------------------------------------------------------
void ConnMap::set(int64_t key, const drogon::WebSocketConnectionPtr& c) {
    auto& s = stripe(key);
    std::lock_guard<std::mutex> lk(s.mu);
    s.m[key] = c;
}
bool ConnMap::erase(int64_t key, const drogon::WebSocketConnectionPtr& c) {
    auto& s = stripe(key);
    std::lock_guard<std::mutex> lk(s.mu);
    auto it = s.m.find(key);
    if (it == s.m.end() || it->second != c) return false;
    s.m.erase(it);
    return true;
}
drogon::WebSocketConnectionPtr ConnMap::get(int64_t key) const {
    auto& s = stripe(key);
    std::lock_guard<std::mutex> lk(s.mu);
    auto it = s.m.find(key);
    return it == s.m.end() ? nullptr : it->second;
}
std::size_t ConnMap::size() const {
    std::size_t n = 0;
    for (auto& s : stripes_) {
        std::lock_guard<std::mutex> lk(s.mu);
        n += s.m.size();
    }
    return n;
}

// ---------------------------------------------------------------------------
App::App(const ServerConfig& c)
    : cfg(c),
      drivers(c.max_drivers),
      geo(drivers, c.geo),
      surge(c.surge, ebr),
      idem_cache(c.idempotency_cache, 16),
      repo(std::make_unique<TripRepo>()) {
    cluster.init(cfg.cluster);
    dispatcher = std::make_unique<Dispatcher>(*this);
    if (!cfg.road_graph.empty()) {
        std::string err;
        uint64_t t0 = now_ns();
        if (!roads.load(cfg.road_graph, &err)) throw std::runtime_error("road graph: " + err);
        LOG_INFO << "road graph " << cfg.road_graph << ": " << roads.node_count() << " nodes, " << roads.edge_count()
                 << " edges, loaded in " << (now_ns() - t0) / 1000000 << " ms; pickup cost = " << cfg.pickup_cost;
    } else if (cfg.pickup_cost == "eta") {
        LOG_INFO << "no road_graph configured: matching uses straight-line distance";
    }
    if (cfg.archiver_enabled) archiver = std::make_unique<TraceArchiver>(cfg.archiver);

    // Runs on a geo shard thread after each accepted ping.
    geo.set_applied_hook([this](uint32_t idx, const LocationUpdate& u, bool cell_changed) {
        Driver& d = drivers.at(idx);
        if (archiver) archiver->push({d.id, u.ts_ms, u.lat, u.lng});
        // An idle driver who just entered a new hexagon may now be close to a waiting
        // trip: tell the dispatcher (cheap no-op when nobody is waiting).
        if (cell_changed && d.get_state() == DriverState::Idle && dispatcher->waiting_count() > 0)
            dispatcher->driver_available(idx);
        if (int64_t rider = d.rider_watch.load(std::memory_order_acquire)) {  // live "where is my car" feed
            char buf[160];
            int n = std::snprintf(buf, sizeof buf,
                                  "{\"type\":\"driver_loc\",\"driver_id\":%lld,\"lat\":%.6f,\"lng\":%.6f,\"ts\":%lld}",
                                  static_cast<long long>(d.id), u.lat, u.lng, static_cast<long long>(u.ts_ms));
            cluster.send_to_rider(rider, std::string(buf, static_cast<std::size_t>(n)), true);  // here or on its node
        }
        // Cluster: a FREE driver in another node's area is handed over to that node.
        if (cluster.enabled() && (cell_changed || d.handoff_check.exchange(false, std::memory_order_acq_rel)) &&
            d.get_state() == DriverState::Idle) {
            geo::Cell c = d.cell.load(std::memory_order_acquire);
            uint32_t owner = c ? cluster.map().owner_of_cell(c) : cluster.self();
            if (owner != cluster.self() && d.try_transition(DriverState::Idle, DriverState::Offline)) {
                if (auto conn = driver_conns.get(idx)) {
                    char msg[256];
                    int n = std::snprintf(msg, sizeof msg, "{\"type\":\"handoff\",\"node\":%u,\"url\":\"%s\"}", owner,
                                          cluster.url(owner).c_str());
                    conn->send(msg, static_cast<uint64_t>(n));
                    conn->shutdown(drogon::CloseCode::kNormalClosure, "handoff");
                }
                LocationUpdate rm;  // drop them from this node's map (queued to this same shard)
                rm.driver_idx = idx;
                rm.kind = LocationUpdate::Remove;
                geo.submit(rm);
                metrics().cluster_handoffs.fetch_add(1, std::memory_order_relaxed);
            }
        }
    });

    auto& m = metrics();
    m.gauges.push_back({"geo_queue_depth", "pings waiting in shard queues", [this] { return double(geo.queue_depth()); }});
    m.gauges.push_back({"drivers_registered", "drivers ever seen", [this] { return double(drivers.size()); }});
    m.gauges.push_back({"drivers_idle", "drivers currently IDLE", [this] {
                            uint32_t n = drivers.size(), idle = 0;
                            for (uint32_t i = 0; i < n; ++i) idle += drivers.at(i).get_state() == DriverState::Idle;
                            return double(idle);
                        }});
    m.gauges.push_back({"drivers_on_trip", "drivers currently ON_TRIP", [this] {
                            uint32_t n = drivers.size(), busy = 0;
                            for (uint32_t i = 0; i < n; ++i) busy += drivers.at(i).get_state() == DriverState::OnTrip;
                            return double(busy);
                        }});
    m.gauges.push_back({"trips_pending_match", "trips currently being matched",
                        [this] { return double(dispatcher->pending_count()); }});
    m.gauges.push_back({"trips_waiting", "trips parked in the waiting index (no free driver yet)",
                        [this] { return double(dispatcher->waiting_count()); }});
    m.gauges.push_back({"zones_in_batch", "auto mode: H3 zones currently matched in batches",
                        [this] { return double(dispatcher->zones_in_batch()); }});
    m.gauges.push_back({"matcher_queue_depth", "matching tasks waiting for a worker",
                        [this] { return double(dispatcher->queue_depth()); }});
    m.gauges.push_back({"trace_queue_depth", "points waiting for the archiver",
                        [this] { return archiver ? double(archiver->queue_depth()) : 0.0; }});
    m.gauges.push_back({"idem_cache_entries", "idempotency cache entries", [this] { return double(idem_cache.size()); }});
}

void App::init(const ServerConfig& cfg) { g_app.reset(new App(cfg)); }
App& App::get() { return *g_app; }

void App::mark_driver_offline_if_idle(uint32_t idx) {
    Driver& d = drivers.at(idx);
    if (d.connected.load(std::memory_order_acquire)) return;
    if (d.try_transition(DriverState::Idle, DriverState::Offline)) {
        LocationUpdate u;
        u.driver_idx = idx;
        u.kind = LocationUpdate::Remove;
        geo.submit(u);
    }
}

void App::on_started() {
    geo.start();
    if (archiver) {
        std::string err;
        if (!archiver->start(&err)) {
            LOG_ERROR << "trace archiver failed to start: " << err;
            archiver.reset();
        }
    }
    start_background();
    start_revocation_sync();
    cluster.start();
    dispatcher->start_workers();
    run_recovery();
}

void App::begin_shutdown() {
    // The Redis flush thread uses Drogon's Redis client; it must stop while
    // that client still exists (found by AddressSanitizer: use-after-destroy).
    ready = false;
    stop_background();
    dispatcher->stop_workers();
}

void App::shutdown() {
    LOG_INFO << "shutting down: flushing trace archive and stopping threads";
    stop_background();
    dispatcher->stop_workers();
    geo.stop();
    if (archiver) archiver->stop();
}

void App::start_background() {
    bg_running_ = true;
    surge_thread_ = std::thread([this] { surge_loop(); });
    flush_thread_ = std::thread([this] { flush_loop(); });
}

void App::stop_background() {
    bg_running_ = false;
    if (surge_thread_.joinable()) surge_thread_.join();
    if (flush_thread_.joinable()) flush_thread_.join();
}

}  // namespace ul
