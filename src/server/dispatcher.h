// Dispatcher: turns a REQUESTED trip into a MATCHED one, then drives the rest of
// the trip lifecycle from driver events.
//
// Matching is EVENT-DRIVEN and runs on a pool of matcher threads:
//
//   (A) trip-side:   a new trip arrives      -> search nearest IDLE drivers -> offer
//                    nobody free              -> park the trip in the WaitingIndex
//   (B) driver-side: a driver becomes IDLE    -> look up the oldest waiting trip
//                    (finished a trip,           nearby -> offer
//                     declined, timed out,
//                     came online, moved
//                     into a new hexagon)
//
// No trip ever polls. Earlier versions re-searched every waiting trip every second
// (112k wasted searches in an 80 s overload test). A slow safety-net sweep
// (default every 30 s per trip) remains in case a wake-up was ever missed; the
// metric safety_net_matches shows whether it was ever needed.
//
// Alternative: matching_mode = "batch". Trips are collected for batch_window_ms,
// then ONE optimal assignment (Hungarian algorithm, core/matching/assignment.h)
// minimises the total pickup distance across all of them. (A)/(B) above are off
// in that mode; a timer drives everything.
//
// Claiming a driver is still one CAS (IDLE -> RESERVED): when several matcher
// threads race for the same driver, exactly one wins.
//
// Ownership token: Driver::trip_id. Whoever successfully CASes it from <trip> to 0
// is the one (and only one) allowed to release the driver. This makes
// "rider cancels" vs "driver accepts" vs "offer times out" races safe.
#pragma once

#include <drogon/utils/coroutine.h>
#include <json/json.h>
#include <trantor/utils/Logger.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/concurrency/mpmc_queue.h"
#include "core/matching/waiting_index.h"
#include "core/trips/state_machine.h"
#include "server/app.h"
#include "server/trip_repo.h"

namespace ul {

class Dispatcher {
public:
    explicit Dispatcher(App& app);
    ~Dispatcher();

    void start_workers();  // once Drogon's event loops run
    void stop_workers();   // before Drogon tears down its DB clients

    void start(const TripRow& trip, uint64_t created_ns);  // new trip
    void resume(const TripRow& trip, int delay_ms);        // recovery: REQUESTED trip after restart

    // Any thread: this driver may now be matchable (IDLE + has a position).
    void driver_available(uint32_t driver_idx);

    void on_accept(uint32_t driver_idx, int64_t trip_id);
    void on_decline(uint32_t driver_idx, int64_t trip_id);
    void on_driver_event(uint32_t driver_idx, int64_t trip_id, TripEvent ev);
    void on_driver_disconnected(uint32_t driver_idx);

    struct CancelResult {
        int http_status;
        Json::Value body;
    };
    drogon::Task<CancelResult> cancel_by_rider(int64_t trip_id, int64_t rider_id);

    std::size_t pending_count() const;
    // Appends a JSON array of trips still being matched: [trip_id, lat, lng, waiting(0/1), age_s].
    void append_pending_json(std::string& out, std::size_t limit) const;
    std::size_t waiting_count() const { return waiting_.size(); }
    std::size_t queue_depth() const { return tasks_.size_approx(); }

private:
    struct Pending {
        int64_t trip_id = 0, rider_id = 0;
        double plat = 0, plng = 0, dlat = 0, dlng = 0;
        int64_t fare_cents = 0;
        int64_t created_ms = 0;       // matching started (wall clock): ordering + expiry
        int64_t last_attempt_ms = 0;  // for the safety-net sweep
        uint64_t created_ns = 0;      // for latency metrics
        bool first_offer_recorded = false;
        bool waiting = false;         // authoritative: is the trip parked in waiting_?
        geo::Cell zone = 0;           // its WaitingIndex zone
        uint32_t offered_idx = UINT32_MAX;
        double offered_dist_m = 0;
        double offered_eta_s = -1;  // road ETA of the offered driver (-1: no road graph)
        uint64_t offer_token = 0;
        int rounds = 0;
        int safety_retries = 0;       // backoff: next safety-net retry after safety_net_ms * 2^n
        std::unordered_set<uint32_t> declined;
    };
    static constexpr int kStripes = 64;
    struct Stripe {
        mutable std::mutex mu;
        std::unordered_map<int64_t, Pending> m;
    };
    Stripe& stripe(int64_t trip_id) { return stripes_[static_cast<uint64_t>(trip_id) % kStripes]; }

