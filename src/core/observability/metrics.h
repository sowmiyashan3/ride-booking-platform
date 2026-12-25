// Process-wide metrics: counters, gauges and latency histograms.
// Exposed as Prometheus text on GET /metrics and as JSON on GET /v1/stats.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "core/observability/histogram.h"

namespace ul {

using Counter = std::atomic<uint64_t>;

struct Metrics {
    // --- location ingest (pillars 2, 3, 9) ---
    Counter pings_received{0};
    Counter pings_applied{0};
    Counter pings_stale{0};           // out-of-order seq -> dropped (pillar 7)
    Counter pings_spoof_rejected{0};  // impossible speed -> dropped (security)
    Counter pings_backpressure{0};    // shard queue full -> dropped (resilience)
    Counter pings_malformed{0};
    Histogram ping_ingest_us;         // WebSocket frame received -> applied to geo index

    // --- trips & matching ---
    Counter quotes_created{0};
    Counter quotes_rejected{0};       // outside service area
    Counter trips_created{0};
    Counter trips_idempotent_replays{0};
    Counter trips_matched{0};
    Counter trips_completed{0};
    Counter trips_cancelled{0};
    Counter trips_expired{0};
    Counter offers_sent{0};
    Counter offers_declined{0};
    Counter offers_timed_out{0};
    Counter match_no_driver_rounds{0};
    Counter reservation_conflicts{0};      // CAS lost to another matcher (expected under load)
    Counter state_conflicts{0};            // optimistic DB transition lost (expected, handled)
    Counter double_assign_violations{0};   // MUST stay 0: invariant check
    Counter trip_side_matches{0};          // (A) new trip found a free driver
    Counter driver_side_matches{0};        // (B) freed driver found a waiting trip
    Counter wakeup_guard_matches{0};       // matched by the lost-wake-up re-check
    Counter driver_available_events{0};
    Counter waiting_lookups{0};            // waiting-index lookups by freed drivers
    Counter safety_net_retries{0};
    Counter safety_net_matches{0};         // should stay ~0: proves no wake-up was lost
    Counter matcher_queue_full{0};
    Counter match_research_rounds{0};
    Counter batch_runs{0};                 // batch-matching rounds that had trips to assign
    Counter batch_offers{0};               // offers made by the batch solver
    Counter batch_greedy_fallbacks{0};     // components too big for the exact solver
    Counter cluster_redirects{0};          // requests answered 307 -> the node that owns the area
    Counter cluster_handoffs{0};           // free drivers handed to the node owning their new area
    Counter cluster_pushes_relayed{0};     // rider pushes sent to another node via Redis pub/sub
    Counter cluster_pushes_delivered{0};   // pushes received from another node and delivered here
    Counter zone_switches_to_batch{0};     // auto mode: a zone started batching (drivers scarce)
    Counter zone_switches_to_greedy{0};    // auto mode: a zone went back to greedy
    Counter auth_failures{0};
    Counter auth_revoked{0};               // requests/handshakes with a revoked token
    Counter tokens_refreshed{0};           // refresh-token rotations
    Counter refresh_reuse_detected{0};     // a used refresh token came back: session family revoked
    Counter revocations{0};                // tokens or users revoked (on this node)
    Counter revocation_syncs{0};           // revocation list reloaded from Redis
    Counter ws_closed_revoked{0};          // live WebSockets closed: token revoked or expired              // requests/connections with a missing or invalid token      // searched again after losing every candidate to other trips
    Histogram match_dispatch_us;      // trip created -> first offer sent to a driver
    Histogram time_to_match_us;       // trip created -> driver accepted & DB says MATCHED
    Histogram matched_pickup_m;       // driver -> pickup distance of MATCHED trips (meters)
    Histogram matched_pickup_eta_s;   // road travel time of MATCHED pickups (seconds; road graph only)
    Histogram eta_query_us;           // one road-network search (all candidates of one trip)
    Histogram route_query_us;         // GET /v1/route: one full route with its shape
    Histogram eta_nodes_settled;      // road nodes the search had to settle
    Histogram batch_size;             // trips considered per batch round
    Histogram batch_solve_us;         // time to build + solve one batch
    Histogram zone_pressure_x100;     // auto mode: demand / free drivers nearby, x100, per busy zone per window
    Histogram nearby_query_us;        // geo index k-ring query
    Histogram db_transition_us;       // one state transition round trip to Postgres
    Histogram http_quote_us;
    Histogram http_trip_create_us;

    // --- pricing ---
    Counter surge_recomputes{0};
    Histogram surge_recompute_us;

    // --- durability (pillar 4, 5) ---
    Counter trace_points{0};
    Counter trace_dropped{0};
    Counter trace_blocks_written{0};
    Counter trace_bytes_raw{0};       // what the points would cost uncompressed (32 B each)
    Counter trace_bytes_stored{0};    // bytes actually written to disk (incl. padding)
    Counter trace_fsyncs{0};
    Histogram trace_block_write_us;   // submit -> completion of one block write
    Counter redis_pos_flushed{0};
    Counter redis_flush_rounds{0};
    Histogram redis_flush_batch;      // drivers flushed per group commit

    // --- connections ---
    std::atomic<int64_t> ws_drivers{0};
    std::atomic<int64_t> ws_riders{0};

    // --- recovery ---
    std::atomic<int64_t> recovery_ms{-1};
    std::atomic<int64_t> recovered_active_trips{0};
    std::atomic<int64_t> recovered_requested_trips{0};
    std::atomic<int64_t> recovered_positions{0};

    // extra gauges registered by the server (queue depths, idle drivers ...)
    struct Gauge {
        std::string name, help;
        std::function<double()> fn;
    };
    std::vector<Gauge> gauges;

    std::string render_prometheus() const;
    std::string render_json() const;
    // Clears latency histograms (not counters), so the next read covers only the
    // time since the reset. Used by the soak test to get per-minute percentiles.
    void reset_histograms();
};

Metrics& metrics();

inline uint64_t now_ns() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}
inline int64_t wall_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

}  // namespace ul
