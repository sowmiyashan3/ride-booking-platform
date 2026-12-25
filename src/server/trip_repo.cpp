#include "server/trip_repo.h"

#include <drogon/HttpAppFramework.h>
#include <drogon/orm/Exception.h>

#include "core/observability/metrics.h"

using drogon::Task;
using drogon::orm::Row;

namespace ul {

namespace {

// Columns every trip query selects, in this order (see row_to_trip).
constexpr const char* kTripCols =
    "id, rider_id, COALESCE(driver_id, 0) AS driver_id, state, version, "
    "ST_Y(pickup::geometry) AS plat, ST_X(pickup::geometry) AS plng, "
    "ST_Y(dropoff::geometry) AS dlat, ST_X(dropoff::geometry) AS dlng, "
    "fare_cents, surge_x100, quote_id::text AS quote_id, "
    "(extract(epoch from created_at) * 1000)::bigint AS created_ms, node_id";

// Classify a database error by SQLSTATE. (Drogon 1.8's Postgres driver throws a
// generic SqlError instead of the typed UniqueViolation, so we check the code.)
std::string sql_state(const drogon::orm::DrogonDbException& e) {
    if (auto* se = dynamic_cast<const drogon::orm::SqlError*>(&e.base())) {
        if (!se->sqlState().empty()) return se->sqlState();
    }
    std::string w = e.base().what();
    if (w.find("duplicate key") != std::string::npos) return "23505";
    if (w.find("invalid input syntax") != std::string::npos) return "22P02";
    return "";
}
bool is_unique_violation(const drogon::orm::DrogonDbException& e) { return sql_state(e) == "23505"; }
bool is_bad_input(const drogon::orm::DrogonDbException& e) { return sql_state(e).rfind("22", 0) == 0; }

TripRow row_to_trip(const Row& r) {
    TripRow t;
    t.id = r["id"].as<int64_t>();
    t.rider_id = r["rider_id"].as<int64_t>();
    t.driver_id = r["driver_id"].as<int64_t>();
    t.state = trip_state_from(r["state"].as<std::string>()).value_or(TripState::Requested);
    t.version = r["version"].as<int>();
    t.pickup_lat = r["plat"].as<double>();
    t.pickup_lng = r["plng"].as<double>();
    t.dropoff_lat = r["dlat"].as<double>();
    t.dropoff_lng = r["dlng"].as<double>();
    t.fare_cents = r["fare_cents"].as<int64_t>();
    t.surge_x100 = r["surge_x100"].as<int>();
    t.quote_id = r["quote_id"].as<std::string>();
    t.created_ms = r["created_ms"].as<int64_t>();
    t.node_id = r["node_id"].as<int>();
    return t;
}

}  // namespace

Json::Value TripRow::to_json() const {
    Json::Value j;
    j["trip_id"] = static_cast<Json::Int64>(id);
    j["rider_id"] = static_cast<Json::Int64>(rider_id);
    j["node"] = node_id;
    if (driver_id) j["driver_id"] = static_cast<Json::Int64>(driver_id);
    j["state"] = std::string(to_string(state));
    j["version"] = version;
    j["pickup"]["lat"] = pickup_lat;
    j["pickup"]["lng"] = pickup_lng;
    j["dropoff"]["lat"] = dropoff_lat;
    j["dropoff"]["lng"] = dropoff_lng;
    j["fare_cents"] = static_cast<Json::Int64>(fare_cents);
    j["surge_multiplier"] = surge_x100 / 100.0;
    j["quote_id"] = quote_id;
    j["created_at_ms"] = static_cast<Json::Int64>(created_ms);
    return j;
}

drogon::orm::DbClientPtr TripRepo::db() { return drogon::app().getDbClient("default"); }

Task<std::optional<QuoteRow>> TripRepo::insert_quote(int64_t rider_id, double plat, double plng, double dlat,
                                                     double dlng, const FareEstimate& f, uint64_t surge_version,
                                                     int ttl_s) {
    // PostGIS on the (cold) quote path: is the pickup inside a service area?
    // One round trip: the INSERT only happens if the polygon covers the point.
    auto r = co_await db()->execSqlCoro(
        "INSERT INTO fare_quotes (rider_id, pickup, dropoff, distance_m, duration_s, fare_cents, surge_x100, "
        "                         surge_version, expires_at) "
        "SELECT $1::bigint, "
        "       ST_SetSRID(ST_MakePoint($3::float8, $2::float8), 4326)::geography, "
        "       ST_SetSRID(ST_MakePoint($5::float8, $4::float8), 4326)::geography, "
        "       $6::int, $7::int, $8::bigint, $9::int, $10::bigint, now() + make_interval(secs => $11::int) "
        "WHERE EXISTS (SELECT 1 FROM service_areas "
        "              WHERE ST_Covers(area, ST_SetSRID(ST_MakePoint($3::float8, $2::float8), 4326)::geography)) "
        "RETURNING id::text, (extract(epoch from expires_at) * 1000)::bigint AS exp_ms",
        rider_id, plat, plng, dlat, dlng, static_cast<int>(f.distance_m), static_cast<int>(f.duration_s),
        f.fare_cents, f.surge_x100, static_cast<int64_t>(surge_version), ttl_s);
    if (r.empty()) co_return std::nullopt;
    co_return QuoteRow{r[0]["id"].as<std::string>(), r[0]["exp_ms"].as<int64_t>()};
}

Task<CreateResult> TripRepo::create_trip(const std::string& quote_id, int64_t rider_id, const std::string& idem_key,
                                         int node_id) {
    bool rider_busy = false;
    try {
        // Insert the trip and its first audit event atomically. ON CONFLICT makes a
        // retried request (same Idempotency-Key) a no-op instead of a second trip.
        auto r = co_await db()->execSqlCoro(
            std::string("WITH q AS ("
                        "  SELECT * FROM fare_quotes "
                        "  WHERE id = $1::uuid AND rider_id = $2::bigint AND expires_at > now()), "
                        "t AS ("
                        "  INSERT INTO trips (rider_id, state, pickup, dropoff, quote_id, fare_cents, surge_x100, "
                        "                     idempotency_key, node_id) "
                        "  SELECT rider_id, 'REQUESTED', pickup, dropoff, id, fare_cents, surge_x100, $3, $4::integer FROM q "
                        "  ON CONFLICT (idempotency_key) DO NOTHING "
                        "  RETURNING *), "
                        "e AS ("
                        "  INSERT INTO trip_events (trip_id, seq, from_state, to_state, actor) "
                        "  SELECT id, 1, NULL, 'REQUESTED', 'rider' FROM t) "
                        "SELECT ") +
                kTripCols + " FROM t",
            quote_id, rider_id, idem_key, node_id);
        if (!r.empty()) co_return CreateResult{CreateStatus::Created, row_to_trip(r[0])};
    } catch (const drogon::orm::DrogonDbException& e) {
        if (is_unique_violation(e)) {
            // Partial unique index: a rider can only have one active trip. (Or: two
            // identical retries raced and the loser hit this index first; checked below.)
            rider_busy = true;
        } else if (is_bad_input(e)) {
            co_return CreateResult{CreateStatus::QuoteInvalid, {}};  // e.g. malformed uuid
        } else {
            throw;
        }
    }
    // Nothing inserted: a replay of an earlier request, a busy rider, or a bad/expired quote.
    auto existing = co_await db()->execSqlCoro(
        std::string("SELECT ") + kTripCols + " FROM trips WHERE idempotency_key = $1", idem_key);
    if (!existing.empty()) {
        auto t = row_to_trip(existing[0]);
        if (t.rider_id == rider_id) co_return CreateResult{CreateStatus::Replay, t};
    }
    co_return CreateResult{rider_busy ? CreateStatus::RiderBusy : CreateStatus::QuoteInvalid, {}};
}

Task<TransitionResult> TripRepo::transition(int64_t trip_id, TripState from, TripState to, Actor actor,
                                            int64_t set_driver, int64_t require_driver, std::string payload) {
    uint64_t t0 = now_ns();
    try {
        // Compare-and-set in SQL: "WHERE state = from" is the optimistic lock.
        // version is bumped and the audit row uses it as its sequence number.
        auto r = co_await db()->execSqlCoro(
            "WITH u AS ("
            "  UPDATE trips SET state = $3, version = version + 1, updated_at = now(), "
            "    driver_id = COALESCE(NULLIF($4::bigint, 0), driver_id), "
            "    matched_at = CASE WHEN $3 = 'MATCHED' THEN now() ELSE matched_at END, "
            "    started_at = CASE WHEN $3 = 'IN_PROGRESS' THEN now() ELSE started_at END, "
            "    ended_at = CASE WHEN $3 IN ('COMPLETED', 'CANCELLED', 'EXPIRED') THEN now() ELSE ended_at END "
            "  WHERE id = $1::bigint AND state = $2 AND ($5::bigint = 0 OR driver_id = $5::bigint) "
            "  RETURNING id, version) "
            "INSERT INTO trip_events (trip_id, seq, from_state, to_state, actor, payload) "
            "SELECT id, version, $2, $3, $6, $7::jsonb FROM u RETURNING seq",
            trip_id, std::string(to_string(from)), std::string(to_string(to)), set_driver, require_driver,
            std::string(to_string(actor)), payload);
        metrics().db_transition_us.record((now_ns() - t0) / 1000);
        if (r.empty()) {
            metrics().state_conflicts.fetch_add(1, std::memory_order_relaxed);
            co_return TransitionResult::Conflict;
        }
        co_return TransitionResult::Ok;
    } catch (const drogon::orm::DrogonDbException& e) {
        if (!is_unique_violation(e)) throw;
        // one_active_trip_per_driver index fired: the database refused to give a
        // driver two active trips. Our in-memory CAS should make this impossible.
        metrics().double_assign_violations.fetch_add(1, std::memory_order_relaxed);
        co_return TransitionResult::DriverBusy;
    }
}

Task<std::optional<TripRow>> TripRepo::get_trip(int64_t id) {
    auto r = co_await db()->execSqlCoro(std::string("SELECT ") + kTripCols + " FROM trips WHERE id = $1::bigint", id);
    if (r.empty()) co_return std::nullopt;
    co_return row_to_trip(r[0]);
}

Task<std::vector<TripRow>> TripRepo::active_trips(int node_id) {
    auto r = co_await db()->execSqlCoro(std::string("SELECT ") + kTripCols +
                                        " FROM trips WHERE state IN ('REQUESTED', 'MATCHED', 'DRIVER_ARRIVED', "
                                        "'IN_PROGRESS') AND node_id = $1::integer ORDER BY id",
                                        node_id);
    std::vector<TripRow> out;
    out.reserve(r.size());
    for (const auto& row : r) out.push_back(row_to_trip(row));
    co_return out;
}

Task<std::optional<std::pair<double, double>>> TripRepo::quote_pickup(const std::string& quote_id) {
    try {
        auto r = co_await db()->execSqlCoro(
            "SELECT ST_Y(pickup::geometry) AS lat, ST_X(pickup::geometry) AS lng FROM fare_quotes WHERE id = $1::uuid",
            quote_id);
        if (r.empty()) co_return std::nullopt;
        co_return std::make_pair(r[0]["lat"].as<double>(), r[0]["lng"].as<double>());
    } catch (const drogon::orm::DrogonDbException& e) {
        if (is_bad_input(e)) co_return std::nullopt;
        throw;
    }
}

Task<std::optional<int>> TripRepo::driver_active_trip_node(int64_t driver_id) {
    auto r = co_await db()->execSqlCoro(
        "SELECT node_id FROM trips WHERE driver_id = $1 AND state IN ('MATCHED', 'DRIVER_ARRIVED', 'IN_PROGRESS')",
        driver_id);
    if (r.empty()) co_return std::nullopt;
    co_return r[0]["node_id"].as<int>();
}

Task<Json::Value> TripRepo::nearby_trips(double lat, double lng, double radius_m, int limit) {
    // Uses the GiST index on trips.pickup (ST_DWithin on geography = meters).
    auto r = co_await db()->execSqlCoro(
        "SELECT id, state, ST_Y(pickup::geometry) AS lat, ST_X(pickup::geometry) AS lng, "
        "       ST_Distance(pickup, ST_SetSRID(ST_MakePoint($2::float8, $1::float8), 4326)::geography) AS dist_m "
        "FROM trips "
        "WHERE ST_DWithin(pickup, ST_SetSRID(ST_MakePoint($2::float8, $1::float8), 4326)::geography, $3::float8) "
        "ORDER BY dist_m LIMIT $4::int",
        lat, lng, radius_m, limit);
    Json::Value arr(Json::arrayValue);
    for (const auto& row : r) {
        Json::Value j;
        j["trip_id"] = static_cast<Json::Int64>(row["id"].as<int64_t>());
        j["state"] = row["state"].as<std::string>();
        j["lat"] = row["lat"].as<double>();
        j["lng"] = row["lng"].as<double>();
        j["distance_m"] = row["dist_m"].as<double>();
        arr.append(j);
    }
    co_return arr;
}

}  // namespace ul
