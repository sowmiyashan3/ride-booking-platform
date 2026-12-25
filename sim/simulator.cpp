// uberlite_sim: load generator that pretends to be thousands of drivers and riders.
//
//   ./uberlite_sim --drivers 5000 --riders 2000 --trip-rate 30 --duration 60
//
// Drivers: open a WebSocket each, send a binary GPS ping every second, accept
//          most offers, then drive the trip: arrived -> start -> end.
// Riders:  open a WebSocket each (to receive trip updates), and at Poisson-random
//          times ask for a quote and book a trip with an Idempotency-Key. Some
//          retry the booking (must return the same trip) and some cancel.
//
// Client-side measurements (what a user would feel):
//   quote latency, booking latency, booking -> MATCHED push latency,
//   plus correctness checks: double offers to a busy driver, idempotency.
#include <drogon/HttpClient.h>
#include <drogon/WebSocketClient.h>
#include <json/json.h>
#include <sys/resource.h>
#include <trantor/net/EventLoopThreadPool.h>
#include <trantor/utils/Logger.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <mutex>
#include <random>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <vector>

#include "core/auth/jwt.h"
#include "core/cluster/shard_map.h"
#include "core/geo/geo.h"
#include "core/geo/road_graph.h"
#include "core/observability/histogram.h"
#include "core/observability/metrics.h"

using namespace drogon;
using ul::Histogram;

namespace {

struct Opts {
    std::string host = "127.0.0.1";
    uint16_t port = 8080;
    bool tls = false;        // https:// and wss:// (--tls)
    bool insecure = false;   // skip certificate checks (--insecure; otherwise set SSL_CERT_FILE to the dev CA)
    int drivers = 2000;
    int riders = 1000;
    double trip_rate = 20;  // new trip requests per second
    int duration_s = 60;
    int drain_s = 20;       // after duration: stop new trips, let open ones finish
    int threads = 4;
    double ping_hz = 1.0;
    double accept_prob = 0.9;
    double retry_prob = 0.05;   // re-send the same booking (idempotency check)
    double cancel_prob = 0.03;  // rider cancels shortly after booking
    double pickup_s = 4, ride_s = 8;
    double pickup_speed = 0;  // m/s; > 0: pickup time = distance / speed (so shorter pickups matter)
    double center_lat = 32.7800, center_lng = -96.8000;
    std::string nodes;              // --nodes 127.0.0.1:8080,127.0.0.1:8081 (cluster)
    int shard_res = 6;              // --shard-res (must match the servers' cluster.shard_resolution)
    std::string roads;              // --roads data/roads.bin: place people on streets, time pickups by road
    double pickup_time_scale = 1;   // --pickup-time-scale 0.25: a 4-minute drive takes 1 simulated minute
    // --hotspot LAT,LNG,KM,SHARE: SHARE of all trips start within KM of that point (a busy
    // downtown), while drivers are spread evenly: scarce there, plentiful elsewhere.
    double hot_lat = 0, hot_lng = 0, hot_km = 0, hot_share = 0;
    double radius_km = 8;
    int burst = 0;            // every burst_every_s, this many riders book at (almost) the same spot at once
    double burst_every_s = 5;
    double burst_radius_m = 150;
    int ramp_s = 0;  // 0 = auto
    std::string report = "sim_report.json";
    // The simulator mints tokens itself with the server's secret, standing in for a
    // login service. Must match "jwt_secret" in the server config (or UL_JWT_SECRET).
    std::string jwt_secret = "change-me-dev-secret-0123456789abcdef";
    bool auth = true;
};

struct Stats {
    std::atomic<uint64_t> ws_drivers_connected{0}, ws_riders_connected{0}, ws_connect_failed{0}, reconnects{0};
    std::atomic<uint64_t> pings_sent{0};
    std::atomic<uint64_t> offers{0}, accepts{0}, declines{0}, offers_expired{0};
    std::atomic<uint64_t> double_offer_violations{0};
    std::atomic<uint64_t> trips_requested{0}, trips_booked{0}, trips_matched{0}, trips_completed{0};
    std::atomic<uint64_t> trips_cancelled{0}, trips_expired{0};
    std::atomic<uint64_t> quote_errors{0}, book_errors{0}, rider_starved{0};
    std::atomic<uint64_t> handoffs{0};
    std::atomic<uint64_t> idem_ok{0}, idem_bad{0}, burst_trips{0}, stale_commands{0}, trips_resumed{0}, resume_repeats{0};
    Histogram quote_us, book_us, match_push_us;
    Histogram pickup_drive_s;  // real road time of every pickup (before time scaling)
    Histogram pickup_drive_hot_s, pickup_drive_rest_s;     // split by hotspot / elsewhere
    Histogram match_push_hot_us, match_push_rest_us;       // booking -> MATCHED, split the same way
    Histogram pickup_crow_m;   // straight-line distance of every pickup
};
Stats S;
Opts O;

// Cluster (--nodes host:port,host:port,...): the simulator routes like a smart client,
// using the same shard map as the servers: drivers connect to the node that owns
// their area, quotes/bookings go to the owner of the pickup, rider sockets are spread
// over all nodes (pushes reach them through the servers' Redis relay).
struct Endpoint {
    std::string host;
    uint16_t port;
};
std::vector<Endpoint> g_nodes;
ul::ShardMap g_map;
std::vector<std::vector<HttpClientPtr>> g_http;  // per node

uint32_t node_for(double lat, double lng) { return g_map.owner_of(lat, lng); }

HttpClientPtr make_http(trantor::EventLoop* loop, uint32_t node = 0) {
    const Endpoint& e = g_nodes[node];
    return HttpClient::newHttpClient(e.host, e.port, O.tls, loop, false, !O.insecure);
}
WebSocketClientPtr make_ws(trantor::EventLoop* loop, uint32_t node = 0) {
    const Endpoint& e = g_nodes[node];
    return WebSocketClient::newWebSocketClient(e.host, e.port, O.tls, loop, false, !O.insecure);
}

std::string token_for(ul::auth::Role role, int64_t id) {
    int64_t now = ul::wall_ms() / 1000;
    return ul::auth::sign({id, role, now, now + 7 * 86400, ""}, O.jwt_secret);
}

thread_local std::mt19937_64 rng{std::random_device{}()};
double urand(double a, double b) { return std::uniform_real_distribution<double>(a, b)(rng); }

ul::RoadGraph g_roads;  // optional

bool in_hotspot(double lat, double lng) {
    return O.hot_share > 0 && ul::geo::haversine_m(lat, lng, O.hot_lat, O.hot_lng) <= O.hot_km * 1000 * 1.05;
}

// A uniformly random point within max_km; with a road graph, moved onto the nearest
// street corner (people stand on streets, not in canals).
void random_point(double clat, double clng, double max_km, double& lat, double& lng) {
    for (int attempt = 0; attempt < 20; ++attempt) {
        double r = max_km * 1000 * std::sqrt(urand(0, 1)), th = urand(0, 2 * M_PI);
        lat = clat + (r * std::cos(th)) / 111195.0;
        lng = clng + (r * std::sin(th)) / (111195.0 * std::cos(clat * M_PI / 180));
        if (g_roads.empty()) return;
        double off = 0;
        uint32_t n = g_roads.nearest_node(lat, lng, &off);
        if (n == UINT32_MAX || off > 300) continue;  // nowhere near a road: draw again
        auto p = g_roads.node_pos(n);
        lat = p.lat;
        lng = p.lng;
        return;
    }
}

std::string json_str(const Json::Value& v) {
    Json::StreamWriterBuilder b;
    b["indentation"] = "";
    return Json::writeString(b, v);
}
bool parse_json(const std::string& s, Json::Value& out) {
    Json::CharReaderBuilder rb;
    std::unique_ptr<Json::CharReader> r(rb.newCharReader());
    std::string errs;
    return r->parse(s.data(), s.data() + s.size(), &out, &errs);
}

// ---------------------------------------------------------------------------
// Driver
// ---------------------------------------------------------------------------
struct SimDriver : std::enable_shared_from_this<SimDriver> {
    enum Phase { Idle, Offered, ToPickup, AtPickup, OnTrip, Recovering };
    int64_t id;
    trantor::EventLoop* loop;
    WebSocketClientPtr ws;
    bool connected = false;
    double lat = 0, lng = 0, tlat = 0, tlng = 0, dlat = 0, dlng = 0;
    double speed = 5;  // m/s
    // With a road graph the car drives along the road route (every bend), never in a
    // straight line through buildings: `path` is the polyline still ahead of it.
    std::vector<ul::GeoPoint> path;
    std::size_t path_i = 0;

