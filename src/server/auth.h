// Request authentication for REST and WebSocket handlers.
//
// Every request carries a JWT, either as "Authorization: Bearer <token>" or as
// "?token=<token>" (browsers can't set headers on a WebSocket handshake).
// The caller's identity comes ONLY from the verified token, never from the
// request body: a rider can't book as someone else by editing "rider_id".
//
// With "auth_enabled": false (local experiments) every request is treated as an
// admin, which may act on behalf of any rider/driver given in the request.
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

// What every driver/rider WebSocket stores as its context: who connected and with
// which token (so the connection can be closed when that token is revoked/expires).
struct WsSession {
    Caller caller;
    int64_t id = 0;               // driver id or rider id
    uint32_t idx = UINT32_MAX;    // driver index (drivers only)
};

// Verifies the request's token. On failure returns nullopt and sets `err` to a
// ready-to-send 401 response.
std::optional<Caller> authenticate(const drogon::HttpRequestPtr& req, drogon::HttpResponsePtr& err);

// Ready-made 403 response.
drogon::HttpResponsePtr forbidden(const std::string& why);

// Issues an access token (dev endpoint, refresh, tests).
std::string issue_token(auth::Role role, int64_t id);

// Token lifecycle endpoints (server/auth_api.cpp):
//   POST /v1/auth/dev-token   {"role","id"}        -> access + refresh token (dev login)
//   POST /v1/auth/refresh     {"refresh_token"}    -> new pair; the old refresh token is used up
//   POST /v1/auth/logout      Bearer + {"refresh_token"?} -> revokes this token (and its session)
//   POST /v1/auth/revoke      admin: {"jti","exp"?} or {"role","id"} (every token of that user)
void register_auth_routes();

// Every revocation_sync_ms: pull the shared revocation list from Redis, and close
// WebSockets whose token was revoked or has expired.
void start_revocation_sync();

// Is a WebSocket session's token still good? (revoked or expired -> false)
bool session_still_valid(const Caller& c, int64_t now_s);

}  // namespace ul
