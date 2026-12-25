#include "server/dispatcher.h"

#include <drogon/HttpAppFramework.h>
#include <trantor/utils/Logger.h>

#include <chrono>
#include <memory_resource>

#include "core/concurrency/arena.h"
#include "core/concurrency/thread_name.h"
#include "core/geo/geo.h"
#include "core/matching/assignment.h"
#include "core/matching/zone_modes.h"
#include "core/observability/metrics.h"

using drogon::Task;

namespace ul {

std::string to_json_string(const Json::Value& v) {
    static thread_local Json::StreamWriterBuilder b = [] {
        Json::StreamWriterBuilder x;
        x["indentation"] = "";
        return x;
    }();
    return Json::writeString(b, v);
}

Dispatcher::Dispatcher(App& app)
    : app_(app), waiting_(app.cfg.surge.resolution, app.cfg.max_pickup_m), tasks_(1 << 16) {}

Dispatcher::~Dispatcher() { stop_workers(); }

// ---------------------------------------------------------------------------
// Worker pool
// ---------------------------------------------------------------------------
void Dispatcher::start_workers() {
    if (running_.exchange(true)) return;
    int n = std::max(1, app_.cfg.matcher_threads);
    for (int i = 0; i < n; ++i)
        workers_.emplace_back([this, i] {
            set_thread_name("ul-match-" + std::to_string(i));
            worker_loop();
        });
    // Expiry + safety net. Cheap bookkeeping only; real matching happens on workers.
    drogon::app().getLoop()->runEvery(app_.cfg.sweep_interval_ms / 1000.0, [this] {
        if (running_.load()) sweep();
    });
    if (app_.cfg.batch_mode() || app_.cfg.auto_mode()) {
        drogon::app().getLoop()->runEvery(app_.cfg.batch_window_ms / 1000.0, [this] {
            if (running_.load() && !batch_busy_.exchange(true)) enqueue({MatchTask::BatchTick, false, 0, 0, 0});
        });
    }
}

void Dispatcher::stop_workers() {
    if (!running_.exchange(false)) return;
    signal_.fetch_add(1, std::memory_order_release);  // wake sleeping workers so they see running_ == false
    signal_.notify_all();
    for (auto& t : workers_)
        if (t.joinable()) t.join();
    workers_.clear();
}

void Dispatcher::enqueue(const MatchTask& t) {
    if (tasks_.try_push(t)) {
        signal_.fetch_add(1, std::memory_order_release);
        signal_.notify_one();
        return;
    }
    // Queue full (extreme overload): do the work on the caller's thread instead of dropping it.
    metrics().matcher_queue_full.fetch_add(1, std::memory_order_relaxed);
    handle(t);
}

void Dispatcher::worker_loop() {
    MatchTask t;
    while (running_.load(std::memory_order_relaxed)) {
        if (tasks_.try_pop(t)) {
            handle(t);
            continue;
        }
        // Idle: read the signal, re-check the queue, then sleep until the signal
        // changes. Reading before re-checking means an enqueue between the two can't
        // be missed: it bumps the signal, so wait() returns immediately.
        uint32_t s = signal_.load(std::memory_order_acquire);
        if (tasks_.try_pop(t)) {
            handle(t);
            continue;
        }
        if (!running_.load(std::memory_order_relaxed)) break;
        signal_.wait(s, std::memory_order_acquire);
    }
}

void Dispatcher::handle(const MatchTask& t) {
    switch (t.kind) {
        case MatchTask::MatchTrip: match_trip(t.trip_id, t.safety_net); break;
        case MatchTask::DriverAvailable: match_driver(t.driver_idx); break;
        case MatchTask::OfferTimeout: on_offer_timeout(t.trip_id, t.token); break;
        case MatchTask::BatchTick: run_batch(); break;
    }
}

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------
void Dispatcher::schedule(int ms, std::function<void()> fn) {
    drogon::app().getLoop()->runAfter(ms / 1000.0, std::move(fn));
}

void Dispatcher::send_driver(uint32_t idx, const Json::Value& msg) {
    if (auto c = app_.driver_conns.get(idx)) c->send(to_json_string(msg));
}

void Dispatcher::notify_rider(int64_t rider_id, const Json::Value& msg) {
    app_.cluster.send_to_rider(rider_id, to_json_string(msg), false);  // this node, or relayed to the rider's node
}

std::size_t Dispatcher::pending_count() const {
    std::size_t n = 0;
    for (auto& s : stripes_) {
        std::lock_guard<std::mutex> lk(s.mu);
        n += s.m.size();
    }
    return n;
}

void Dispatcher::append_pending_json(std::string& out, std::size_t limit) const {
    int64_t now = wall_ms();
    char buf[128];
    std::size_t n = 0;
    out += '[';
    for (auto& s : stripes_) {
        std::lock_guard<std::mutex> lk(s.mu);
        for (auto& [id, p] : s.m) {
            if (n >= limit) break;
            int len = std::snprintf(buf, sizeof buf, "%s[%lld,%.5f,%.5f,%d,%lld]", n ? "," : "", static_cast<long long>(id),
                                    p.plat, p.plng, p.waiting ? 1 : 0, static_cast<long long>((now - p.created_ms) / 1000));
            out.append(buf, static_cast<std::size_t>(len));
            ++n;
        }
    }
    out += ']';
}

void Dispatcher::set_waiting(Pending& p, bool waiting) {
    if (p.waiting == waiting) return;
    p.waiting = waiting;
    if (waiting) waiting_.insert({p.created_ms, p.trip_id, p.plat, p.plng, p.zone});
    else waiting_.erase(p.zone, p.created_ms, p.trip_id);  // may already be gone (claimed): fine
}

bool Dispatcher::release_driver(uint32_t idx, int64_t trip_id, const Json::Value* notice) {
    Driver& d = app_.drivers.at(idx);
    int64_t expected = trip_id;
    if (!d.trip_id.compare_exchange_strong(expected, 0, std::memory_order_acq_rel)) return false;  // not ours
    d.rider_watch.store(0, std::memory_order_release);
    d.trip_state.store(Driver::kNoTripState, std::memory_order_release);
    if (!d.try_transition(DriverState::Reserved, DriverState::Idle))
        d.try_transition(DriverState::OnTrip, DriverState::Idle);
    // ORDER MATTERS: tell the driver "you're free" BEFORE anyone can match them.
    // Otherwise a fast matcher thread can send a new offer that arrives before
    // "trip_completed" (found by the simulator's double-offer check).
    if (notice) send_driver(idx, *notice);
    d.handoff_check.store(true, std::memory_order_release);  // cluster: maybe they ended up in another node's area
    if (d.connected.load(std::memory_order_acquire)) {
        driver_available(idx);  // (B): a free driver immediately looks for waiting trips
    } else {
        app_.mark_driver_offline_if_idle(idx);  // driver disconnected meanwhile
    }
    return true;
}

void Dispatcher::insert_pending(const TripRow& t, uint64_t created_ns, bool record_latency) {
    Pending p;
    p.trip_id = t.id;
    p.rider_id = t.rider_id;
    p.plat = t.pickup_lat;
    p.plng = t.pickup_lng;
    p.dlat = t.dropoff_lat;
    p.dlng = t.dropoff_lng;
    p.fare_cents = t.fare_cents;
    p.created_ms = wall_ms();
    p.created_ns = created_ns;
    p.first_offer_recorded = !record_latency;
    p.zone = waiting_.zone_of(t.pickup_lat, t.pickup_lng);
    auto& s = stripe(t.id);
    std::lock_guard<std::mutex> lk(s.mu);
    s.m.emplace(t.id, std::move(p));
}

// ---------------------------------------------------------------------------
// Matching
// ---------------------------------------------------------------------------
void Dispatcher::start(const TripRow& t, uint64_t created_ns) {
    if (app_.cfg.auto_mode()) {
        std::lock_guard<std::mutex> lk(demand_mu_);
        ++demand_[waiting_.zone_of(t.pickup_lat, t.pickup_lng)];
    }
    insert_pending(t, created_ns, true);
    enqueue({MatchTask::MatchTrip, false, t.id, 0, 0});
}

void Dispatcher::resume(const TripRow& t, int delay_ms) {
    insert_pending(t, now_ns(), false);  // don't pollute latency stats with recovery delay
    int64_t id = t.id;
    schedule(delay_ms, [this, id] { enqueue({MatchTask::MatchTrip, false, id, 0, 0}); });
}

void Dispatcher::driver_available(uint32_t idx) {
    if (app_.cfg.batch_mode()) return;  // batch mode: the next round sees every free driver anyway
    MatchTask t;
    t.kind = MatchTask::DriverAvailable;
    t.driver_idx = idx;
    enqueue(t);
}

// Sends the offer. Caller holds lk (the trip's stripe) and has already reserved
// the driver; this releases lk before doing any network I/O.
bool Dispatcher::use_eta() const { return app_.cfg.pickup_cost == "eta" && !app_.roads.empty(); }

void Dispatcher::etas_for(double plat, double plng, const Candidate* c, std::size_t n, std::vector<double>& out) const {
    static thread_local std::vector<GeoPoint> pts;
    pts.clear();
    for (std::size_t i = 0; i < n; ++i) {
        Position pos = app_.drivers.at(c[i].driver_idx).read_position();
        pts.push_back({pos.lat, pos.lng});
    }
    uint64_t t0 = now_ns();
    app_.roads.times_to({plat, plng}, pts, app_.cfg.max_pickup_s, out);
    auto& m = metrics();
    m.eta_query_us.record((now_ns() - t0) / 1000);
    m.eta_nodes_settled.record(RoadGraph::last_settled());
}

double Dispatcher::eta_one(uint32_t idx, double plat, double plng) const {
    Candidate c{idx, 0};
    std::vector<double> out;
    etas_for(plat, plng, &c, 1, out);
    return out[0];
}

void Dispatcher::send_offer(Pending& p, uint32_t idx, double dist_m, double eta_s, std::unique_lock<std::mutex>& lk) {
    set_waiting(p, false);
    p.offered_idx = idx;
    p.offered_dist_m = dist_m;
    p.offered_eta_s = eta_s;
    p.offer_token = next_token_.fetch_add(1);
    if (!p.first_offer_recorded) {
        metrics().match_dispatch_us.record((now_ns() - p.created_ns) / 1000);
        p.first_offer_recorded = true;
    }
    Json::Value offer;
    offer["type"] = "offer";
    offer["trip_id"] = static_cast<Json::Int64>(p.trip_id);
    offer["rider_id"] = static_cast<Json::Int64>(p.rider_id);
    offer["pickup"]["lat"] = p.plat;
    offer["pickup"]["lng"] = p.plng;
    offer["dropoff"]["lat"] = p.dlat;
    offer["dropoff"]["lng"] = p.dlng;
    offer["fare_cents"] = static_cast<Json::Int64>(p.fare_cents);
    offer["distance_to_pickup_m"] = static_cast<int>(dist_m);
    if (eta_s >= 0) offer["pickup_eta_s"] = static_cast<int>(eta_s);
    offer["expires_in_ms"] = app_.cfg.offer_timeout_ms;
    int64_t trip_id = p.trip_id;
    uint64_t token = p.offer_token;
    lk.unlock();  // never hold a lock while sending
    metrics().offers_sent.fetch_add(1, std::memory_order_relaxed);
    send_driver(idx, offer);
    schedule(app_.cfg.offer_timeout_ms, [this, trip_id, token] {
        enqueue({MatchTask::OfferTimeout, false, trip_id, 0, token});
    });
}

// Search the nearest IDLE drivers for this trip and try to reserve one.
//
// If EVERY candidate was grabbed by another matcher between our search and our
// CAS (a burst: 60 riders at one spot all see the same 16 nearest drivers), we
// search again: the next search skips the now-reserved drivers and returns the
// next-nearest free ones. Only when there are truly no free drivers in range do
// we give up and let the trip wait.
bool Dispatcher::try_nearby_drivers(Pending& p, std::unique_lock<std::mutex>& lk) {
    static thread_local Arena arena(32 * 1024);  // zero mallocs per search in steady state
    constexpr int kMaxRounds = 4;
    for (int round = 0; round < kMaxRounds; ++round) {
        arena.reset();
        std::pmr::vector<Candidate> cands(&arena);
        app_.geo.nearby(p.plat, p.plng, app_.cfg.max_ring_k,
                        static_cast<std::size_t>(app_.cfg.candidates_per_round), cands);
        if (cands.empty()) return false;  // no free driver in range at all
        // With a road graph, rank by DRIVING time, not straight-line distance.
        static thread_local std::vector<double> etas;
        static thread_local std::vector<std::size_t> order;
        order.clear();
        std::size_t in_range = 0;
        while (in_range < cands.size() && cands[in_range].dist_m <= app_.cfg.max_pickup_m) ++in_range;
        if (use_eta()) {
            etas_for(p.plat, p.plng, cands.data(), in_range, etas);
            for (std::size_t i = 0; i < in_range; ++i)
                if (etas[i] >= 0) order.push_back(i);
            std::sort(order.begin(), order.end(), [](std::size_t a, std::size_t b) { return etas[a] < etas[b]; });
        } else {
            etas.assign(in_range, -1);
            for (std::size_t i = 0; i < in_range; ++i) order.push_back(i);
        }
        bool lost_race = false;
        for (std::size_t oi : order) {
            const Candidate& c = cands[oi];
            if (p.declined.count(c.driver_idx)) continue;
            Driver& d = app_.drivers.at(c.driver_idx);
            if (!d.connected.load(std::memory_order_acquire)) continue;
            if (!d.try_transition(DriverState::Idle, DriverState::Reserved)) {
                metrics().reservation_conflicts.fetch_add(1, std::memory_order_relaxed);
                lost_race = true;
                continue;  // another matcher thread won this driver: try the next one
            }
            int64_t expected = 0;
            if (!d.trip_id.compare_exchange_strong(expected, p.trip_id)) {
                metrics().double_assign_violations.fetch_add(1, std::memory_order_relaxed);  // must never happen
                LOG_ERROR << "driver " << d.id << " reserved while holding trip " << expected;
                continue;
            }
            send_offer(p, c.driver_idx, c.dist_m, etas[oi], lk);
            return true;
        }
        if (!lost_race) return false;  // candidates existed but declined/offline: searching again won't help
        metrics().match_research_rounds.fetch_add(1, std::memory_order_relaxed);
    }
    return false;
}

// (A) Trip-side matching.
bool Dispatcher::batch_for_zone(geo::Cell zone) const {
    if (app_.cfg.batch_mode()) return true;
    if (!app_.cfg.auto_mode()) return false;
    return batch_zones_.load(std::memory_order_acquire)->count(zone) > 0;
}

void Dispatcher::match_trip(int64_t trip_id, bool safety_net) {
    if (app_.cfg.batch_mode()) return;  // the trip stays pending; the next batch round assigns it
    auto& s = stripe(trip_id);
    std::unique_lock<std::mutex> lk(s.mu);
    auto it = s.m.find(trip_id);
    if (it == s.m.end()) return;  // cancelled / matched meanwhile
    Pending& p = it->second;
    if (batch_for_zone(p.zone)) return;  // auto mode, busy zone: the next batch round assigns it
    if (p.offered_idx != UINT32_MAX) return;  // an offer is already out
    p.last_attempt_ms = wall_ms();
    ++p.rounds;
    if (safety_net) metrics().safety_net_retries.fetch_add(1, std::memory_order_relaxed);

    if (try_nearby_drivers(p, lk)) {
        metrics().trip_side_matches.fetch_add(1, std::memory_order_relaxed);
        if (safety_net) metrics().safety_net_matches.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    metrics().match_no_driver_rounds.fetch_add(1, std::memory_order_relaxed);
    if (p.waiting) return;  // already parked: a free driver will come to it

    // Park the trip. From now on, any driver that becomes IDLE nearby finds it.
    set_waiting(p, true);

    // Lost-wake-up guard. A driver may have become IDLE *between* our search and
    // the insert above, and checked the waiting index before our trip was in it.
    // Both sides do "write, full fence, read": the driver writes IDLE then reads
    // the index; we write the index then read driver states. With a fence on each
    // side, at least one of us must see the other's write.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (try_nearby_drivers(p, lk)) metrics().wakeup_guard_matches.fetch_add(1, std::memory_order_relaxed);
}

// (B) Driver-side matching: a driver just became free (or moved into a new hexagon).
void Dispatcher::match_driver(uint32_t idx) {
    auto& m = metrics();
    m.driver_available_events.fetch_add(1, std::memory_order_relaxed);
    if (waiting_.size() == 0) return;  // nobody is waiting: nothing to do (common case)
    Driver& d = app_.drivers.at(idx);
    std::atomic_thread_fence(std::memory_order_seq_cst);  // pairs with the guard in match_trip
    if (!d.connected.load(std::memory_order_acquire) || d.get_state() != DriverState::Idle || !d.has_position())
        return;
    Position pos = d.read_position();

    static thread_local std::vector<WaitingEntry> cands;
    waiting_.oldest_near(pos.lat, pos.lng, app_.cfg.max_pickup_m, 8, cands);
    m.waiting_lookups.fetch_add(1, std::memory_order_relaxed);

    for (const WaitingEntry& e : cands) {
        if (!waiting_.erase(e.zone, e.created_ms, e.trip_id)) continue;  // another thread claimed it first
        auto& s = stripe(e.trip_id);
        std::unique_lock<std::mutex> lk(s.mu);
        auto it = s.m.find(e.trip_id);
        if (it == s.m.end()) continue;                      // trip is gone (cancelled / expired)
        Pending& p = it->second;
        if (!p.waiting || p.offered_idx != UINT32_MAX) continue;  // stale index entry
        if (p.declined.count(idx)) {                        // this driver already said no
            waiting_.insert(e);                             // put it back for someone else
            continue;
        }
        double eta = -1;
        if (use_eta()) {  // within 5 km as the crow flies, but maybe across a river: check the drive
            eta = eta_one(idx, p.plat, p.plng);
            if (eta < 0) {
                waiting_.insert(e);
                continue;
            }
        }
        if (!d.try_transition(DriverState::Idle, DriverState::Reserved)) {
            m.reservation_conflicts.fetch_add(1, std::memory_order_relaxed);
            waiting_.insert(e);  // the driver was taken by another matcher: trip keeps waiting
            return;
        }
        int64_t expected = 0;
        if (!d.trip_id.compare_exchange_strong(expected, p.trip_id)) {
            m.double_assign_violations.fetch_add(1, std::memory_order_relaxed);  // must never happen
            LOG_ERROR << "driver " << d.id << " reserved while holding trip " << expected;
            waiting_.insert(e);
            return;
        }
        p.waiting = false;  // we already removed the index entry (the claim)
        m.driver_side_matches.fetch_add(1, std::memory_order_relaxed);
        send_offer(p, idx, geo::haversine_m(pos.lat, pos.lng, p.plat, p.plng), eta, lk);
        return;
    }
}

// Expiry + safety net. Runs on Drogon's main loop every sweep_interval_ms; it only
// looks at bookkeeping (no geo searches) and hands real work to the workers.
void Dispatcher::sweep() {
    int64_t now = wall_ms();
    std::vector<std::pair<int64_t, int64_t>> to_expire;  // (trip, rider)
    std::vector<int64_t> to_retry;
    for (auto& s : stripes_) {
        std::lock_guard<std::mutex> lk(s.mu);
        for (auto it = s.m.begin(); it != s.m.end();) {
            Pending& p = it->second;
            if (p.offered_idx == UINT32_MAX && now - p.created_ms >= app_.cfg.match_timeout_ms) {
                set_waiting(p, false);
                to_expire.emplace_back(p.trip_id, p.rider_id);
                it = s.m.erase(it);
                continue;
            }
            // Exponential backoff (10 s, 20 s, 40 s ...): the safety net only exists for
            // rare cases (an idle driver drifting into range without entering a new
            // hexagon), so it must stay cheap even with thousands of waiting trips.
            int64_t backoff = static_cast<int64_t>(app_.cfg.safety_net_ms) << std::min(p.safety_retries, 4);
            if (p.waiting && p.offered_idx == UINT32_MAX && now - p.last_attempt_ms >= backoff) {
                p.last_attempt_ms = now;
                ++p.safety_retries;
                to_retry.push_back(p.trip_id);
            }
            ++it;
        }
    }
    for (auto& [trip, rider] : to_expire) expire(trip, rider);
    for (int64_t trip : to_retry) enqueue({MatchTask::MatchTrip, true, trip, 0, 0});
}

// Batch mode: one round of optimal assignment.
//
//   1. snapshot every trip that has no offer out (under its stripe lock, briefly)
//   2. for each, the nearest free drivers within max_pickup_m (minus declined /
//      disconnected ones) -> a sparse bipartite graph
//   3. plan_batch(): split into connected components, Hungarian on each
//   4. apply: lock the trip, re-check it still needs a driver, CAS the driver
//      IDLE -> RESERVED, send the offer. Anything that changed meanwhile (trip
//      cancelled, driver went busy) is simply skipped and retried next round.
//
// Only one round runs at a time (batch_busy_), so the solver never races itself;
// the CAS still protects against everything else (cancels, timeouts).
// auto mode: re-decide which zones batch, from trips waiting vs free drivers nearby.
template <typename SnapVec>
void Dispatcher::update_zone_modes(const SnapVec& snaps) {
    std::unordered_map<geo::Cell, ZoneLoad> load;
    {
        std::lock_guard<std::mutex> lk(demand_mu_);
        for (auto& [z, n] : demand_) load[z].waiting += n;  // new trips this window
        demand_.clear();
    }
    int64_t window_start = wall_ms() - app_.cfg.batch_window_ms;
    for (auto& s : snaps)  // + trips from earlier windows that still have no driver
        if (s.created_ms < window_start) ++load[s.zone].waiting;
    if (!load.empty()) {
        // Free drivers per zone (one pass over the driver table, like the surge thread).
        std::unordered_map<geo::Cell, int> idle;
        uint32_t n = app_.drivers.size();
        for (uint32_t i = 0; i < n; ++i) {
            const Driver& d = app_.drivers.at(i);
            if (d.get_state() != DriverState::Idle || !d.connected.load(std::memory_order_relaxed)) continue;
            if (geo::Cell c = d.cell.load(std::memory_order_acquire)) ++idle[waiting_.zone_of_cell(c)];
        }
        static thread_local std::vector<geo::Cell> ring;
        for (auto& [z, l] : load) {
            geo::ring(z, 1, ring);  // the zone and its 6 neighbours (~35 km2): roughly the pickup radius
            for (geo::Cell c : ring) {
                auto it = idle.find(c);
                if (it != idle.end()) l.idle_nearby += it->second;
            }
            if (l.waiting >= app_.cfg.auto_min_waiting)
                metrics().zone_pressure_x100.record(static_cast<uint64_t>(100.0 * l.waiting / std::max(1, l.idle_nearby)));
        }
    }
    auto current = batch_zones_.load(std::memory_order_acquire);
    ZoneModeConfig zc{app_.cfg.auto_min_waiting, app_.cfg.auto_enter_ratio, app_.cfg.auto_exit_ratio};
    ZoneDecision dec = decide_zone_modes(*current, load, zc);
    if (dec.entered == 0 && dec.left == 0) return;
    auto& m = metrics();
    m.zone_switches_to_batch.fetch_add(static_cast<uint64_t>(dec.entered), std::memory_order_relaxed);
    m.zone_switches_to_greedy.fetch_add(static_cast<uint64_t>(dec.left), std::memory_order_relaxed);
    auto next = std::make_shared<const std::unordered_set<geo::Cell>>(std::move(dec.batch));
    batch_zones_.store(next, std::memory_order_release);
    // Zones that just went back to greedy: their waiting trips were never parked in the
    // waiting index (batch handled them), so hand each one to greedy matching now.
    for (auto& s : snaps)
        if (current->count(s.zone) && !next->count(s.zone)) enqueue({MatchTask::MatchTrip, false, s.trip_id, 0, 0});
}

void Dispatcher::run_batch() {
    struct Clear {
        std::atomic<bool>& f;
        ~Clear() { f.store(false); }
    } clear{batch_busy_};
    struct Snap {
        int64_t trip_id;
        double lat, lng;
        std::vector<uint32_t> declined;
        geo::Cell zone;
        int64_t created_ms;
    };
    std::vector<Snap> snaps;
    for (auto& s : stripes_) {
        std::lock_guard<std::mutex> lk(s.mu);
        for (auto& [id, p] : s.m)
            if (p.offered_idx == UINT32_MAX)
                snaps.push_back({id, p.plat, p.plng, std::vector<uint32_t>(p.declined.begin(), p.declined.end()), p.zone,
                                 p.created_ms});
    }
    auto& m = metrics();
    if (app_.cfg.auto_mode()) {
        update_zone_modes(snaps);  // may hand trips of zones leaving batch mode back to greedy
        auto zones = batch_zones_.load(std::memory_order_acquire);
        std::erase_if(snaps, [&](const Snap& s) { return !zones->count(s.zone); });
    }
    if (snaps.empty()) return;
    uint64_t t0 = now_ns();

    std::vector<BatchTrip> trips;
    trips.reserve(snaps.size());
    std::pmr::vector<Candidate> cands;
    for (auto& sn : snaps) {
        cands.clear();
        app_.geo.nearby(sn.lat, sn.lng, app_.cfg.max_ring_k, static_cast<std::size_t>(app_.cfg.batch_candidates), cands);
        BatchTrip bt{sn.trip_id, {}};
        std::size_t in_range = 0;
        while (in_range < cands.size() && cands[in_range].dist_m <= app_.cfg.max_pickup_m) ++in_range;
        static thread_local std::vector<double> etas;
        if (use_eta()) etas_for(sn.lat, sn.lng, cands.data(), in_range, etas);
        for (std::size_t i = 0; i < in_range; ++i) {
            const Candidate& c = cands[i];
            if (std::find(sn.declined.begin(), sn.declined.end(), c.driver_idx) != sn.declined.end()) continue;
            if (!app_.drivers.at(c.driver_idx).connected.load(std::memory_order_acquire)) continue;
            double cost = c.dist_m;  // straight-line meters, or road seconds
            if (use_eta()) {
                if (etas[i] < 0) continue;  // can't get there in max_pickup_s
                cost = etas[i];
            }
            bt.candidates.emplace_back(c.driver_idx, cost);
        }
        if (!bt.candidates.empty()) trips.push_back(std::move(bt));
    }
    BatchStats st;
    std::vector<BatchAssignment> plan =
        plan_batch(trips, static_cast<std::size_t>(app_.cfg.batch_max_component), &st);
    m.batch_solve_us.record((now_ns() - t0) / 1000);
    m.batch_size.record(snaps.size());
    m.batch_runs.fetch_add(1, std::memory_order_relaxed);
    m.batch_greedy_fallbacks.fetch_add(st.greedy_fallbacks, std::memory_order_relaxed);
    m.match_no_driver_rounds.fetch_add(snaps.size() - plan.size(), std::memory_order_relaxed);

    for (const BatchAssignment& a : plan) {
        auto& s = stripe(a.trip_id);
        std::unique_lock<std::mutex> lk(s.mu);
        auto it = s.m.find(a.trip_id);
        if (it == s.m.end() || it->second.offered_idx != UINT32_MAX) continue;  // cancelled / changed
        Driver& d = app_.drivers.at(a.driver_idx);
        if (!d.connected.load(std::memory_order_acquire) || !d.try_transition(DriverState::Idle, DriverState::Reserved)) {
            m.reservation_conflicts.fetch_add(1, std::memory_order_relaxed);
            continue;  // driver went busy/offline since the snapshot: next round
        }
        int64_t expected = 0;
        if (!d.trip_id.compare_exchange_strong(expected, a.trip_id)) {
            m.double_assign_violations.fetch_add(1, std::memory_order_relaxed);  // must never happen
            LOG_ERROR << "driver " << d.id << " reserved while holding trip " << expected;
            continue;
        }
        it->second.last_attempt_ms = wall_ms();
        ++it->second.rounds;
        m.batch_offers.fetch_add(1, std::memory_order_relaxed);
        Position dp = d.read_position();
        double dist = geo::haversine_m(dp.lat, dp.lng, it->second.plat, it->second.plng);
        send_offer(it->second, a.driver_idx, dist, use_eta() ? a.dist_m : -1, lk);  // unlocks
    }
}

void Dispatcher::on_offer_timeout(int64_t trip_id, uint64_t token) {
    uint32_t idx;
    {
        auto& s = stripe(trip_id);
        std::lock_guard<std::mutex> lk(s.mu);
        auto it = s.m.find(trip_id);
        if (it == s.m.end() || it->second.offer_token != token || it->second.offered_idx == UINT32_MAX) return;
        idx = it->second.offered_idx;
        it->second.declined.insert(idx);
        it->second.offered_idx = UINT32_MAX;
        it->second.offer_token = 0;
    }
    metrics().offers_timed_out.fetch_add(1, std::memory_order_relaxed);
    Json::Value m;
    m["type"] = "offer_expired";
    m["trip_id"] = static_cast<Json::Int64>(trip_id);
    release_driver(idx, trip_id, &m);
    match_trip(trip_id, false);  // we are on a worker thread already
}

void Dispatcher::on_decline(uint32_t idx, int64_t trip_id) {
    {
        auto& s = stripe(trip_id);
        std::lock_guard<std::mutex> lk(s.mu);
        auto it = s.m.find(trip_id);
        if (it == s.m.end() || it->second.offered_idx != idx) return;
        it->second.declined.insert(idx);
        it->second.offered_idx = UINT32_MAX;
        it->second.offer_token = 0;
    }
    metrics().offers_declined.fetch_add(1, std::memory_order_relaxed);
    release_driver(idx, trip_id);                        // the driver looks for other trips (B)
    enqueue({MatchTask::MatchTrip, false, trip_id, 0, 0});  // the trip looks for other drivers (A)
}

void Dispatcher::on_accept(uint32_t idx, int64_t trip_id) {
    Pending p;
    {
        auto& s = stripe(trip_id);
        std::lock_guard<std::mutex> lk(s.mu);
        auto it = s.m.find(trip_id);
        if (it == s.m.end() || it->second.offered_idx != idx) {
            Json::Value m;
            m["type"] = "offer_expired";
            m["trip_id"] = static_cast<Json::Int64>(trip_id);
            send_driver(idx, m);
            return;
        }
        p = std::move(it->second);
        s.m.erase(it);  // from here on, this coroutine owns the trip's matching
    }
    Driver& d = app_.drivers.at(idx);
    if (d.trip_id.load() != trip_id || !d.try_transition(DriverState::Reserved, DriverState::OnTrip)) {
        LOG_WARN << "accept for trip " << trip_id << " but driver " << d.id << " no longer reserved";
        p.declined.insert(idx);  // put the trip back so it keeps matching
        p.offered_idx = UINT32_MAX;
        p.waiting = false;
        {
            auto& s = stripe(trip_id);
            std::lock_guard<std::mutex> lk(s.mu);
            s.m.emplace(trip_id, std::move(p));
        }
        enqueue({MatchTask::MatchTrip, false, trip_id, 0, 0});
        return;
    }
    d.rider_watch.store(p.rider_id, std::memory_order_release);

    spawn("accept", [this, idx, p = std::move(p)]() mutable -> Task<> {
        Driver& d = app_.drivers.at(idx);
        TransitionResult r;
        try {
            r = co_await app_.repo->transition(p.trip_id, TripState::Requested, TripState::Matched, Actor::System, d.id);
        } catch (const std::exception& e) {
            LOG_ERROR << "match transition failed: " << e.what();
            r = TransitionResult::Conflict;
        }
        if (r == TransitionResult::Ok) {
            d.trip_state.store(static_cast<uint8_t>(TripState::Matched), std::memory_order_release);
            metrics().trips_matched.fetch_add(1, std::memory_order_relaxed);
            metrics().time_to_match_us.record((now_ns() - p.created_ns) / 1000);
            metrics().matched_pickup_m.record(static_cast<uint64_t>(p.offered_dist_m));
            if (p.offered_eta_s >= 0) metrics().matched_pickup_eta_s.record(static_cast<uint64_t>(p.offered_eta_s));
            Position pos = d.read_position();
            Json::Value a;
            a["type"] = "trip_assigned";
            a["trip_id"] = static_cast<Json::Int64>(p.trip_id);
            a["pickup"]["lat"] = p.plat;
            a["pickup"]["lng"] = p.plng;
            a["dropoff"]["lat"] = p.dlat;
            a["dropoff"]["lng"] = p.dlng;
            send_driver(idx, a);
            Json::Value u;
            u["type"] = "trip_update";
            u["trip_id"] = static_cast<Json::Int64>(p.trip_id);
            u["state"] = "MATCHED";
            u["driver_id"] = static_cast<Json::Int64>(d.id);
            u["driver"]["lat"] = pos.lat;
            u["driver"]["lng"] = pos.lng;
            u["eta_s"] = static_cast<int>(geo::haversine_m(pos.lat, pos.lng, p.plat, p.plng) * 1.3 /
                                          app_.cfg.fare.avg_speed_mps);
            notify_rider(p.rider_id, u);
            co_return;
        }
        // Lost the race (rider cancelled first) or DB refused: give the driver back.
        Json::Value cancelled;
        cancelled["type"] = "offer_cancelled";
        cancelled["trip_id"] = static_cast<Json::Int64>(p.trip_id);
        release_driver(idx, p.trip_id, &cancelled);
        // If the trip is somehow still REQUESTED (e.g. driver-busy refusal), keep matching it.
        auto t = co_await app_.repo->get_trip(p.trip_id);
        if (t && t->state == TripState::Requested) {
            p.declined.insert(idx);
            p.offered_idx = UINT32_MAX;
            p.waiting = false;
            int64_t id = p.trip_id;
            {
                auto& s = stripe(id);
                std::lock_guard<std::mutex> lk(s.mu);
                s.m.emplace(id, std::move(p));
            }
            enqueue({MatchTask::MatchTrip, false, id, 0, 0});
        }
    });
}

void Dispatcher::expire(int64_t trip_id, int64_t rider_id) {
    spawn("expire", [this, trip_id, rider_id]() -> Task<> {
        auto r = co_await app_.repo->transition(trip_id, TripState::Requested, TripState::Expired, Actor::System);
        if (r == TransitionResult::Ok) {
            metrics().trips_expired.fetch_add(1, std::memory_order_relaxed);
            Json::Value u;
            u["type"] = "trip_update";
            u["trip_id"] = static_cast<Json::Int64>(trip_id);
            u["state"] = "EXPIRED";
            notify_rider(rider_id, u);
        }
    });
}

// ---------------------------------------------------------------------------
// Trip lifecycle after matching (driver-driven)
// ---------------------------------------------------------------------------
void Dispatcher::on_driver_event(uint32_t idx, int64_t trip_id, TripEvent ev) {
    Driver& d = app_.drivers.at(idx);
    if (d.trip_id.load() != trip_id || d.get_state() != DriverState::OnTrip) {
        Json::Value m;
        m["type"] = "error";
        m["error"] = "not_on_this_trip";
        m["trip_id"] = static_cast<Json::Int64>(trip_id);
        send_driver(idx, m);
        return;
    }
    spawn("driver_event", [this, idx, trip_id, ev]() -> Task<> {
        Driver& d = app_.drivers.at(idx);
        std::optional<TripState> from;
        if (ev == TripEvent::Arrive) from = TripState::Matched;
        if (ev == TripEvent::Start) from = TripState::DriverArrived;
        if (ev == TripEvent::End) from = TripState::InProgress;
        if (ev == TripEvent::Cancel) {
            auto t = co_await app_.repo->get_trip(trip_id);
            if (t) from = t->state;
        }
        std::optional<TripState> to = from ? next_state(*from, ev, Actor::Driver) : std::nullopt;
        TransitionResult r = TransitionResult::Conflict;
        if (to) r = co_await app_.repo->transition(trip_id, *from, *to, Actor::Driver, 0, d.id);
        if (r != TransitionResult::Ok) {
            Json::Value m;
            m["type"] = "error";
            m["error"] = "invalid_transition";
            m["trip_id"] = static_cast<Json::Int64>(trip_id);
            send_driver(idx, m);
            co_return;
        }
        if (!is_terminal(*to)) d.trip_state.store(static_cast<uint8_t>(*to), std::memory_order_release);
        int64_t rider = d.rider_watch.load();
        Json::Value u;
        u["type"] = "trip_update";
        u["trip_id"] = static_cast<Json::Int64>(trip_id);
        u["state"] = std::string(to_string(*to));
        notify_rider(rider, u);
        if (is_terminal(*to)) {
            if (*to == TripState::Completed) metrics().trips_completed.fetch_add(1, std::memory_order_relaxed);
            if (*to == TripState::Cancelled) metrics().trips_cancelled.fetch_add(1, std::memory_order_relaxed);
            Json::Value m;
            m["type"] = *to == TripState::Completed ? "trip_completed" : "trip_cancelled";
            m["trip_id"] = static_cast<Json::Int64>(trip_id);
            release_driver(idx, trip_id, &m);
        } else {
            Json::Value ack;
            ack["type"] = "ack";
            ack["trip_id"] = static_cast<Json::Int64>(trip_id);
            ack["state"] = std::string(to_string(*to));
            send_driver(idx, ack);
        }
    });
}

void Dispatcher::on_driver_disconnected(uint32_t idx) {
    // RESERVED drivers keep their offer until it times out (they may reconnect);
    // ON_TRIP drivers keep their trip. Only IDLE drivers go offline now.
    app_.mark_driver_offline_if_idle(idx);
}

Task<Dispatcher::CancelResult> Dispatcher::cancel_by_rider(int64_t trip_id, int64_t rider_id) {
    // 1. Stop matching (if still pending) and take back any outstanding offer.
    uint32_t offered = UINT32_MAX;
    {
        auto& s = stripe(trip_id);
        std::lock_guard<std::mutex> lk(s.mu);
        auto it = s.m.find(trip_id);
        if (it != s.m.end() && it->second.rider_id == rider_id) {
            offered = it->second.offered_idx;
            set_waiting(it->second, false);  // drop it from the waiting index too
            s.m.erase(it);
        }
    }
    if (offered != UINT32_MAX) {
        Json::Value m;
        m["type"] = "offer_cancelled";
        m["trip_id"] = static_cast<Json::Int64>(trip_id);
        release_driver(offered, trip_id, &m);
    }
    // 2. Optimistic transition with retry: the state may change under us
    //    (e.g. a driver accepts at the same moment).
    for (int attempt = 0; attempt < 3; ++attempt) {
        auto t = co_await app_.repo->get_trip(trip_id);
        Json::Value err;
        if (!t) {
            err["error"] = "trip_not_found";
            co_return CancelResult{404, err};
        }
        if (t->rider_id != rider_id) {  // same answer as a missing trip: don't reveal it exists
            err["error"] = "trip_not_found";
            co_return CancelResult{404, err};
        }
        auto next = next_state(t->state, TripEvent::Cancel, Actor::Rider);
        if (!next) {
            err["error"] = "cannot_cancel";
            err["state"] = std::string(to_string(t->state));
            co_return CancelResult{409, err};
        }
        auto r = co_await app_.repo->transition(trip_id, t->state, *next, Actor::Rider);
        if (r != TransitionResult::Ok) continue;
        metrics().trips_cancelled.fetch_add(1, std::memory_order_relaxed);
        if (driver_assigned(t->state) && t->driver_id) {
            if (auto idx = app_.drivers.find(t->driver_id)) {
                Json::Value m;
                m["type"] = "trip_cancelled";
                m["trip_id"] = static_cast<Json::Int64>(trip_id);
                release_driver(*idx, trip_id, &m);
            }
        }
        t->state = TripState::Cancelled;
        Json::Value u;  // push to the rider's live connection too (other devices / app state)
        u["type"] = "trip_update";
        u["trip_id"] = static_cast<Json::Int64>(trip_id);
        u["state"] = "CANCELLED";
        notify_rider(rider_id, u);
        co_return CancelResult{200, t->to_json()};
    }
    Json::Value err;
    err["error"] = "conflict_retry";
    co_return CancelResult{409, err};
}

}  // namespace ul