    struct MatchTask {
        enum Kind : uint8_t { MatchTrip, DriverAvailable, OfferTimeout, BatchTick };
        Kind kind = MatchTrip;
        bool safety_net = false;
        int64_t trip_id = 0;
        uint32_t driver_idx = 0;
        uint64_t token = 0;
    };

    void enqueue(const MatchTask& t);
    void worker_loop();
    void handle(const MatchTask& t);

    void match_trip(int64_t trip_id, bool safety_net);  // (A) trip-side
    void match_driver(uint32_t driver_idx);              // (B) driver-side
    void on_offer_timeout(int64_t trip_id, uint64_t token);
    void sweep();                                        // expiry + safety net
    void run_batch();                                    // batch mode: one optimal assignment round
    template <typename SnapVec>
    void update_zone_modes(const SnapVec& snaps);        // auto mode

    // Helpers called with the trip's stripe lock held.
    bool try_nearby_drivers(Pending& p, std::unique_lock<std::mutex>& lk);
    void send_offer(Pending& p, uint32_t idx, double dist_m, double eta_s, std::unique_lock<std::mutex>& lk);  // unlocks lk
    // Road travel time (s) from each candidate driver to the pickup; -1 = unreachable
    // in max_pickup_s. Only meaningful when use_eta().
    bool use_eta() const;
    void etas_for(double plat, double plng, const Candidate* c, std::size_t n, std::vector<double>& out) const;
    double eta_one(uint32_t idx, double plat, double plng) const;
    void set_waiting(Pending& p, bool waiting);
    void insert_pending(const TripRow& t, uint64_t created_ns, bool record_latency);

    void schedule(int ms, std::function<void()> fn);
    void expire(int64_t trip_id, int64_t rider_id);

    // Release driver from `trip_id` if we still own them. Returns true if we did.
    // `notice` (if given) is sent to the driver BEFORE they become matchable again.
    bool release_driver(uint32_t idx, int64_t trip_id, const Json::Value* notice = nullptr);

    void send_driver(uint32_t idx, const Json::Value& msg);
    void notify_rider(int64_t rider_id, const Json::Value& msg);

    App& app_;
    Stripe stripes_[kStripes];
    WaitingIndex waiting_;
    BoundedMpmcQueue<MatchTask> tasks_;
    std::vector<std::thread> workers_;
    std::atomic<bool> running_{false};
    // Bumped on every enqueue; idle workers sleep in signal_.wait() until it changes
    // (a futex: zero CPU while idle, no syscall on enqueue when nobody is sleeping).
    std::atomic<uint32_t> signal_{0};
    std::atomic<uint64_t> next_token_{1};
    std::atomic<bool> batch_busy_{false};  // at most one batch round at a time
    // auto mode: zones currently in batch mode. Read on every new trip (lock-free load),
    // replaced once per batch window by run_batch (copy-on-write).
    std::atomic<std::shared_ptr<const std::unordered_set<geo::Cell>>> batch_zones_{
        std::make_shared<const std::unordered_set<geo::Cell>>()};
    bool batch_for_zone(geo::Cell zone) const;
    // auto mode: new trips per zone since the last batch window (demand signal).
    std::mutex demand_mu_;
    std::unordered_map<geo::Cell, int> demand_;

public:
    std::size_t zones_in_batch() const { return batch_zones_.load()->size(); }
};

std::string to_json_string(const Json::Value& v);

// Runs a coroutine in the background. In Drogon an exception escaping a
// fire-and-forget coroutine calls std::terminate(), so a database hiccup would
// kill the whole server. Every background coroutine goes through here instead.
template <typename F>
void spawn(const char* what, F f) {
    drogon::async_run([what, f = std::move(f)]() mutable -> drogon::Task<> {
        try {
            co_await f();
        } catch (const std::exception& e) {
            LOG_ERROR << "background task '" << what << "' failed: " << e.what();
        } catch (...) {
            LOG_ERROR << "background task '" << what << "' failed";
        }
    });
}

}  // namespace ul
