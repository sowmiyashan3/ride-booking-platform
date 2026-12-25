// auth for REST and websockets: identity comes only from the verified token, never the request body
#pragma once

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>

#include <optional>
#include <string>

#include "core/auth/jwt.h"

namespace ul {

struct Caller {
    auth::Role role;
    int64_t id;  // rider id, driver id, or 0 for admin
    std::string jti;   // token id (for logout / revocation)
    int64_t iat = 0, exp = 0;
    bool is(auth::Role r) const { return role == r; }
    auth::Claims claims() const { return {id, role, iat, exp, jti}; }
};

// what each websocket keeps: who connected and with which token, so it can be closed on revoke
struct WsSession {
    Caller caller;
    int64_t id = 0;               // driver id or rider id
    uint32_t idx = UINT32_MAX;    // driver index (drivers only)
};

// verifies the token, on failure returns nullopt and a ready 401 in err
std::optional<Caller> authenticate(const drogon::HttpRequestPtr& req, drogon::HttpResponsePtr& err);

// Ready-made 403 response.
drogon::HttpResponsePtr forbidden(const std::string& why);

// Issues an access token (dev endpoint, refresh, tests).
std::string issue_token(auth::Role role, int64_t id);

// token endpoints: dev-token, refresh, logout, revoke (in auth_api.cpp)
void register_auth_routes();

// every revocation_sync_ms pull the revoked list from Redis and close sockets with revoked or expired tokens
void start_revocation_sync();

// Is a WebSocket session's token still good? (revoked or expired -> false)
bool session_still_valid(const Caller& c, int64_t now_s);

}  // namespace ul
