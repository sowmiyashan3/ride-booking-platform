#include "core/geo/geo_index.h"

#include <algorithm>
#include <chrono>
#include <unordered_set>

#include "core/concurrency/thread_name.h"
#include "core/observability/metrics.h"

namespace ul {

GeoIndex::GeoIndex(DriverRegistry& reg, GeoIndexConfig cfg) : reg_(reg), cfg_(cfg) {
    if (cfg_.shards < 1) cfg_.shards = 1;
    for (int i = 0; i < cfg_.shards; ++i) shards_.push_back(std::make_unique<Shard>(cfg_.queue_capacity));
}

GeoIndex::~GeoIndex() { stop(); }

void GeoIndex::start() {
    if (running_.exchange(true)) return;
    for (int i = 0; i < cfg_.shards; ++i) shards_[i]->th = std::thread([this, i] { run(i); });
}

void GeoIndex::stop() {
    if (!running_.exchange(false)) return;
    for (auto& s : shards_) {  // wake sleeping shard threads so they notice
        s->signal.fetch_add(1, std::memory_order_release);
        s->signal.notify_all();
    }
    for (auto& s : shards_)
        if (s->th.joinable()) s->th.join();
}

bool GeoIndex::submit(const LocationUpdate& u) {
    Shard& s = *shards_[shard_of(u.driver_idx)];
    if (!s.q.try_push(u)) {
        metrics().pings_backpressure.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // Wake the shard only if it is asleep. Lost-wake-up guard (same idea as the
    // matcher, DESIGN.md §7.3): we write the queue, fence, then read `sleeping`;
    // the shard writes `sleeping`, fences, then re-reads the queue. With a full
    // fence on both sides at least one of us sees the other's write.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (s.sleeping.load(std::memory_order_relaxed)) {
        s.signal.fetch_add(1, std::memory_order_release);
        s.signal.notify_one();
    }
    return true;
}

void GeoIndex::run(int shard_id) {
    set_thread_name("ul-shard-" + std::to_string(shard_id));
    auto& s = *shards_[shard_id];
    LocationUpdate u;
    while (running_.load(std::memory_order_relaxed) || s.q.size_approx() > 0) {
        if (s.q.try_pop(u)) {
            apply(u);
            continue;
        }
        // Idle. 1) Spin briefly WITHOUT system calls (a ping usually arrives within
        // microseconds under load). The first version called yield()/sleep() here:
        // the flame graph showed those syscalls burning most of the server's CPU.
        bool got = false;
        for (int i = 0; i < 256 && !got; ++i) {
#if defined(__x86_64__)
            __builtin_ia32_pause();
#endif
            got = s.q.try_pop(u);
        }
        if (got) {
            apply(u);
            continue;
        }
        // 2) Sleep on the futex until a producer wakes us.
        uint32_t sig = s.signal.load(std::memory_order_acquire);
        s.sleeping.store(true, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);  // pairs with submit()
        if (s.q.try_pop(u)) {  // re-check after announcing: a ping may have just arrived
            s.sleeping.store(false, std::memory_order_relaxed);
            apply(u);
            continue;
        }
        if (running_.load(std::memory_order_relaxed)) s.signal.wait(sig, std::memory_order_acquire);
        s.sleeping.store(false, std::memory_order_relaxed);
    }
}

void GeoIndex::move_cell(Shard& s, uint32_t idx, geo::Cell from, geo::Cell to) {
    std::unique_lock lk(s.mu);
    if (from != 0) {
        auto it = s.cells.find(from);
        if (it != s.cells.end()) {
            auto& v = it->second;
            auto pos = std::find(v.begin(), v.end(), idx);
            if (pos != v.end()) {
                *pos = v.back();  // swap-and-pop: O(1) removal
                v.pop_back();
            }
            if (v.empty()) s.cells.erase(it);
        }
    }
    if (to != 0) s.cells[to].push_back(idx);
}

void GeoIndex::apply(const LocationUpdate& u) {
    auto& s = *shards_[shard_of(u.driver_idx)];
    Driver& d = reg_.at(u.driver_idx);
    auto& m = metrics();

    switch (u.kind) {
        case LocationUpdate::SessionStart:
            // New WebSocket session: the client restarts its sequence numbers.
            d.last_ping_seq = 0;
            d.last_ping_ts_ms = 0;
            return;
        case LocationUpdate::Remove: {
            geo::Cell old = d.cell.exchange(0, std::memory_order_acq_rel);
            if (old != 0) move_cell(s, u.driver_idx, old, 0);
            return;
        }
        case LocationUpdate::Restore:
        case LocationUpdate::Ping:
            break;
    }

    if (!geo::valid_coord(u.lat, u.lng)) {
        m.pings_malformed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (u.kind == LocationUpdate::Ping) {
        // Pillar 7: sequence numbers. A delayed/duplicated ping must never move a
        // driver backwards in time.
        if (u.seq <= d.last_ping_seq) {
            m.pings_stale.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        // Security: reject teleporting drivers (GPS spoofing / garbage).
        if (d.last_ping_ts_ms > 0 && u.ts_ms > d.last_ping_ts_ms && d.has_position()) {
            Position prev = d.read_position();
            double dt = static_cast<double>(u.ts_ms - d.last_ping_ts_ms) / 1000.0;
            double dist = geo::haversine_m(prev.lat, prev.lng, u.lat, u.lng);
            if (dist / dt > cfg_.max_speed_mps && dist > 200.0) {
                m.pings_spoof_rejected.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        d.last_ping_seq = u.seq;
        d.last_ping_ts_ms = u.ts_ms;
    }

    d.write_position(u.lat, u.lng, u.ts_ms > 0 ? u.ts_ms : 1);
    geo::Cell nc = geo::cell_of(u.lat, u.lng, cfg_.resolution);
    geo::Cell oc = d.cell.load(std::memory_order_relaxed);
    bool cell_changed = nc != oc;
    if (cell_changed) {
        move_cell(s, u.driver_idx, oc, nc);
        d.cell.store(nc, std::memory_order_release);
    }

    if (u.kind == LocationUpdate::Ping) {
        d.dirty.store(true, std::memory_order_relaxed);
        m.pings_applied.fetch_add(1, std::memory_order_relaxed);
        if (u.recv_ns) m.ping_ingest_us.record((now_ns() - u.recv_ns) / 1000);
        if (hook_) hook_(u.driver_idx, u, cell_changed);
    }
}

void GeoIndex::nearby(double lat, double lng, int max_k, std::size_t want,
                      std::pmr::vector<Candidate>& out) const {
    uint64_t t0 = now_ns();
    out.clear();
    geo::Cell origin = geo::cell_of(lat, lng, cfg_.resolution);
    if (origin == 0) return;
    std::vector<geo::Cell> ring_cells;
    ring_cells.reserve(64);
    bool enough = false;  // once we have enough, search one more ring then stop
    for (int k = 0; k <= max_k; ++k) {
        geo::ring(origin, k, ring_cells);
        for (geo::Cell c : ring_cells) {
            for (auto& sp : shards_) {
                std::shared_lock lk(sp->mu);
                auto it = sp->cells.find(c);
                if (it == sp->cells.end()) continue;
                for (uint32_t idx : it->second) {
                    const Driver& d = reg_.at(idx);
                    if (d.get_state() != DriverState::Idle) continue;  // hint only; CAS decides later
                    Position p = d.read_position();
                    out.push_back({idx, geo::haversine_m(lat, lng, p.lat, p.lng)});
                }
            }
        }
        // The nearest driver can sit in ring k+1 (hexes are not circles), so
        // after reaching `want` we scan exactly one more ring.
        if (enough) break;
        if (out.size() >= want) enough = true;
    }
    std::sort(out.begin(), out.end(), [](const Candidate& a, const Candidate& b) { return a.dist_m < b.dist_m; });
    if (out.size() > want) out.resize(want);
    metrics().nearby_query_us.record((now_ns() - t0) / 1000);
}

std::size_t GeoIndex::queue_depth() const {
    std::size_t n = 0;
    for (auto& s : shards_) n += s->q.size_approx();
    return n;
}

std::size_t GeoIndex::indexed_drivers() const {
    std::size_t n = 0;
    for (auto& s : shards_) {
        std::shared_lock lk(s->mu);
        for (auto& [c, v] : s->cells) n += v.size();
    }
    return n;
}

}  // namespace ul
