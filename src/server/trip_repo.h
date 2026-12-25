// All PostgreSQL access. Every method is a C++20 coroutine: the calling thread is
// never blocked while Postgres works; Drogon resumes us when the result arrives.
#pragma once

#include <drogon/orm/DbClient.h>
#include <drogon/utils/coroutine.h>
#include <json/json.h>

#include <optional>
#include <utility>
#include <string>
#include <vector>

#include "core/pricing/fare.h"
#include "core/trips/state_machine.h"

namespace ul {

struct QuoteRow {
    std::string id;
    int64_t expires_at_ms = 0;
};

struct TripRow {
    int64_t id = 0, rider_id = 0, driver_id = 0;
    TripState state = TripState::Requested;
    int version = 0;
    double pickup_lat = 0, pickup_lng = 0, dropoff_lat = 0, dropoff_lng = 0;
    int64_t fare_cents = 0;
    int surge_x100 = 100;
    std::string quote_id;
    int64_t created_ms = 0;
    int node_id = 0;  // which server owns the trip (cluster mode)
    Json::Value to_json() const;
};

enum class CreateStatus { Created, Replay, QuoteInvalid, RiderBusy };

struct CreateResult {
    CreateStatus status;
    TripRow trip;
};

enum class TransitionResult { Ok, Conflict, DriverBusy };

class TripRepo {
public:
    drogon::Task<std::optional<QuoteRow>> insert_quote(int64_t rider_id, double plat, double plng, double dlat,
                                                       double dlng, const FareEstimate& f, uint64_t surge_version,
                                                       int ttl_s);

    // Idempotent: the same idem_key always yields the same trip.
    drogon::Task<CreateResult> create_trip(const std::string& quote_id, int64_t rider_id, const std::string& idem_key,
                                           int node_id = 0);

    // Optimistic transition: succeeds only if the trip is still in `from`
    // (and, if require_driver != 0, assigned to that driver). Also appends the
    // trip_events audit row in the same statement.
    drogon::Task<TransitionResult> transition(int64_t trip_id, TripState from, TripState to, Actor actor,
                                              int64_t set_driver = 0, int64_t require_driver = 0,
                                              std::string payload = "{}");

    drogon::Task<std::optional<TripRow>> get_trip(int64_t id);
    drogon::Task<std::vector<TripRow>> active_trips(int node_id = 0);  // this node's unfinished trips
    // Cluster routing helpers.
    drogon::Task<std::optional<std::pair<double, double>>> quote_pickup(const std::string& quote_id);
    drogon::Task<std::optional<int>> driver_active_trip_node(int64_t driver_id);
    drogon::Task<Json::Value> nearby_trips(double lat, double lng, double radius_m, int limit);

private:
    static drogon::orm::DbClientPtr db();
};

}  // namespace ul
