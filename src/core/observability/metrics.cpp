#include "core/observability/metrics.h"

#include <sstream>

namespace ul {

Metrics& metrics() {
    static Metrics m;
    return m;
}

namespace {

struct Emitter {
    std::ostringstream& o;
    void counter(const char* name, const char* help, uint64_t v) {
        o << "# HELP ul_" << name << ' ' << help << "\n# TYPE ul_" << name << " counter\nul_" << name << ' ' << v
          << '\n';
    }
    void gauge(const std::string& name, const std::string& help, double v) {
        o << "# HELP ul_" << name << ' ' << help << "\n# TYPE ul_" << name << " gauge\nul_" << name << ' ' << v
          << '\n';
    }
    void hist(const char* name, const char* help, const Histogram& h) {
        auto s = h.summary();
        o << "# HELP ul_" << name << ' ' << help << "\n# TYPE ul_" << name << " summary\n";
        o << "ul_" << name << "{quantile=\"0.5\"} " << s.p50 << '\n';
        o << "ul_" << name << "{quantile=\"0.9\"} " << s.p90 << '\n';
        o << "ul_" << name << "{quantile=\"0.99\"} " << s.p99 << '\n';
        o << "ul_" << name << "{quantile=\"0.999\"} " << s.p999 << '\n';
        o << "ul_" << name << "_count " << s.count << '\n';
        o << "ul_" << name << "_max " << s.max << '\n';
    }
};

#define UL_COUNTERS(X)                                                                         \
    X(pings_received, "location pings received")                                               \
    X(pings_applied, "location pings applied to the geo index")                                \
    X(pings_stale, "pings dropped because their sequence number was old")                      \
    X(pings_spoof_rejected, "pings rejected by the speed check")                               \
    X(pings_backpressure, "pings dropped because a shard queue was full")                      \
    X(pings_malformed, "malformed ping frames")                                                \
    X(quotes_created, "fare quotes created")                                                   \
    X(quotes_rejected, "quotes rejected (outside service area)")                               \
    X(trips_created, "trips created")                                                          \
    X(trips_idempotent_replays, "duplicate trip requests answered from the idempotency path")  \
    X(trips_matched, "trips matched with a driver")                                            \
    X(trips_completed, "trips completed")                                                      \
    X(trips_cancelled, "trips cancelled")                                                      \
    X(trips_expired, "trips that found no driver in time")                                     \
    X(offers_sent, "offers sent to drivers")                                                   \
    X(offers_declined, "offers declined by drivers")                                           \
    X(offers_timed_out, "offers that timed out")                                               \
    X(match_no_driver_rounds, "matching rounds that found no idle driver")                     \
    X(reservation_conflicts, "driver reservations lost to a concurrent matcher")               \
    X(state_conflicts, "optimistic trip transitions that lost a race")                         \
    X(double_assign_violations, "INVARIANT: driver given two trips at once (must be 0)")       \
    X(trip_side_matches, "offers made by a new/retried trip finding a free driver")           \
    X(driver_side_matches, "offers made by a freed driver finding a waiting trip")            \
    X(wakeup_guard_matches, "offers found by the lost-wake-up re-check")                      \
    X(driver_available_events, "driver-became-available events processed")                   \
    X(waiting_lookups, "waiting-index lookups by freed drivers")                              \
    X(safety_net_retries, "safety-net re-searches of long-waiting trips")                     \
    X(safety_net_matches, "offers found only by the safety net (should be ~0)")               \
    X(matcher_queue_full, "matching tasks run inline because the queue was full")             \
    X(match_research_rounds, "re-searches after losing every candidate to other trips")       \
    X(batch_runs, "batch-matching rounds that had trips to assign")                          \
    X(batch_offers, "offers made by the batch solver")                                        \
    X(cluster_redirects, "requests redirected (307) to the node owning the area")           \
    X(cluster_handoffs, "free drivers handed over to the node owning their new area")        \
    X(cluster_pushes_relayed, "rider pushes relayed to another node via Redis pub/sub")      \
    X(cluster_pushes_delivered, "rider pushes from another node delivered to a local socket") \
    X(zone_switches_to_batch, "auto mode: zones that switched to batch (drivers scarce)")     \
    X(zone_switches_to_greedy, "auto mode: zones that switched back to greedy")              \
    X(batch_greedy_fallbacks, "batch components too big for the exact solver (used greedy)")  \
    X(auth_revoked, "requests or WebSocket handshakes with a revoked token")                \
    X(tokens_refreshed, "refresh-token rotations")                                          \
    X(refresh_reuse_detected, "used refresh token presented again: its session was revoked") \
    X(revocations, "tokens or users revoked on this node")                                  \
    X(revocation_syncs, "revocation list reloaded from Redis")                              \
    X(ws_closed_revoked, "live WebSockets closed because their token was revoked or expired") \
    X(auth_failures, "requests or WebSocket connections rejected for a missing/invalid token") \
    X(surge_recomputes, "surge table recomputations")                                          \
    X(trace_points, "GPS points handed to the trace archiver")                                 \
    X(trace_dropped, "GPS points dropped because the archiver queue was full")                 \
    X(trace_blocks_written, "trace blocks written to disk")                                    \
    X(trace_bytes_raw, "uncompressed size of archived points")                                 \
    X(trace_bytes_stored, "bytes written to trace segment files")                              \
    X(trace_fsyncs, "fdatasync calls on trace segments")                                       \
    X(redis_pos_flushed, "driver positions flushed to Redis")                                  \
    X(redis_flush_rounds, "Redis group-commit rounds")

#define UL_HISTS(X)                                                                     \
    X(ping_ingest_us, "ping receive -> applied to geo index (microseconds)")            \
    X(match_dispatch_us, "trip created -> first offer sent (microseconds)")             \
    X(time_to_match_us, "trip created -> driver accepted and MATCHED (microseconds)")   \
    X(matched_pickup_m, "driver -> pickup distance of matched trips (meters)")          \
    X(matched_pickup_eta_s, "road travel time of matched pickups (seconds)")            \
    X(eta_query_us, "one road-network ETA search for a trip's candidates (us)")         \
    X(route_query_us, "GET /v1/route: one road route with its shape (us)")             \
    X(eta_nodes_settled, "road nodes settled per ETA search")                           \
    X(batch_size, "trips considered per batch-matching round")                          \
    X(zone_pressure_x100, "auto mode: per busy zone and window, demand / free drivers nearby (x100)") \
    X(batch_solve_us, "batch matching: build + solve time (microseconds)")              \
    X(nearby_query_us, "geo index nearby query (microseconds)")                         \
    X(db_transition_us, "trip state transition round trip to Postgres (microseconds)")  \
    X(http_quote_us, "POST /v1/quotes handler latency (microseconds)")                  \
    X(http_trip_create_us, "POST /v1/trips handler latency (microseconds)")             \
    X(surge_recompute_us, "surge table recompute time (microseconds)")                  \
    X(trace_block_write_us, "trace block write latency (microseconds)")                 \
    X(redis_flush_batch, "driver positions per Redis group commit")

}  // namespace

std::string Metrics::render_prometheus() const {
    std::ostringstream o;
    Emitter e{o};
#define EMIT_C(n, h) e.counter(#n, h, n.load(std::memory_order_relaxed));
#define EMIT_H(n, h) e.hist(#n, h, n);
    UL_COUNTERS(EMIT_C)
    UL_HISTS(EMIT_H)
    e.gauge("ws_drivers", "connected driver WebSockets", static_cast<double>(ws_drivers.load()));
    e.gauge("ws_riders", "connected rider WebSockets", static_cast<double>(ws_riders.load()));
    e.gauge("recovery_ms", "startup recovery time in ms", static_cast<double>(recovery_ms.load()));
    for (auto& g : gauges) e.gauge(g.name, g.help, g.fn());
    return o.str();
}

void Metrics::reset_histograms() {
#define RESET_H(n, h) n.reset();
    UL_HISTS(RESET_H)
}

std::string Metrics::render_json() const {
    std::ostringstream o;
    o << "{\n  \"counters\": {";
    bool first = true;
#define JSON_C(n, h)                                                           \
    o << (first ? "" : ",") << "\n    \"" #n "\": " << n.load(std::memory_order_relaxed); \
    first = false;
    UL_COUNTERS(JSON_C)
    o << "\n  },\n  \"latency\": {";
    first = true;
#define JSON_H(n, h)                                                                                        \
    {                                                                                                       \
        auto s = n.summary();                                                                               \
        o << (first ? "" : ",") << "\n    \"" #n "\": {\"count\": " << s.count << ", \"mean\": " << s.mean \
          << ", \"p50\": " << s.p50 << ", \"p90\": " << s.p90 << ", \"p99\": " << s.p99                    \
          << ", \"p999\": " << s.p999 << ", \"max\": " << s.max << "}";                                   \
        first = false;                                                                                      \
    }
    UL_HISTS(JSON_H)
    o << "\n  },\n  \"gauges\": {\n    \"ws_drivers\": " << ws_drivers.load() << ",\n    \"ws_riders\": "
      << ws_riders.load() << ",\n    \"recovery_ms\": " << recovery_ms.load()
      << ",\n    \"recovered_active_trips\": " << recovered_active_trips.load()
      << ",\n    \"recovered_requested_trips\": " << recovered_requested_trips.load()
      << ",\n    \"recovered_positions\": " << recovered_positions.load();
    for (auto& g : gauges) o << ",\n    \"" << g.name << "\": " << g.fn();
    o << "\n  }\n}\n";
    return o.str();
}

}  // namespace ul