    // Plan a drive to (to_lat, to_lng) taking about `secs` seconds.
    void drive_to(double to_lat, double to_lng, double secs) {
        path.clear();
        path_i = 0;
        double meters = ul::geo::haversine_m(lat, lng, to_lat, to_lng);
        if (!g_roads.empty()) {
            auto r = g_roads.route({lat, lng}, {to_lat, to_lng}, 7200);
            if (r.found) {
                path = std::move(r.points);
                meters = r.meters + ul::geo::haversine_m(lat, lng, path.front().lat, path.front().lng);
            }
        }
        path.push_back({to_lat, to_lng});
        speed = std::clamp(meters / std::max(1.0, secs), 3.0, 60.0);
    }
    uint64_t seq = 0;
    Phase phase = Idle;
    int64_t trip_id = 0;
    int recover_step = 0;  // after a server restart: probe arrived -> start -> end
    bool ticking = false;
    bool reconnect_pending = false;
    uint64_t gen = 0;  // connection attempt number: callbacks from older attempts are ignored
    uint32_t node = 0;  // which server this driver is connected to
    int64_t last_resumed_trip = 0;

    void schedule_reconnect() {
        if (reconnect_pending) return;  // never run two reconnect loops for one driver
        reconnect_pending = true;
        auto self = shared_from_this();
        loop->runAfter(urand(1.0, 3.0), [self] {
            self->reconnect_pending = false;
            self->connect();
        });
    }

    WebSocketConnectionPtr conn() const {
        if (!connected || !ws) return nullptr;
        auto c = ws->getConnection();
        return c && c->connected() ? c : nullptr;
    }
    void send_text(const Json::Value& v) {
        if (auto c = conn()) c->send(json_str(v));
    }
    void send_event(const char* type, int64_t trip) {
        Json::Value m;
        m["type"] = type;
        m["trip_id"] = static_cast<Json::Int64>(trip);
        send_text(m);
    }

    void tick() {
        auto c = conn();
        if (!c) return;
        double dt = 1.0 / O.ping_hz;
        if ((phase == ToPickup || phase == OnTrip) && path.empty()) path.push_back({tlat, tlng});
        if (phase != ToPickup && phase != OnTrip && path_i >= path.size()) {  // idle cruising
            if (!g_roads.empty()) {  // drive slowly to a random street corner nearby, along the roads
                double nlat, nlng;
                random_point(lat, lng, 0.8, nlat, nlng);
                drive_to(nlat, nlng, ul::geo::haversine_m(lat, lng, nlat, nlng) / 6.0);
            } else {
                lat += urand(-1, 1) * 3 * dt / 111195.0;
                lng += urand(-1, 1) * 3 * dt / 93000.0;
            }
        }
        double step = speed * dt;  // follow the polyline
        while (step > 0 && path_i < path.size()) {
            const auto& p = path[path_i];
            double d = ul::geo::haversine_m(lat, lng, p.lat, p.lng);
            if (d <= step) {
                lat = p.lat;
                lng = p.lng;
                step -= d;
                ++path_i;
            } else {
                lat += (p.lat - lat) * step / d;
                lng += (p.lng - lng) * step / d;
                step = 0;
            }
        }
        uint8_t buf[32];
        uint64_t s = ++seq;
        int64_t ts = ul::wall_ms();
        std::memcpy(buf, &s, 8);
        std::memcpy(buf + 8, &lat, 8);
        std::memcpy(buf + 16, &lng, 8);
        std::memcpy(buf + 24, &ts, 8);
        c->send(reinterpret_cast<const char*>(buf), 32, WebSocketMessageType::Binary);
        S.pings_sent.fetch_add(1, std::memory_order_relaxed);
    }

