#include "core/pricing/surge.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "core/observability/metrics.h"

namespace ul {

int raw_surge_x100(double demand, double supply, const SurgeConfig& cfg) {
    if (demand <= 0) return 100;
    double ratio = demand / std::max(supply, 1.0);
    double mult = 1.0 + cfg.slope * (ratio - 1.0);
    int x100 = static_cast<int>(std::lround(mult * 100.0));
    return std::clamp(x100, 100, cfg.cap_x100);
}

SurgeEngine::SurgeEngine(SurgeConfig cfg, EpochManager& ebr) : cfg_(cfg), ebr_(ebr) {
    current_.store(new SurgeSnapshot{}, std::memory_order_seq_cst);
}

SurgeEngine::~SurgeEngine() {
    ebr_.try_reclaim();
    delete current_.load();
}

void SurgeEngine::record_demand(geo::Cell zone, int64_t now_ms) {
    auto& st = demand_[(zone * 0x9E3779B97F4A7C15ull >> 40) % kStripes];
    std::lock_guard<std::mutex> lk(st.mu);
    st.events[zone].push_back(now_ms);
}

void SurgeEngine::recompute(const std::unordered_map<geo::Cell, int>& supply, int64_t now_ms) {
    uint64_t t0 = now_ns();
    const int64_t cutoff = now_ms - static_cast<int64_t>(cfg_.window_s) * 1000;

    // 1. Count demand per zone, evicting events older than the window.
    std::unordered_map<geo::Cell, int> demand;
    for (auto& st : demand_) {
        std::lock_guard<std::mutex> lk(st.mu);
        for (auto it = st.events.begin(); it != st.events.end();) {
            auto& dq = it->second;
            while (!dq.empty() && dq.front() < cutoff) dq.pop_front();
            if (dq.empty()) {
                it = st.events.erase(it);
            } else {
                demand[it->first] = static_cast<int>(dq.size());
                ++it;
            }
        }
    }

    // 2. Build next snapshot from the previous one (copy-on-write).
    const SurgeSnapshot* prev = current_.load(std::memory_order_seq_cst);
    auto* next = new SurgeSnapshot{};
    next->version = prev->version + 1;

    std::vector<geo::Cell> zones;
    for (auto& [z, _] : demand) zones.push_back(z);
    for (auto& [z, _] : smoothed_)
        if (!demand.count(z)) zones.push_back(z);

    for (geo::Cell z : zones) {
        auto sit = supply.find(z);
        double sup = sit == supply.end() ? 0.0 : sit->second;
        auto dit = demand.find(z);
        double dem = dit == demand.end() ? 0.0 : dit->second;
        double raw = raw_surge_x100(dem, sup, cfg_);

        double& sm = smoothed_.try_emplace(z, 100.0).first->second;
        sm = sm + cfg_.alpha * (raw - sm);

        int rounded = static_cast<int>(std::lround(sm / cfg_.step_x100)) * cfg_.step_x100;
        rounded = std::clamp(rounded, 100, cfg_.cap_x100);

        auto pit = prev->mult_x100.find(z);
        int published = pit == prev->mult_x100.end() ? 100 : pit->second;
        if (std::abs(rounded - published) >= cfg_.hysteresis_x100) published = rounded;

        if (published > 100) next->mult_x100[z] = published;
        if (dem == 0 && sm < 101.0) smoothed_.erase(z);  // fully decayed: forget the zone
    }

    // 3. Publish atomically; free the old snapshot once no reader can see it.
    const SurgeSnapshot* old = current_.exchange(next, std::memory_order_seq_cst);
    ebr_.retire([old] { delete old; });
    ebr_.try_reclaim();

    metrics().surge_recomputes.fetch_add(1, std::memory_order_relaxed);
    metrics().surge_recompute_us.record((now_ns() - t0) / 1000);
}

SurgeEngine::Reading SurgeEngine::lookup(geo::Cell zone) const {
    auto guard = ebr_.pin();
    const SurgeSnapshot* s = current_.load(std::memory_order_seq_cst);
    auto it = s->mult_x100.find(zone);
    return {s->version, it == s->mult_x100.end() ? 100 : it->second};
}

SurgeSnapshot SurgeEngine::snapshot_copy() const {
    auto guard = ebr_.pin();
    return *current_.load(std::memory_order_seq_cst);
}

}  // namespace ul
