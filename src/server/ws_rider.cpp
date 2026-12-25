// Rider WebSocket: ws://host:8080/ws/rider?token=<rider JWT>  (auth disabled: ?rider_id=7)
// Server pushes trip_update (state changes) and driver_loc (live car position).
#include <drogon/WebSocketController.h>

#include "core/observability/metrics.h"
#include "server/app.h"
#include "server/auth.h"

using namespace drogon;

namespace ul {

class RiderWs : public WebSocketController<RiderWs> {
public:
    void handleNewConnection(const HttpRequestPtr& req, const WebSocketConnectionPtr& conn) override {
        int64_t rider_id = 0;
        Caller caller{auth::Role::Admin, 0, {}, 0, 0};
        if (App::get().cfg.auth_enabled) {
            HttpResponsePtr err;
            auto who = authenticate(req, err);
            if (!who || !who->is(auth::Role::Rider)) {
                if (who) metrics().auth_failures.fetch_add(1, std::memory_order_relaxed);
                conn->shutdown(CloseCode::kViolation, who ? "rider token required" : "invalid or missing token");
                return;
            }
            rider_id = who->id;
            caller = *who;
        } else {
            rider_id = std::atoll(req->getParameter("rider_id").c_str());
        }
        if (rider_id <= 0) {
            conn->shutdown(CloseCode::kViolation, "rider_id required");
            return;
        }
        conn->setContext(std::make_shared<WsSession>(WsSession{caller, rider_id, UINT32_MAX}));
        auto& app = App::get();
        if (auto old = app.rider_conns.get(rider_id)) old->shutdown(CloseCode::kNormalClosure, "replaced");
        app.rider_conns.set(rider_id, conn);
        app.cluster.rider_connected(rider_id);  // so other nodes can relay this rider's pushes here
        metrics().ws_riders.fetch_add(1);
    }

    void handleNewMessage(const WebSocketConnectionPtr&, std::string&&, const WebSocketMessageType&) override {}

    void handleConnectionClosed(const WebSocketConnectionPtr& conn) override {
        auto s = conn->getContext<WsSession>();
        if (!s) return;
        metrics().ws_riders.fetch_sub(1);
        if (App::get().rider_conns.erase(s->id, conn)) App::get().cluster.rider_disconnected(s->id);
    }

    WS_PATH_LIST_BEGIN
    WS_PATH_ADD("/ws/rider");
    WS_PATH_LIST_END
};

}  // namespace ul