    void on_message(const std::string& msg) {
        Json::Value j;
        if (!parse_json(msg, j)) return;
        std::string t = j.get("type", "").asString();
        int64_t trip = j.get("trip_id", 0).asInt64();
        auto self = shared_from_this();
        if (t == "handoff") {  // cluster: this area belongs to another node: go there now
            uint32_t n = j.get("node", 0).asUInt();
            if (n < g_nodes.size()) {
                S.handoffs++;
                node = n;
                connect();
            }
            return;
        }
        if (t == "offer") {
            S.offers++;
            if (phase != Idle) {  // server offered a trip to a busy driver: must never happen
                S.double_offer_violations++;
                send_event("decline", trip);
                return;
            }
            if (urand(0, 1) < O.accept_prob) {
                phase = Offered;
                trip_id = trip;
                tlat = j["pickup"]["lat"].asDouble();
                tlng = j["pickup"]["lng"].asDouble();
                dlat = j["dropoff"]["lat"].asDouble();
                dlng = j["dropoff"]["lng"].asDouble();
                loop->runAfter(urand(0.05, 0.3), [self, trip] {  // human reaction time
                    if (self->trip_id == trip && self->phase == Offered) {
                        S.accepts++;
                        self->send_event("accept", trip);
                    }
                });
            } else {
                S.declines++;
                send_event("decline", trip);
            }
        } else if (t == "trip_assigned" && trip == trip_id) {
            phase = ToPickup;
            double dist = ul::geo::haversine_m(lat, lng, tlat, tlng);
            double secs = O.pickup_speed > 0 ? std::max(1.0, dist / O.pickup_speed) : O.pickup_s;
            if (!g_roads.empty()) {  // the pickup takes as long as the real drive (scaled)
                double road = g_roads.time_between({lat, lng}, {tlat, tlng}, 7200);
                if (road < 0) road = dist / 5.0;  // unreachable on the graph: crawl there
                S.pickup_drive_s.record(static_cast<uint64_t>(road));
                (in_hotspot(tlat, tlng) ? S.pickup_drive_hot_s : S.pickup_drive_rest_s).record(static_cast<uint64_t>(road));
                S.pickup_crow_m.record(static_cast<uint64_t>(dist));
                secs = std::max(1.0, road * O.pickup_time_scale);
            }
            drive_to(tlat, tlng, secs);
            loop->runAfter(secs, [self, trip] {
                if (self->trip_id == trip && self->phase == ToPickup) self->send_event("arrived", trip);
            });
        } else if (t == "ack" && trip == trip_id) {
            std::string st = j.get("state", "").asString();
            if (st == "DRIVER_ARRIVED") {
                phase = AtPickup;  // (also the normal path out of Recovering)
                loop->runAfter(1.0, [self, trip] {
                    if (self->trip_id == trip && self->phase == AtPickup) self->send_event("start", trip);
                });
            } else if (st == "IN_PROGRESS") {
                phase = OnTrip;
                if (dlat == 0 && dlng == 0) {  // recovered trip: we never saw the dropoff
                    dlat = lat;
                    dlng = lng;
                }
                tlat = dlat;
                tlng = dlng;
                double ride = O.ride_s;
                if (!g_roads.empty()) {  // the ride takes the real drive time (scaled like pickups)
                    double road = g_roads.time_between({lat, lng}, {tlat, tlng}, 7200);
                    if (road > 0) ride = std::max(3.0, road * O.pickup_time_scale);
                }
                drive_to(tlat, tlng, ride);
                loop->runAfter(ride, [self, trip] {
                    if (self->trip_id == trip && self->phase == OnTrip) self->send_event("end", trip);
                });
            }
        } else if (t == "error" && j.get("error", "").asString() == "invalid_transition" && phase != Recovering) {
            // A duplicate or stale command (e.g. a timer from before a reconnect fired
            // as well): the server already moved on. Keep following the trip.
            S.stale_commands++;
        } else if (t == "error" && phase == Recovering && trip == trip_id) {
            // Older server without trip_state: probe the next step.
            static const char* steps[] = {"arrived", "start", "end"};
            if (++recover_step < 3) {
                send_event(steps[recover_step], trip);
            } else {
                phase = Idle;
                trip_id = 0;
            }
        } else if (t == "trip_completed" || t == "trip_cancelled" || t == "offer_cancelled" ||
                   t == "offer_expired" || (t == "error" && trip == trip_id)) {
            if (t == "offer_expired") S.offers_expired++;
            if (trip == trip_id || trip_id == 0) {
                phase = Idle;
                trip_id = 0;
                speed = 5;
                path.clear();
                path_i = 0;
            }
        } else if (t == "welcome") {
            std::string st = j.get("state", "").asString();
            if (st == "ON_TRIP" && j.isMember("trip_id")) {
                // Server crashed and recovered our trip from the database: resume it at
                // the step the server tells us.
                trip_id = j["trip_id"].asInt64();
                int64_t trip = trip_id;
                std::string ts = j.get("trip_state", "").asString();
                if (trip != last_resumed_trip) {
                    S.trips_resumed++;
                    last_resumed_trip = trip;
                } else {
                    S.resume_repeats++;  // same trip resumed again (driver reconnected twice)
                }
                if (ts == "MATCHED") {
                    phase = ToPickup;
                    loop->runAfter(O.pickup_s / 2, [self, trip] {
                        if (self->trip_id == trip && self->phase == ToPickup) self->send_event("arrived", trip);
                    });
                } else if (ts == "DRIVER_ARRIVED") {
                    phase = AtPickup;
                    loop->runAfter(1.0, [self, trip] {
                        if (self->trip_id == trip && self->phase == AtPickup) self->send_event("start", trip);
                    });
                } else if (ts == "IN_PROGRESS") {
                    phase = OnTrip;
                    loop->runAfter(O.ride_s / 2, [self, trip] {
                        if (self->trip_id == trip && self->phase == OnTrip) self->send_event("end", trip);
                    });
                } else {  // older server: no trip_state, probe arrived -> start -> end
                    phase = Recovering;
                    recover_step = 0;
                    send_event("arrived", trip_id);
                }
            } else if (phase != Idle && st == "IDLE") {
                phase = Idle;  // our old offer/trip did not survive
                trip_id = 0;
            }
        }
    }

