// Driver WebSocket: ws://host:8080/ws/driver?token=<driver JWT>
//   (with auth disabled: ws://host:8080/ws/driver?driver_id=42)
//
// Client -> server
//   BINARY (32 bytes, little-endian)  location ping: u64 seq | f64 lat | f64 lng | i64 ts_ms
//       A fixed binary layout is parsed with one memcpy: no JSON parsing, no
//       allocation on the hottest path (thousands of pings per second).
//   TEXT {"type":"accept"|"decline", "trip_id":N}
//   TEXT {"type":"arrived"|"start"|"end"|"cancel", "trip_id":N}
//
// Server -> client (TEXT JSON): welcome (with trip_id + trip_state when on a trip), offer, offer_expired, offer_cancelled,
//   trip_assigned, ack, trip_completed, trip_cancelled, error
#include <drogon/WebSocketController.h>
#include <trantor/utils/Logger.h>

#include <cstring>

#include "core/observability/metrics.h"
#include "server/app.h"
#include "core/trips/state_machine.h"
#include "server/auth.h"
#include "server/dispatcher.h"

using namespace drogon;

namespace ul {


class DriverWs : public WebSocketController<DriverWs> {
public:
    void handleNewConnection(const HttpRequestPtr& req, const WebSocketConnectionPtr& conn) override {
        auto& app = App::get();
        if (!app.ready.load()) {
            // Still recovering: the driver's state (maybe ON_TRIP) isn't restored yet,
            // so any "welcome" we sent now could be wrong. Ask the client to retry.
            conn->shutdown(CloseCode::kEndpointGone, "server recovering, retry");
            return;
        }
        // Identity comes from the token (?token=... or Authorization header).
        int64_t driver_id = 0;
        Caller caller{auth::Role::Admin, 0, {}, 0, 0};
        if (app.cfg.auth_enabled) {
            HttpResponsePtr err;
            auto who = authenticate(req, err);
            if (!who || !who->is(auth::Role::Driver)) {
                if (who) metrics().auth_failures.fetch_add(1, std::memory_order_relaxed);
                conn->shutdown(CloseCode::kViolation, who ? "driver token required" : "invalid or missing token");
                return;
            }
            driver_id = who->id;
            caller = *who;
        } else {
            driver_id = std::atoll(req->getParameter("driver_id").c_str());
        }
        auto idx = driver_id > 0 ? app.drivers.get_or_register(driver_id) : std::nullopt;
        if (!idx) {
            conn->shutdown(CloseCode::kViolation, driver_id > 0 ? "driver capacity reached" : "driver_id required");
            return;
        }
        conn->setContext(std::make_shared<WsSession>(WsSession{caller, driver_id, *idx}));
        if (auto old = app.driver_conns.get(*idx)) old->shutdown(CloseCode::kNormalClosure, "replaced");
        app.driver_conns.set(*idx, conn);
        metrics().ws_drivers.fetch_add(1);

        Driver& d = app.drivers.at(*idx);
        d.connected.store(true, std::memory_order_release);

        LocationUpdate u;  // new session: sequence numbers restart from 1
        u.driver_idx = *idx;
        u.kind = LocationUpdate::SessionStart;
        while (!app.geo.submit(u)) std::this_thread::yield();

        uint32_t i = *idx;
        if (app.cluster.enabled() && d.trip_id.load() == 0) {
            // Cluster: is this driver in the middle of a trip that ANOTHER node owns
            // (e.g. they reconnected to the wrong node after a crash)? Then send them
            // there. Until we know, they stay OFFLINE here, so nobody can match them.
            spawn("driver connect", [conn, i, driver_id]() -> drogon::Task<> {
                auto& a = App::get();
                auto node = co_await a.repo->driver_active_trip_node(driver_id);
                if (node && *node != static_cast<int>(a.cluster.self()) && *node < static_cast<int>(a.cluster.size())) {
                    Json::Value h;
                    h["type"] = "handoff";
                    h["node"] = *node;
                    h["url"] = a.cluster.url(static_cast<uint32_t>(*node));
                    h["reason"] = "your trip is on that node";
                    conn->send(to_json_string(h));
                    conn->shutdown(CloseCode::kNormalClosure, "handoff");
                    metrics().cluster_handoffs.fetch_add(1, std::memory_order_relaxed);
                    co_return;
                }
                go_online(conn, i, driver_id);
            });
            return;
        }
        go_online(conn, i, driver_id);
    }

