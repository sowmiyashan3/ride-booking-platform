// REST API.
//
//   POST /v1/quotes                 price a ride (fare locked for quote_ttl_s)
//   POST /v1/trips                  book with a quote  (header: Idempotency-Key)
//   GET  /v1/trips/{id}             trip status
//   POST /v1/trips/{id}/cancel      rider cancels
//   GET  /v1/nearby/trips           PostGIS radius query over trips (analytics)
//   GET  /v1/drivers/{id}           live driver state (debug)
//   GET  /v1/surge                  current surge zones
//   GET  /v1/stats   GET /metrics   GET /health
#include <drogon/HttpAppFramework.h>

#include <cmath>
#include <cstdio>

#include <drogon/HttpResponse.h>
#include <trantor/utils/Logger.h>

#include "core/geo/geo.h"
#include "core/trips/state_machine.h"
#include "core/observability/metrics.h"
#include "server/app.h"
#include "server/auth.h"
#include "server/dispatcher.h"
#include "server/trip_repo.h"

using namespace drogon;

namespace ul {

namespace {

HttpResponsePtr json_resp(HttpStatusCode code, const Json::Value& body) {
    auto r = HttpResponse::newHttpJsonResponse(body);
    r->setStatusCode(code);
    return r;
}

HttpResponsePtr error_resp(HttpStatusCode code, const std::string& err, const std::string& detail = "") {
    Json::Value j;
    j["error"] = err;
    if (!detail.empty()) j["detail"] = detail;
    return json_resp(code, j);
}

bool read_point(const Json::Value& j, const char* key, double& lat, double& lng) {
    if (!j.isMember(key) || !j[key].isObject()) return false;
    if (!j[key]["lat"].isNumeric() || !j[key]["lng"].isNumeric()) return false;
    lat = j[key]["lat"].asDouble();
    lng = j[key]["lng"].asDouble();
    return geo::valid_coord(lat, lng);
}

// Which rider is this request acting for?
//   rider token: the token's rider (a different "rider_id" in the body is refused)
//   admin token: the body's "rider_id" (admins may act on behalf of riders)
//   driver token: never
std::optional<int64_t> rider_for(const Caller& c, int64_t body_rider, HttpResponsePtr& err) {
    if (c.is(auth::Role::Rider)) {
        if (body_rider != 0 && body_rider != c.id) {
            err = forbidden("token_is_for_another_rider");
            return std::nullopt;
        }
        return c.id;
    }
    if (c.is(auth::Role::Admin)) {
        if (body_rider <= 0) {
            err = error_resp(k400BadRequest, "rider_id required");
            return std::nullopt;
        }
        return body_rider;
    }
    err = forbidden("riders_only");
    return std::nullopt;
}

struct Timer {
    Histogram& h;
    uint64_t t0 = now_ns();
    ~Timer() { h.record((now_ns() - t0) / 1000); }
};

}  // namespace

void register_http_routes() {
    auto& app = drogon::app();

    app.registerHandler("/health", [](const HttpRequestPtr&, std::function<void(const HttpResponsePtr&)>&& cb) {
        Json::Value j;
        j["status"] = "ok";
        j["ready"] = App::get().ready.load();
        j["trace_backend"] = App::get().archiver ? App::get().archiver->backend() : "disabled";
        cb(json_resp(k200OK, j));
    });

    app.registerHandler("/metrics", [](const HttpRequestPtr&, std::function<void(const HttpResponsePtr&)>&& cb) {
        auto r = HttpResponse::newHttpResponse();
        r->setContentTypeString("text/plain; version=0.0.4");
        r->setBody(metrics().render_prometheus());
        cb(r);
    });

    // Debug/benchmark helper: zero the latency histograms so the next /v1/stats covers
    // only the period since this call (the soak test calls it once a minute).
    app.registerHandler(
        "/v1/stats/reset",
        [](const HttpRequestPtr& req, std::function<void(const HttpResponsePtr&)>&& cb) {
            HttpResponsePtr err;
            auto who = authenticate(req, err);
            if (!who) return cb(err);
            if (!who->is(auth::Role::Admin)) return cb(forbidden("admin_only"));
            metrics().reset_histograms();
            Json::Value j;
            j["reset"] = true;
            cb(json_resp(k200OK, j));
        },
        {Post});

    app.registerHandler("/v1/stats", [](const HttpRequestPtr&, std::function<void(const HttpResponsePtr&)>&& cb) {
        auto r = HttpResponse::newHttpResponse();
        r->setContentTypeCode(CT_APPLICATION_JSON);
        r->setBody(metrics().render_json());
        cb(r);
    });

    register_auth_routes();  // /v1/auth/* (server/auth_api.cpp)

    // Which node owns this point? (clients can route directly instead of following 307s)
    app.registerHandler("/v1/cluster/owner", [](const HttpRequestPtr& req, std::function<void(const HttpResponsePtr&)>&& cb) {
        auto& cl = App::get().cluster;
        double lat = std::atof(req->getParameter("lat").c_str()), lng = std::atof(req->getParameter("lng").c_str());
        if (!geo::valid_coord(lat, lng)) return cb(error_resp(k400BadRequest, "need lat, lng"));
        Json::Value j;
        uint32_t o = cl.owner(lat, lng);
        j["node"] = static_cast<Json::UInt>(o);
        j["url"] = cl.url(o);
        j["self"] = static_cast<Json::UInt>(cl.self());
        j["nodes"] = static_cast<Json::UInt>(cl.size());
        j["shard_resolution"] = cl.map().resolution();
        cb(json_resp(k200OK, j));
    });

    // ---- quotes ------------------------------------------------------------
    app.registerHandler(
        "/v1/quotes",
        [](HttpRequestPtr req) -> Task<HttpResponsePtr> {
            Timer timer{metrics().http_quote_us};
            auto& a = App::get();
            if (!a.ready) co_return error_resp(k503ServiceUnavailable, "recovering");
            HttpResponsePtr err;
            auto who = authenticate(req, err);
            if (!who) co_return err;
            auto body = req->getJsonObject();
            if (!body) co_return error_resp(k400BadRequest, "invalid_json");
            auto rider = rider_for(*who, (*body).get("rider_id", 0).asInt64(), err);
            if (!rider) co_return err;
            int64_t rider_id = *rider;
            double plat, plng, dlat, dlng;
            if (!read_point(*body, "pickup", plat, plng) || !read_point(*body, "dropoff", dlat, dlng))
                co_return error_resp(k400BadRequest, "invalid_request", "need pickup{lat,lng} and dropoff{lat,lng}");
            // Cluster: priced (surge) and matched by the node that owns the pickup area.
            if (!a.cluster.owns(plat, plng)) co_return a.cluster.redirect(a.cluster.owner(plat, plng), req);

            geo::Cell zone = geo::cell_of(plat, plng, a.cfg.surge.resolution);
            a.surge.record_demand(zone, wall_ms());  // a price request is a demand signal
            auto surge = a.surge.lookup(zone);       // lock-free snapshot read
            FareEstimate fare = estimate_fare(a.cfg.fare, geo::haversine_m(plat, plng, dlat, dlng), surge.mult_x100);

            auto q = co_await a.repo->insert_quote(rider_id, plat, plng, dlat, dlng, fare, surge.version,
                                                    a.cfg.quote_ttl_s);
            if (!q) {
                metrics().quotes_rejected.fetch_add(1, std::memory_order_relaxed);
                co_return error_resp(k422UnprocessableEntity, "outside_service_area");
            }
            metrics().quotes_created.fetch_add(1, std::memory_order_relaxed);
            Json::Value j;
            j["quote_id"] = q->id;
            j["fare_cents"] = static_cast<Json::Int64>(fare.fare_cents);
            j["currency"] = "USD";
            j["surge_multiplier"] = fare.surge_x100 / 100.0;
            j["surge_version"] = static_cast<Json::UInt64>(surge.version);
            j["distance_m"] = static_cast<Json::Int64>(fare.distance_m);
            j["duration_s"] = static_cast<Json::Int64>(fare.duration_s);
            j["expires_at_ms"] = static_cast<Json::Int64>(q->expires_at_ms);
            co_return json_resp(k201Created, j);
        },
        {Post});

    // ---- trips -------------------------------------------------------------
    app.registerHandler(
        "/v1/trips",
        [](HttpRequestPtr req) -> Task<HttpResponsePtr> {
            Timer timer{metrics().http_trip_create_us};
            uint64_t created_ns = now_ns();
            auto& a = App::get();
            if (!a.ready) co_return error_resp(k503ServiceUnavailable, "recovering");
            HttpResponsePtr err;
            auto who = authenticate(req, err);
            if (!who) co_return err;
            auto body = req->getJsonObject();
            if (!body) co_return error_resp(k400BadRequest, "invalid_json");
            auto rider = rider_for(*who, (*body).get("rider_id", 0).asInt64(), err);
            if (!rider) co_return err;
            int64_t rider_id = *rider;
            std::string quote_id = (*body).get("quote_id", "").asString();
            std::string key = req->getHeader("Idempotency-Key");
            if (quote_id.empty()) co_return error_resp(k400BadRequest, "need quote_id");
            if (key.empty() || key.size() > 128) co_return error_resp(k400BadRequest, "Idempotency-Key header required");
            std::string scoped = std::to_string(rider_id) + ":" + key;

            // Fast path for retries: answered from memory, no database round trip.
            if (auto cached = a.idem_cache.get(scoped)) {
                metrics().trips_idempotent_replays.fetch_add(1, std::memory_order_relaxed);
                auto r = HttpResponse::newHttpResponse();
                r->setContentTypeCode(CT_APPLICATION_JSON);
                r->addHeader("Idempotent-Replay", "true");
                r->setBody(*cached);
                co_return r;
            }

            if (a.cluster.enabled()) {  // only the pickup area's node may book (and then match) the trip
                auto pickup = co_await a.repo->quote_pickup(quote_id);
                if (pickup && !a.cluster.owns(pickup->first, pickup->second))
                    co_return a.cluster.redirect(a.cluster.owner(pickup->first, pickup->second), req);
            }
            auto res = co_await a.repo->create_trip(quote_id, rider_id, scoped, static_cast<int>(a.cluster.self()));
            switch (res.status) {
                case CreateStatus::QuoteInvalid:
                    co_return error_resp(k422UnprocessableEntity, "quote_invalid_or_expired");
                case CreateStatus::RiderBusy:
                    co_return error_resp(k409Conflict, "rider_has_active_trip");
                case CreateStatus::Replay: {
                    metrics().trips_idempotent_replays.fetch_add(1, std::memory_order_relaxed);
                    auto r = json_resp(k200OK, res.trip.to_json());
                    r->addHeader("Idempotent-Replay", "true");
                    co_return r;
                }
                case CreateStatus::Created:
                    break;
            }
            metrics().trips_created.fetch_add(1, std::memory_order_relaxed);
            Json::Value j = res.trip.to_json();
            a.idem_cache.put(scoped, to_json_string(j));
            a.dispatcher->start(res.trip, created_ns);  // matching starts now, asynchronously
            co_return json_resp(k201Created, j);
        },
        {Post});

    app.registerHandler(
        "/v1/trips/{id}",
        [](HttpRequestPtr req, int64_t id) -> Task<HttpResponsePtr> {
            HttpResponsePtr err;
            auto who = authenticate(req, err);
            if (!who) co_return err;
            auto t = co_await App::get().repo->get_trip(id);
            // Someone else's trip answers exactly like a missing one: don't reveal it exists.
            bool allowed = t && (who->is(auth::Role::Admin) ||
                                 (who->is(auth::Role::Rider) && t->rider_id == who->id) ||
                                 (who->is(auth::Role::Driver) && t->driver_id == who->id));
            if (!allowed) co_return error_resp(k404NotFound, "trip_not_found");
            co_return json_resp(k200OK, t->to_json());
        },
        {Get});

    app.registerHandler(
        "/v1/trips/{id}/cancel",
        [](HttpRequestPtr req, int64_t id) -> Task<HttpResponsePtr> {
            HttpResponsePtr err;
            auto who = authenticate(req, err);
            if (!who) co_return err;
            auto body = req->getJsonObject();
            auto rider = rider_for(*who, body ? (*body).get("rider_id", 0).asInt64() : 0, err);
            if (!rider) co_return err;
            auto& cl = App::get().cluster;
            if (cl.enabled()) {  // the trip's own node holds its matching state
                auto t = co_await App::get().repo->get_trip(id);
                if (t && t->node_id != static_cast<int>(cl.self()) && t->node_id < static_cast<int>(cl.size()))
                    co_return cl.redirect(static_cast<uint32_t>(t->node_id), req);
            }
            auto r = co_await App::get().dispatcher->cancel_by_rider(id, *rider);
            co_return json_resp(static_cast<HttpStatusCode>(r.http_status), r.body);
        },
        {Post});

    app.registerHandler(
        "/v1/nearby/trips",
        [](HttpRequestPtr req) -> Task<HttpResponsePtr> {
            HttpResponsePtr err;
            auto who = authenticate(req, err);
            if (!who) co_return err;
            if (!who->is(auth::Role::Admin)) co_return forbidden("admin_only");
            double lat = std::atof(req->getParameter("lat").c_str());
            double lng = std::atof(req->getParameter("lng").c_str());
            double radius = req->getParameter("radius_m").empty() ? 1000 : std::atof(req->getParameter("radius_m").c_str());
            if (!geo::valid_coord(lat, lng) || radius <= 0 || radius > 50000)
                co_return error_resp(k400BadRequest, "need lat, lng, radius_m (<= 50000)");
            auto arr = co_await App::get().repo->nearby_trips(lat, lng, radius, 50);
            Json::Value j;
            j["trips"] = arr;
            co_return json_resp(k200OK, j);
        },
        {Get});

    app.registerHandler(
        "/v1/drivers/{id}",
        [](const HttpRequestPtr& req, std::function<void(const HttpResponsePtr&)>&& cb, int64_t id) {
            HttpResponsePtr err;
            auto who = authenticate(req, err);
            if (!who) return cb(err);
            if (!who->is(auth::Role::Admin) && !(who->is(auth::Role::Driver) && who->id == id))
                return cb(forbidden("admin_or_self_only"));
            auto& a = App::get();
            auto idx = a.drivers.find(id);
            if (!idx) return cb(error_resp(k404NotFound, "driver_not_found"));
            const Driver& d = a.drivers.at(*idx);
            Position p = d.read_position();
            Json::Value j;
            j["driver_id"] = static_cast<Json::Int64>(id);
            j["state"] = std::string(to_string(d.get_state()));
            j["connected"] = d.connected.load();
            j["trip_id"] = static_cast<Json::Int64>(d.trip_id.load());
            j["lat"] = p.lat;
            j["lng"] = p.lng;
            j["ts_ms"] = static_cast<Json::Int64>(p.ts_ms);
            j["h3_cell"] = std::to_string(d.cell.load());
            cb(json_resp(k200OK, j));
        },
        {Get});

    // Live map demo (web/map.html). One JSON document per call, built by hand with
    // snprintf: with 10,000 drivers this is ~350 KB and must stay cheap.
    //   drivers: [id, lat, lng, s]  s = 1 idle, 2 offer pending, 3 to pickup, 4 at pickup, 5 on trip
    //   trips:   [trip_id, lat, lng, waiting, age_s]   (still being matched)
    //   surge:   [{m: multiplier, b: [[lat, lng], ...] hexagon boundary}]
    // Short URLs for the web apps (static files in web/; /app is the React build in web/react/).
    for (auto [path, page] : {std::pair{"/", "/index.html"}, std::pair{"/map", "/map.html"},
                              std::pair{"/rider", "/rider.html"}, std::pair{"/driver", "/driver.html"},
                              std::pair{"/app", "/react/index.html"}}) {
        std::string target = page;
        app.registerHandler(path, [target](const HttpRequestPtr&, std::function<void(const HttpResponsePtr&)>&& cb) {
            cb(HttpResponse::newRedirectionResponse(target));
        });
    }
    app.registerHandler("/v1/map/snapshot", [](const HttpRequestPtr&, std::function<void(const HttpResponsePtr&)>&& cb) {
        auto& a = App::get();
        if (!a.cfg.map_demo_enabled) return cb(error_resp(k404NotFound, "map_demo_disabled"));
        std::string out;
        out.reserve(64 + a.drivers.size() * 40);
        char buf[160];
        int len = std::snprintf(buf, sizeof buf, "{\"t\":%lld,\"drivers\":[", static_cast<long long>(wall_ms()));
        out.append(buf, static_cast<std::size_t>(len));
        uint32_t n = a.drivers.size();
        bool first = true;
        for (uint32_t i = 0; i < n; ++i) {
            const Driver& d = a.drivers.at(i);
            if (!d.connected.load(std::memory_order_relaxed) || !d.has_position()) continue;
            int s = 0;
            switch (d.get_state()) {
                case DriverState::Idle: s = 1; break;
                case DriverState::Reserved: s = 2; break;
                case DriverState::OnTrip: {
                    uint8_t ts = d.trip_state.load(std::memory_order_relaxed);
                    s = ts == static_cast<uint8_t>(TripState::InProgress)      ? 5
                        : ts == static_cast<uint8_t>(TripState::DriverArrived) ? 4
                                                                               : 3;
                    break;
                }
                case DriverState::Offline: continue;
            }
            Position p = d.read_position();
            len = std::snprintf(buf, sizeof buf, "%s[%lld,%.5f,%.5f,%d]", first ? "" : ",",
                                static_cast<long long>(d.id), p.lat, p.lng, s);
            out.append(buf, static_cast<std::size_t>(len));
            first = false;
        }
        out += "],\"trips\":";
        a.dispatcher->append_pending_json(out, 5000);
        out += ",\"surge\":[";
        auto snap = a.surge.snapshot_copy();
        first = true;
        for (auto& [cell, mult] : snap.mult_x100) {
            CellBoundary cbd;
            if (cellToBoundary(cell, &cbd) != E_SUCCESS) continue;
            len = std::snprintf(buf, sizeof buf, "%s{\"m\":%.1f,\"b\":[", first ? "" : ",", mult / 100.0);
            out.append(buf, static_cast<std::size_t>(len));
            for (int v = 0; v < cbd.numVerts; ++v) {
                len = std::snprintf(buf, sizeof buf, "%s[%.5f,%.5f]", v ? "," : "", radsToDegs(cbd.verts[v].lat),
                                    radsToDegs(cbd.verts[v].lng));
                out.append(buf, static_cast<std::size_t>(len));
            }
            out += "]}";
            first = false;
        }
        auto& m = metrics();
        auto ping = m.ping_ingest_us.summary();
        auto offer = m.match_dispatch_us.summary();
        len = std::snprintf(buf, sizeof buf,
                            "],\"stats\":{\"pings\":%llu,\"matched\":%llu,\"completed\":%llu,\"expired\":%llu,"
                            "\"double\":%llu,\"ping_p99_us\":%llu,\"offer_p50_us\":%llu}}",
                            (unsigned long long)m.pings_applied.load(), (unsigned long long)m.trips_matched.load(),
                            (unsigned long long)m.trips_completed.load(), (unsigned long long)m.trips_expired.load(),
                            (unsigned long long)m.double_assign_violations.load(), (unsigned long long)ping.p99,
                            (unsigned long long)offer.p50);
        out.append(buf, static_cast<std::size_t>(len));
        auto r = HttpResponse::newHttpResponse();
        r->setContentTypeCode(CT_APPLICATION_JSON);
        r->addHeader("Cache-Control", "no-store");
        r->setBody(std::move(out));
        cb(r);
    });

    // Settings the web apps need before they draw anything (public, no secrets).
    app.registerHandler("/v1/app/config", [](const HttpRequestPtr&, std::function<void(const HttpResponsePtr&)>&& cb) {
        auto& a = App::get();
        Json::Value j;
        double clat = a.cfg.map_center_lat, clng = a.cfg.map_center_lng;
        if (!a.roads.empty()) {  // centre on the road network the server actually has
            double s, w, n, e;
            a.roads.bounds(s, w, n, e);
            clat = (s + n) / 2;
            clng = (w + e) / 2;
            j["bounds"] = Json::arrayValue;
            j["bounds"].append(s), j["bounds"].append(w), j["bounds"].append(n), j["bounds"].append(e);
        }
        j["center"] = Json::arrayValue;
        j["center"].append(clat);
        j["center"].append(clng);
        j["road_routes"] = !a.roads.empty();
        j["auth_enabled"] = a.cfg.auth_enabled;
        j["dev_tokens"] = a.cfg.dev_tokens_enabled;
        cb(json_resp(k200OK, j));
    });

    // The fastest road route between two points, as a polyline that follows the streets
    // (for drawing in the apps; the driver app also drives along it). Any signed-in user.
    app.registerHandler("/v1/route", [](const HttpRequestPtr& req, std::function<void(const HttpResponsePtr&)>&& cb) {
        HttpResponsePtr err;
        if (!authenticate(req, err)) return cb(err);
        auto& a = App::get();
        if (a.roads.empty()) return cb(error_resp(k404NotFound, "no_road_graph", "server has no road_graph configured"));
        double flat = 0, flng = 0, tlat = 0, tlng = 0;
        if (std::sscanf(req->getParameter("from").c_str(), "%lf,%lf", &flat, &flng) != 2 ||
            std::sscanf(req->getParameter("to").c_str(), "%lf,%lf", &tlat, &tlng) != 2 || !geo::valid_coord(flat, flng) ||
            !geo::valid_coord(tlat, tlng))
            return cb(error_resp(k400BadRequest, "invalid_request", "need from=lat,lng and to=lat,lng"));
        if (geo::haversine_m(flat, flng, tlat, tlng) > 50000)
            return cb(error_resp(k400BadRequest, "too_far", "routes are limited to 50 km"));
        uint64_t t0 = now_ns();
        auto r = a.roads.route({flat, flng}, {tlat, tlng});
        metrics().route_query_us.record((now_ns() - t0) / 1000);
        if (!r.found) return cb(error_resp(k404NotFound, "no_route", "no road route between these points"));
        Json::Value j;
        j["seconds"] = std::round(r.seconds);
        j["meters"] = std::round(r.meters);
        Json::Value pts(Json::arrayValue);
        for (auto& p : r.points) {
            Json::Value q(Json::arrayValue);
            q.append(std::round(p.lat * 1e6) / 1e6);
            q.append(std::round(p.lng * 1e6) / 1e6);
            pts.append(q);
        }
        j["points"] = pts;
        cb(json_resp(k200OK, j));
    });

    app.registerHandler("/v1/surge", [](const HttpRequestPtr&, std::function<void(const HttpResponsePtr&)>&& cb) {
        auto snap = App::get().surge.snapshot_copy();
        Json::Value j;
        j["version"] = static_cast<Json::UInt64>(snap.version);
        Json::Value zones(Json::arrayValue);
        for (auto& [cell, m] : snap.mult_x100) {
            Json::Value z;
            double lat, lng;
            geo::cell_center(cell, lat, lng);
            z["h3_cell"] = std::to_string(cell);
            z["center"]["lat"] = lat;
            z["center"]["lng"] = lng;
            z["multiplier"] = m / 100.0;
            zones.append(z);
        }
        j["zones"] = zones;
        cb(json_resp(k200OK, j));
    });
}

}  // namespace ul
