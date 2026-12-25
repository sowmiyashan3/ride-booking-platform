// Crash recovery (pillar 5). Runs once at startup, before the API accepts trips.
//
// In-memory state (driver states, pending offers) is lost when the process dies.
// The database is the source of truth, so we rebuild from it:
//   * trips MATCHED / DRIVER_ARRIVED / IN_PROGRESS -> their driver is put back into
//     ON_TRIP, so a reconnecting driver can never be offered a second trip.
//   * trips REQUESTED -> offers in flight were lost; matching restarts for them.
//   * last known driver positions are loaded from Redis (warm geo index).
#include <drogon/HttpAppFramework.h>
#include <drogon/nosql/RedisClient.h>
#include <trantor/utils/Logger.h>

#include "core/observability/metrics.h"
#include "server/app.h"
#include "server/dispatcher.h"
#include "server/trip_repo.h"

using drogon::Task;

namespace ul {

void run_recovery() {
    spawn("recovery", []() -> Task<> {
        auto& a = App::get();
        uint64_t t0 = now_ns();
        int64_t active = 0, requested = 0, positions = 0;
        for (int attempt = 1;; ++attempt) {
            bool failed = false;
            try {
                auto trips = co_await a.repo->active_trips(static_cast<int>(a.cluster.self()));
                for (const auto& t : trips) {
                    if (t.state == TripState::Requested) {
                        // give drivers a few seconds to reconnect before matching again
                        a.dispatcher->resume(t, 3000);
                        ++requested;
                    } else if (t.driver_id) {
                        auto idx = a.drivers.get_or_register(t.driver_id);
                        if (!idx) continue;
                        Driver& d = a.drivers.at(*idx);
                        d.trip_id.store(t.id);
                        d.trip_state.store(static_cast<uint8_t>(t.state));
                        d.rider_watch.store(t.rider_id);
                        d.force_state(DriverState::OnTrip);
                        ++active;
                    }
                }
            } catch (const std::exception& e) {
                LOG_ERROR << "recovery: database not reachable (" << e.what() << "), retry " << attempt;
                failed = true;
            }
            if (!failed) break;
            co_await drogon::sleepCoro(drogon::app().getLoop(), 1.0);  // (co_await is not allowed inside catch)
        }

        try {
            auto redis = drogon::app().getRedisClient("default");
            auto res = co_await redis->execCommandCoro("HGETALL ul:driver_pos");
            auto arr = res.asArray();
            for (std::size_t i = 0; i + 1 < arr.size(); i += 2) {
                int64_t id = std::atoll(arr[i].asString().c_str());
                double lat, lng;
                long long ts;
                if (std::sscanf(arr[i + 1].asString().c_str(), "%lf,%lf,%lld", &lat, &lng, &ts) != 3) continue;
                auto idx = a.drivers.get_or_register(id);
                if (!idx) break;
                LocationUpdate u;
                u.driver_idx = *idx;
                u.kind = LocationUpdate::Restore;
                u.lat = lat;
                u.lng = lng;
                u.ts_ms = ts;
                while (!a.geo.submit(u)) std::this_thread::yield();
                ++positions;
            }
        } catch (const std::exception& e) {
            LOG_WARN << "recovery: could not load positions from Redis: " << e.what();
        }

        auto& m = metrics();
        m.recovered_active_trips = active;
        m.recovered_requested_trips = requested;
        m.recovered_positions = positions;
        m.recovery_ms = static_cast<int64_t>((now_ns() - t0) / 1'000'000);
        a.ready = true;
        LOG_INFO << "recovery done in " << m.recovery_ms.load() << " ms: " << active << " active trips, " << requested
                 << " trips re-queued for matching, " << positions << " driver positions restored";
    });
}

}  // namespace ul