    void connect() {
        uint64_t my = ++gen;
        if (connected) S.ws_drivers_connected--;  // replacing a live connection (handoff)
        connected = false;
        ws = make_ws(loop, node);
        auto self = shared_from_this();
        ws->setMessageHandler([self, my](std::string&& m, const WebSocketClientPtr&, const WebSocketMessageType& t) {
            if (my == self->gen && t == WebSocketMessageType::Text) self->on_message(m);
        });
        ws->setConnectionClosedHandler([self, my](const WebSocketClientPtr&) {
            if (my != self->gen) return;  // an old, replaced connection
            if (self->connected) {
                S.ws_drivers_connected--;
                S.reconnects++;
            }
            self->connected = false;
            self->schedule_reconnect();  // server restart: come back
        });
        auto req = HttpRequest::newHttpRequest();
        req->setPath("/ws/driver");
        if (O.auth) req->setParameter("token", token_for(ul::auth::Role::Driver, id));
        else req->setParameter("driver_id", std::to_string(id));
        ws->connectToServer(req, [self, my](ReqResult r, const HttpResponsePtr&, const WebSocketClientPtr&) {
            if (my != self->gen) return;
            if (r != ReqResult::Ok) {
                S.ws_connect_failed++;
                self->schedule_reconnect();
                return;
            }
            self->connected = true;
            self->seq = 0;  // new session: sequence restarts
            S.ws_drivers_connected++;
            if (self->ticking) return;
            self->ticking = true;
            double period = 1.0 / O.ping_hz;
            self->loop->runAfter(urand(0, period), [self, period] {  // spread pings over the second
                self->tick();
                self->loop->runEvery(period, [self] { self->tick(); });
            });
        });
    }
};

// ---------------------------------------------------------------------------
// Riders
// ---------------------------------------------------------------------------
struct RiderState {
    int64_t trip_id = 0;
    uint64_t booked_ns = 0;
    bool matched = false;
    bool hot = false;  // pickup in the --hotspot
};
std::mutex g_rider_mu;
std::vector<int64_t> g_free_riders;
std::unordered_map<int64_t, RiderState> g_rider_state;

void free_rider(int64_t rider) {
    std::lock_guard<std::mutex> lk(g_rider_mu);
    g_rider_state.erase(rider);
    g_free_riders.push_back(rider);
}

void on_rider_message(int64_t rider, const std::string& msg) {
    Json::Value j;
    if (!parse_json(msg, j) || j.get("type", "").asString() != "trip_update") return;
    std::string st = j.get("state", "").asString();
    int64_t trip = j.get("trip_id", 0).asInt64();
    bool terminal = false;
    {
        std::lock_guard<std::mutex> lk(g_rider_mu);
        auto it = g_rider_state.find(rider);
        if (it == g_rider_state.end() || (it->second.trip_id && it->second.trip_id != trip)) return;
        if (st == "MATCHED" && !it->second.matched) {
            it->second.matched = true;
            S.trips_matched++;
            if (it->second.booked_ns) {
                uint64_t us = (ul::now_ns() - it->second.booked_ns) / 1000;
                S.match_push_us.record(us);
                if (O.hot_share > 0) (it->second.hot ? S.match_push_hot_us : S.match_push_rest_us).record(us);
            }
        }
        terminal = st == "COMPLETED" || st == "CANCELLED" || st == "EXPIRED";
    }
    if (st == "COMPLETED") S.trips_completed++;
    if (st == "CANCELLED") S.trips_cancelled++;
    if (st == "EXPIRED") S.trips_expired++;
    if (terminal) free_rider(rider);
}

std::string random_key() {
    char b[40];
    std::snprintf(b, sizeof b, "%016llx%016llx", (unsigned long long)rng(), (unsigned long long)rng());
    return b;
}

HttpRequestPtr json_post(const std::string& path, const Json::Value& body, int64_t as_rider = 0) {
    auto req = HttpRequest::newHttpRequest();
    req->setMethod(Post);
    req->setPath(path);
    req->setContentTypeCode(CT_APPLICATION_JSON);
    req->setBody(json_str(body));
    if (O.auth && as_rider > 0) req->addHeader("Authorization", "Bearer " + token_for(ul::auth::Role::Rider, as_rider));
    return req;
}

// pickup_lat/lng != 0: pick up within `pickup_radius_m` of that point (burst mode)
void request_trip(const HttpClientPtr& any_http, double pickup_lat = 0, double pickup_lng = 0, double pickup_radius_m = 0) {
    int64_t rider;
    {
        std::lock_guard<std::mutex> lk(g_rider_mu);
        if (g_free_riders.empty()) {
            S.rider_starved++;
            return;
        }
        std::uniform_int_distribution<size_t> pick(0, g_free_riders.size() - 1);
        size_t i = pick(rng);
        rider = g_free_riders[i];
        g_free_riders[i] = g_free_riders.back();
        g_free_riders.pop_back();
        g_rider_state[rider] = RiderState{};
    }
    S.trips_requested++;
    double plat, plng, dlat, dlng;
    if (pickup_lat != 0) {
        random_point(pickup_lat, pickup_lng, pickup_radius_m / 1000.0, plat, plng);
        S.burst_trips++;
    } else if (O.hot_share > 0 && urand(0, 1) < O.hot_share) {
        random_point(O.hot_lat, O.hot_lng, O.hot_km, plat, plng);
    } else {
        random_point(O.center_lat, O.center_lng, O.radius_km, plat, plng);
    }
    if (O.hot_share > 0) {
        std::lock_guard<std::mutex> lk(g_rider_mu);
        g_rider_state[rider].hot = in_hotspot(plat, plng);
    }
    random_point(plat, plng, 6, dlat, dlng);
    HttpClientPtr http = any_http;  // cluster: talk to the node that owns the pickup
    if (g_map.clustered()) {
        auto& pool = g_http[node_for(plat, plng)];
        http = pool[static_cast<size_t>(urand(0, static_cast<double>(pool.size()))) % pool.size()];
    }
    Json::Value q;
    q["rider_id"] = static_cast<Json::Int64>(rider);
    q["pickup"]["lat"] = plat;
    q["pickup"]["lng"] = plng;
    q["dropoff"]["lat"] = dlat;
    q["dropoff"]["lng"] = dlng;
    uint64_t t0 = ul::now_ns();
    http->sendRequest(json_post("/v1/quotes", q, rider), [http, rider, t0](ReqResult r, const HttpResponsePtr& resp) {
        S.quote_us.record((ul::now_ns() - t0) / 1000);
        if (r != ReqResult::Ok || resp->statusCode() != k201Created) {
            S.quote_errors++;
            free_rider(rider);
            return;
        }
        Json::Value qj;
        parse_json(std::string(resp->body()), qj);
        Json::Value b;
        b["rider_id"] = static_cast<Json::Int64>(rider);
        b["quote_id"] = qj["quote_id"];
        std::string key = random_key();
        auto req = json_post("/v1/trips", b, rider);
        req->addHeader("Idempotency-Key", key);
        uint64_t t1 = ul::now_ns();
        {
            std::lock_guard<std::mutex> lk(g_rider_mu);
            g_rider_state[rider].booked_ns = t1;
        }
        http->sendRequest(req, [http, rider, t1, b, key](ReqResult r2, const HttpResponsePtr& resp2) {
            S.book_us.record((ul::now_ns() - t1) / 1000);
            if (r2 != ReqResult::Ok || resp2->statusCode() != k201Created) {
                S.book_errors++;
                free_rider(rider);
                return;
            }
            S.trips_booked++;
            Json::Value tj;
            parse_json(std::string(resp2->body()), tj);
            int64_t trip = tj["trip_id"].asInt64();
            {
                std::lock_guard<std::mutex> lk(g_rider_mu);
                auto it = g_rider_state.find(rider);
                if (it != g_rider_state.end()) it->second.trip_id = trip;
            }
            if (urand(0, 1) < O.retry_prob) {  // network hiccup: client retries the same booking
                auto again = json_post("/v1/trips", b, rider);
                again->addHeader("Idempotency-Key", key);
                http->sendRequest(again, [trip](ReqResult r3, const HttpResponsePtr& resp3) {
                    Json::Value rj;
                    if (r3 == ReqResult::Ok && resp3->statusCode() == k200OK && parse_json(std::string(resp3->body()), rj) &&
                        rj["trip_id"].asInt64() == trip)
                        S.idem_ok++;
                    else
                        S.idem_bad++;
                });
            }
            if (urand(0, 1) < O.cancel_prob) {
                http->getLoop()->runAfter(urand(0.2, 2.0), [http, rider, trip] {
                    Json::Value c;
                    c["rider_id"] = static_cast<Json::Int64>(rider);
                    http->sendRequest(json_post("/v1/trips/" + std::to_string(trip) + "/cancel", c, rider),
                                      [](ReqResult, const HttpResponsePtr&) {});
                });
            }
        });
    });
}

void print_hist(const char* name, const Histogram& h, double div, const char* unit) {
    auto s = h.summary();
    std::printf("  %-34s n=%-7llu p50=%8.2f%s p90=%8.2f%s p99=%8.2f%s max=%8.2f%s\n", name,
                (unsigned long long)s.count, s.p50 / div, unit, s.p90 / div, unit, s.p99 / div, unit, s.max / div, unit);
}

Json::Value hist_json(const Histogram& h, double div) {
    auto s = h.summary();
    Json::Value j;
    j["count"] = static_cast<Json::UInt64>(s.count);
    j["p50"] = s.p50 / div;
    j["p90"] = s.p90 / div;
    j["p99"] = s.p99 / div;
    j["p999"] = s.p999 / div;
    j["max"] = s.max / div;
    return j;
}

void parse_args(int argc, char** argv) {
    for (int i = 1; i + 1 < argc; i += 2) {
        std::string k = argv[i], v = argv[i + 1];
        if (k == "--host") O.host = v;
        else if (k == "--port") O.port = static_cast<uint16_t>(std::stoi(v));
        else if (k == "--tls") O.tls = v != "off" && v != "0";
        else if (k == "--insecure") O.insecure = v != "off" && v != "0";
        else if (k == "--drivers") O.drivers = std::stoi(v);
        else if (k == "--riders") O.riders = std::stoi(v);
        else if (k == "--trip-rate") O.trip_rate = std::stod(v);
        else if (k == "--duration") O.duration_s = std::stoi(v);
        else if (k == "--drain") O.drain_s = std::stoi(v);
        else if (k == "--threads") O.threads = std::stoi(v);
        else if (k == "--ping-hz") O.ping_hz = std::stod(v);
        else if (k == "--accept-prob") O.accept_prob = std::stod(v);
        else if (k == "--retry-prob") O.retry_prob = std::stod(v);
        else if (k == "--cancel-prob") O.cancel_prob = std::stod(v);
        else if (k == "--pickup-s") O.pickup_s = std::stod(v);
        else if (k == "--ride-s") O.ride_s = std::stod(v);
        else if (k == "--roads") O.roads = v;
        else if (k == "--nodes") O.nodes = v;
        else if (k == "--shard-res") O.shard_res = std::stoi(v);
        else if (k == "--pickup-time-scale") O.pickup_time_scale = std::stod(v);
        else if (k == "--hotspot")
            std::sscanf(v.c_str(), "%lf,%lf,%lf,%lf", &O.hot_lat, &O.hot_lng, &O.hot_km, &O.hot_share);
        else if (k == "--center") std::sscanf(v.c_str(), "%lf,%lf", &O.center_lat, &O.center_lng);
        else if (k == "--pickup-speed") O.pickup_speed = std::min(55.0, std::stod(v));  // stay under the spoof check
        else if (k == "--radius-km") O.radius_km = std::stod(v);
        else if (k == "--burst") O.burst = std::stoi(v);
        else if (k == "--burst-every") O.burst_every_s = std::stod(v);
        else if (k == "--burst-radius-m") O.burst_radius_m = std::stod(v);
        else if (k == "--ramp-s") O.ramp_s = std::stoi(v);
        else if (k == "--report") O.report = v;
        else if (k == "--jwt-secret") O.jwt_secret = v;
        else if (k == "--auth") O.auth = (v != "off" && v != "0" && v != "false");
        else {
            std::fprintf(stderr, "unknown option %s\n", k.c_str());
            std::exit(2);
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);  // line-buffered progress output (must come before any output)
    parse_args(argc, argv);
    if (O.nodes.empty()) {
        g_nodes.push_back({O.host, O.port});
    } else {
        std::stringstream ss(O.nodes);
        std::string part;
        while (std::getline(ss, part, ',')) {
            auto colon = part.rfind(':');
            g_nodes.push_back({part.substr(0, colon), static_cast<uint16_t>(std::stoi(part.substr(colon + 1)))});
        }
        O.host = g_nodes[0].host;
        O.port = g_nodes[0].port;
    }
    g_map = ul::ShardMap(static_cast<uint32_t>(g_nodes.size()), O.shard_res);
    if (g_map.clustered()) std::printf("cluster: %zu nodes, shards at H3 res %d\n", g_nodes.size(), O.shard_res);
    if (!O.roads.empty()) {
        std::string err;
        if (!g_roads.load(O.roads, &err)) {
            std::fprintf(stderr, "%s\n", err.c_str());
            return 1;
        }
        std::printf("road graph: %u nodes; pickups take road time x %.2f\n", g_roads.node_count(), O.pickup_time_scale);
    }

    // Every simulated driver/rider is one socket = one file descriptor. Linux's
    // default soft limit (1024) is too low: raise it to the hard limit.
    rlimit rl{};
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
        rl.rlim_cur = rl.rlim_max;
        setrlimit(RLIMIT_NOFILE, &rl);
        getrlimit(RLIMIT_NOFILE, &rl);
        auto needed = static_cast<rlim_t>(O.drivers + O.riders + 256);
        if (rl.rlim_cur < needed) {
            std::fprintf(stderr,
                         "open-file limit is %llu but this run needs ~%llu sockets.\n"
                         "Raise it with:  ulimit -n %llu   (or lower --drivers/--riders)\n",
                         (unsigned long long)rl.rlim_cur, (unsigned long long)needed, (unsigned long long)needed);
            return 1;
        }
    }
    trantor::Logger::setLogLevel(trantor::Logger::kWarn);
    std::printf("uberlite_sim: %d drivers, %d riders, %.1f trips/s for %ds (+%ds drain) against %s:%u\n", O.drivers,
                O.riders, O.trip_rate, O.duration_s, O.drain_s, O.host.c_str(), O.port);

    trantor::EventLoopThreadPool pool(static_cast<size_t>(O.threads), "sim");
    pool.start();

    // HTTP clients: several per loop so requests don't queue behind each other.
    std::vector<HttpClientPtr> http;
    for (int i = 0; i < O.threads * 4; ++i)
        http.push_back(make_http(pool.getNextLoop()));
    g_http.resize(g_nodes.size());
    for (uint32_t n = 0; n < g_nodes.size(); ++n)
        for (int i = 0; i < O.threads * 4; ++i) g_http[n].push_back(n == 0 ? http[static_cast<size_t>(i)] : make_http(pool.getNextLoop(), n));

    // Riders connect first (so they never miss their MATCHED push). They reconnect
    // if the server restarts.
    std::vector<WebSocketClientPtr> rider_ws(static_cast<size_t>(O.riders) + 1);
    std::vector<char> rider_reconnect_pending(static_cast<size_t>(O.riders) + 1, 0);  // per rider, its own loop only
    std::function<void(int, trantor::EventLoop*)> connect_rider;
    auto schedule_rider = [&](int r, trantor::EventLoop* loop) {
        if (rider_reconnect_pending[static_cast<size_t>(r)]) return;
        rider_reconnect_pending[static_cast<size_t>(r)] = 1;
        loop->runAfter(urand(1.0, 3.0), [&, r, loop] {
            rider_reconnect_pending[static_cast<size_t>(r)] = 0;
            connect_rider(r, loop);
        });
    };
    connect_rider = [&](int r, trantor::EventLoop* loop) {
        auto ws = make_ws(loop, static_cast<uint32_t>(r) % static_cast<uint32_t>(g_nodes.size()));
        ws->setMessageHandler([r](std::string&& m, const WebSocketClientPtr&, const WebSocketMessageType&) {
            on_rider_message(r, m);
        });
        ws->setConnectionClosedHandler([r, loop, &schedule_rider](const WebSocketClientPtr&) { schedule_rider(r, loop); });
        auto req = HttpRequest::newHttpRequest();
        req->setPath("/ws/rider");
        if (O.auth) req->setParameter("token", token_for(ul::auth::Role::Rider, r));
        else req->setParameter("rider_id", std::to_string(r));
        ws->connectToServer(req, [r, loop, &schedule_rider](ReqResult res, const HttpResponsePtr&, const WebSocketClientPtr&) {
            if (res == ReqResult::Ok) {
                S.ws_riders_connected++;
            } else {
                S.ws_connect_failed++;
                schedule_rider(r, loop);
            }
        });
        rider_ws[static_cast<size_t>(r)] = ws;  // keep the client alive (we are on rider r's loop)
    };
    for (int r = 1; r <= O.riders; ++r) {
        g_free_riders.push_back(r);
        auto* loop = pool.getNextLoop();
        loop->queueInLoop([&connect_rider, r, loop] { connect_rider(r, loop); });
        if (r % 500 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    // Drivers connect in a ramp (thousands of simultaneous handshakes = SYN flood).
    int ramp_s = O.ramp_s > 0 ? O.ramp_s : std::max(1, O.drivers / 1000);
    std::vector<std::shared_ptr<SimDriver>> drivers;
    for (int i = 0; i < O.drivers; ++i) {
        auto d = std::make_shared<SimDriver>();
        d->id = i + 1;
        d->loop = pool.getNextLoop();
        random_point(O.center_lat, O.center_lng, O.radius_km, d->lat, d->lng);
        drivers.push_back(d);
        d->node = node_for(d->lat, d->lng);  // connect to the node that owns the driver's area
        d->loop->queueInLoop([d] { d->connect(); });
        if ((i + 1) % std::max(1, O.drivers / (ramp_s * 10)) == 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    std::this_thread::sleep_for(std::chrono::seconds(2));
    std::printf("connected: %llu drivers, %llu riders (%llu failed)\n",
                (unsigned long long)S.ws_drivers_connected.load(), (unsigned long long)S.ws_riders_connected.load(),
                (unsigned long long)S.ws_connect_failed.load());

    // Poisson arrivals: every 10 ms draw how many new trips start in this slice.
    std::atomic<bool> arrivals{true};
    std::thread gen([&] {
        std::poisson_distribution<int> pois(O.trip_rate * 0.01);
        size_t rr = 0;
        auto next = std::chrono::steady_clock::now();
        auto next_burst = next + std::chrono::milliseconds(static_cast<int>(O.burst_every_s * 1000));
        while (arrivals) {
            next += std::chrono::milliseconds(10);
            for (int k = pois(rng); k > 0; --k) {
                auto& c = http[rr++ % http.size()];
                c->getLoop()->queueInLoop([c] { request_trip(c); });
            }
            // Burst: a concert lets out. Many riders book at one spot in the same
            // instant, so concurrent matchers compete for the same few drivers.
            if (O.burst > 0 && std::chrono::steady_clock::now() >= next_burst) {
                next_burst += std::chrono::milliseconds(static_cast<int>(O.burst_every_s * 1000));
                double blat, blng;
                random_point(O.center_lat, O.center_lng, O.radius_km * 0.5, blat, blng);
                for (int k = 0; k < O.burst; ++k) {
                    auto& c = http[rr++ % http.size()];
                    c->getLoop()->queueInLoop([c, blat, blng] { request_trip(c, blat, blng, O.burst_radius_m); });
                }
            }
            std::this_thread::sleep_until(next);
        }
    });

    for (int s = 1; s <= O.duration_s; ++s) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        if (s % 10 == 0 || s == O.duration_s)
            std::printf("[t=%3ds] pings=%llu booked=%llu matched=%llu completed=%llu expired=%llu\n", s,
                        (unsigned long long)S.pings_sent.load(), (unsigned long long)S.trips_booked.load(),
                        (unsigned long long)S.trips_matched.load(), (unsigned long long)S.trips_completed.load(),
                        (unsigned long long)S.trips_expired.load());
    }
    arrivals = false;
    gen.join();
    std::printf("draining open trips for up to %ds...\n", O.drain_s);
    for (int s = 0; s < O.drain_s; ++s) {
        {
            std::lock_guard<std::mutex> lk(g_rider_mu);
            if (g_rider_state.empty()) break;
        }
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }

    // Pull server-side metrics.
    Json::Value server;
    {
        // must run on one of OUR loops: Drogon's main loop isn't running in this process
        auto c = make_http(pool.getNextLoop());
        auto req = HttpRequest::newHttpRequest();
        req->setPath("/v1/stats");
        auto [r, resp] = c->sendRequest(req, 5.0);
        if (r == ReqResult::Ok) parse_json(std::string(resp->body()), server);
    }

    // Reconcile: riders that were disconnected (e.g. server restart) may have missed
    // their final push. A real app re-syncs on reconnect; we ask GET /v1/trips/{id}.
    size_t still_open = 0, reconciled = 0;
    {
        std::vector<std::pair<int64_t, int64_t>> open;
        {
            std::lock_guard<std::mutex> lk(g_rider_mu);
            for (auto& [r, st] : g_rider_state)
                if (st.trip_id) open.emplace_back(r, st.trip_id);
            still_open = g_rider_state.size() - open.size();  // never got a trip id
        }
        auto c = make_http(pool.getNextLoop());
        for (auto& [rider, trip] : open) {
            auto req = HttpRequest::newHttpRequest();
            req->setPath("/v1/trips/" + std::to_string(trip));
            if (O.auth) req->addHeader("Authorization", "Bearer " + token_for(ul::auth::Role::Rider, rider));
            auto [r, resp] = c->sendRequest(req, 5.0);
            Json::Value tj;
            std::string st;
            if (r == ReqResult::Ok && parse_json(std::string(resp->body()), tj)) st = tj.get("state", "").asString();
            if (st == "COMPLETED") S.trips_completed++;
            else if (st == "CANCELLED") S.trips_cancelled++;
            else if (st == "EXPIRED") S.trips_expired++;
            else {
                ++still_open;
                continue;
            }
            ++reconciled;
        }
    }
    std::printf("\n================ CLIENT-SIDE RESULTS ================\n");
    std::printf("  pings sent                       %llu\n", (unsigned long long)S.pings_sent.load());
    std::printf("  trips requested/booked           %llu / %llu\n", (unsigned long long)S.trips_requested.load(),
                (unsigned long long)S.trips_booked.load());
    std::printf("  matched/completed/cancel/expired %llu / %llu / %llu / %llu  (still open: %zu)\n",
                (unsigned long long)S.trips_matched.load(), (unsigned long long)S.trips_completed.load(),
                (unsigned long long)S.trips_cancelled.load(), (unsigned long long)S.trips_expired.load(), still_open);
    std::printf("  final state learned via GET      %zu  (missed push while disconnected)\n", reconciled);
    std::printf("  offers/accepts/declines/expired  %llu / %llu / %llu / %llu\n", (unsigned long long)S.offers.load(),
                (unsigned long long)S.accepts.load(), (unsigned long long)S.declines.load(),
                (unsigned long long)S.offers_expired.load());
    std::printf("  errors quote/book, starved       %llu / %llu, %llu\n", (unsigned long long)S.quote_errors.load(),
                (unsigned long long)S.book_errors.load(), (unsigned long long)S.rider_starved.load());
    if (O.burst) std::printf("  burst trips (same spot, same instant) %llu\n", (unsigned long long)S.burst_trips.load());
    std::printf("  idempotent retries ok/bad        %llu / %llu\n", (unsigned long long)S.idem_ok.load(),
                (unsigned long long)S.idem_bad.load());
    std::printf("  driver reconnects                %llu\n", (unsigned long long)S.reconnects.load());
    if (g_map.clustered()) std::printf("  driver handoffs between nodes    %llu\n", (unsigned long long)S.handoffs.load());
    std::printf("  trips resumed after reconnect    %llu  (repeat resumes: %llu, stale duplicate commands ignored: %llu)\n",
                (unsigned long long)S.trips_resumed.load(), (unsigned long long)S.resume_repeats.load(),
                (unsigned long long)S.stale_commands.load());
    std::printf("  DOUBLE OFFERS TO BUSY DRIVER     %llu   (must be 0)\n",
                (unsigned long long)S.double_offer_violations.load());
    print_hist("POST /v1/quotes", S.quote_us, 1000.0, "ms");
    print_hist("POST /v1/trips", S.book_us, 1000.0, "ms");
    print_hist("booking -> MATCHED push", S.match_push_us, 1000.0, "ms");
    if (!g_roads.empty()) {
        auto ps = S.pickup_drive_s.summary(), pc = S.pickup_crow_m.summary();
        std::printf("  %-34s n=%-7llu mean=%7.1f s  p50=%6llu s  p90=%6llu s  (straight line: mean %.0f m)\n",
                    "pickup drive (road time)", (unsigned long long)ps.count, ps.mean, (unsigned long long)ps.p50,
                    (unsigned long long)ps.p90, pc.mean);
    }
    if (O.hot_share > 0) {
        for (auto [name, h] : {std::pair{"  in hotspot", &S.pickup_drive_hot_s}, std::pair{"  elsewhere", &S.pickup_drive_rest_s}}) {
            auto x = h->summary();
            std::printf("  %-34s n=%-7llu mean=%7.1f s  p90=%6llu s\n", (std::string("pickup drive") + name).c_str(),
                        (unsigned long long)x.count, x.mean, (unsigned long long)x.p90);
        }
        print_hist("booking -> MATCHED, hotspot", S.match_push_hot_us, 1000.0, "ms");
        print_hist("booking -> MATCHED, elsewhere", S.match_push_rest_us, 1000.0, "ms");
    }

    if (server.isObject()) {
        auto& L = server["latency"];
        auto& C = server["counters"];
        auto line = [&](const char* label, const char* key, double div, const char* unit) {
            auto& h = L[key];
            std::printf("  %-34s n=%-7llu p50=%8.2f%s p99=%8.2f%s p999=%8.2f%s\n", label,
                        (unsigned long long)h["count"].asUInt64(), h["p50"].asDouble() / div, unit,
                        h["p99"].asDouble() / div, unit, h["p999"].asDouble() / div, unit);
        };
        std::printf("\n================ SERVER-SIDE RESULTS ================\n");
        line("ping ingest (frame -> index)", "ping_ingest_us", 1, "us");
        line("nearby-driver query", "nearby_query_us", 1, "us");
        line("trip created -> first offer", "match_dispatch_us", 1000, "ms");
        line("trip created -> MATCHED", "time_to_match_us", 1000, "ms");
        line("DB state transition", "db_transition_us", 1000, "ms");
        line("pickup distance (matched)", "matched_pickup_m", 1, "m ");
        line("trace block write (io_uring)", "trace_block_write_us", 1, "us");
        double raw = C["trace_bytes_raw"].asDouble(), stored = C["trace_bytes_stored"].asDouble();
        std::printf("  pings applied/stale/spoof/dropped %llu / %llu / %llu / %llu\n",
                    (unsigned long long)C["pings_applied"].asUInt64(), (unsigned long long)C["pings_stale"].asUInt64(),
                    (unsigned long long)C["pings_spoof_rejected"].asUInt64(),
                    (unsigned long long)C["pings_backpressure"].asUInt64());
        std::printf("  reservation CAS conflicts        %llu\n", (unsigned long long)C["reservation_conflicts"].asUInt64());
        std::printf("  trace compression                %.2fx (%.1f MB raw -> %.1f MB on disk)\n",
                    stored > 0 ? raw / stored : 0.0, raw / 1e6, stored / 1e6);
        std::printf("  SERVER double_assign_violations  %llu   (must be 0)\n",
                    (unsigned long long)C["double_assign_violations"].asUInt64());
    }

    Json::Value rep;
    rep["config"]["drivers"] = O.drivers;
    rep["config"]["riders"] = O.riders;
    rep["config"]["trip_rate"] = O.trip_rate;
    rep["config"]["duration_s"] = O.duration_s;
    rep["client"]["pings_sent"] = static_cast<Json::UInt64>(S.pings_sent.load());
    rep["client"]["trips_booked"] = static_cast<Json::UInt64>(S.trips_booked.load());
    rep["client"]["trips_matched"] = static_cast<Json::UInt64>(S.trips_matched.load());
    rep["client"]["trips_completed"] = static_cast<Json::UInt64>(S.trips_completed.load());
    rep["client"]["trips_expired"] = static_cast<Json::UInt64>(S.trips_expired.load());
    rep["client"]["trips_cancelled"] = static_cast<Json::UInt64>(S.trips_cancelled.load());
    rep["client"]["double_offer_violations"] = static_cast<Json::UInt64>(S.double_offer_violations.load());
    rep["client"]["idempotency_ok"] = static_cast<Json::UInt64>(S.idem_ok.load());
    rep["client"]["idempotency_bad"] = static_cast<Json::UInt64>(S.idem_bad.load());
    rep["client"]["quote_ms"] = hist_json(S.quote_us, 1000);
    rep["client"]["book_ms"] = hist_json(S.book_us, 1000);
    rep["client"]["booking_to_matched_ms"] = hist_json(S.match_push_us, 1000);
    if (!g_roads.empty()) {
        rep["client"]["pickup_drive_s"] = hist_json(S.pickup_drive_s, 1);
        rep["client"]["pickup_drive_s"]["mean"] = S.pickup_drive_s.summary().mean;
        rep["client"]["pickup_crow_m_mean"] = S.pickup_crow_m.summary().mean;
    }
    if (O.hot_share > 0) {
        auto put = [&](const char* k, const Histogram& h, double div) {
            rep["client"][k] = hist_json(h, div);
            rep["client"][k]["mean"] = h.summary().mean / div;
        };
        put("pickup_drive_hot_s", S.pickup_drive_hot_s, 1);
        put("pickup_drive_rest_s", S.pickup_drive_rest_s, 1);
        put("booking_to_matched_hot_ms", S.match_push_hot_us, 1000);
        put("booking_to_matched_rest_ms", S.match_push_rest_us, 1000);
    }
    rep["server"] = server;
    std::ofstream(O.report) << rep.toStyledString();
    std::printf("\nreport written to %s\n", O.report.c_str());

    {   // Correctness check: every simulated driver should be idle again at the end.
        std::atomic<int> stuck{0};
        std::atomic<size_t> checked{0};
        for (auto& d : drivers)
            d->loop->queueInLoop([&stuck, &checked, d] {
                if (d->phase != SimDriver::Idle) stuck++;
                checked++;
            });
        while (checked.load() < drivers.size()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        std::printf("  drivers still mid-trip at end    %d   (should be 0 unless trips were still running)\n", stuck.load());
    }
    for (auto& d : drivers) d->loop->queueInLoop([d] { d->connected = false; });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    std::_Exit(0);  // skip tearing down thousands of sockets one by one
}