    // Driver becomes matchable (if free) and gets the welcome message.
    static void go_online(const WebSocketConnectionPtr& conn, uint32_t idx, int64_t driver_id) {
        auto& app = App::get();
        if (!conn->connected()) return;
        Driver& d = app.drivers.at(idx);
        if (d.try_transition(DriverState::Offline, DriverState::Idle))  // RESERVED / ON_TRIP stay as they are
            app.dispatcher->driver_available(idx);                     // came online: any waiting trips?
        d.handoff_check.store(true, std::memory_order_release);        // cluster: is this our area?
        Json::Value w;
        w["type"] = "welcome";
        w["driver_id"] = static_cast<Json::Int64>(driver_id);
        w["state"] = std::string(to_string(d.get_state()));
        if (int64_t t = d.trip_id.load()) {
            w["trip_id"] = static_cast<Json::Int64>(t);
            // Tell a reconnecting driver exactly where their trip is (e.g. after a
            // server restart), so the app resumes instead of guessing.
            uint8_t ts = d.trip_state.load();
            if (ts != Driver::kNoTripState) w["trip_state"] = std::string(to_string(static_cast<TripState>(ts)));
        }
        conn->send(to_json_string(w));
    }

    void handleNewMessage(const WebSocketConnectionPtr& conn, std::string&& msg,
                          const WebSocketMessageType& type) override {
        auto ctx = conn->getContext<WsSession>();
        if (!ctx) return;
        auto& app = App::get();
        auto& m = metrics();

        if (type == WebSocketMessageType::Binary) {
            if (msg.size() != 32) {
                m.pings_malformed.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            LocationUpdate u;
            u.driver_idx = ctx->idx;
            u.kind = LocationUpdate::Ping;
            u.recv_ns = now_ns();
            std::memcpy(&u.seq, msg.data(), 8);
            std::memcpy(&u.lat, msg.data() + 8, 8);
            std::memcpy(&u.lng, msg.data() + 16, 8);
            std::memcpy(&u.ts_ms, msg.data() + 24, 8);
            m.pings_received.fetch_add(1, std::memory_order_relaxed);
            app.geo.submit(u);  // lock-free hand-off to this driver's shard thread
            return;
        }
        if (type != WebSocketMessageType::Text) return;

        Json::Value j;
        Json::CharReaderBuilder rb;
        std::string errs;
        std::unique_ptr<Json::CharReader> reader(rb.newCharReader());
        if (!reader->parse(msg.data(), msg.data() + msg.size(), &j, &errs) || !j.isObject()) return;
        std::string t = j.get("type", "").asString();
        int64_t trip_id = j.get("trip_id", 0).asInt64();
        if (t == "accept") {
            app.dispatcher->on_accept(ctx->idx, trip_id);
        } else if (t == "decline") {
            app.dispatcher->on_decline(ctx->idx, trip_id);
        } else if (auto ev = trip_event_from(t)) {
            app.dispatcher->on_driver_event(ctx->idx, trip_id, *ev);
        }
    }

    void handleConnectionClosed(const WebSocketConnectionPtr& conn) override {
        auto ctx = conn->getContext<WsSession>();
        if (!ctx) return;
        auto& app = App::get();
        metrics().ws_drivers.fetch_sub(1);
        if (app.driver_conns.erase(ctx->idx, conn)) {  // only if not already replaced by a reconnect
            app.drivers.at(ctx->idx).connected.store(false, std::memory_order_release);
            app.dispatcher->on_driver_disconnected(ctx->idx);
        }
    }

    WS_PATH_LIST_BEGIN
    WS_PATH_ADD("/ws/driver");
    WS_PATH_LIST_END
};

}  // namespace ul
