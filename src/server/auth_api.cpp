// Token lifecycle: dev login, refresh-token rotation, logout, admin revocation,
// and the revocation list shared between servers through Redis.
//
// Two kinds of token:
//   access token   a JWT, short-lived (token_ttl_s, 15 min). Checked on every request
//                  with no database or network call: signature + expiry + the
//                  in-memory revocation list.
//   refresh token  an opaque random string, long-lived (30 days), stored in Postgres
//                  ONLY as its SHA-256 hash (a database leak gives an attacker
//                  nothing usable). Trading it in returns a new access token AND a new
//                  refresh token; the old one is used up ("rotation").
//
// Rotation makes theft visible: if a refresh token that was already used comes back,
// two parties hold it (the real client and a thief), and we can't tell which is which.
// So the whole session family is revoked and the user must log in again
// ("reuse detection", as in the OAuth 2.0 security best practices).
//
// Shared revocation list in Redis:
//   ul:revoked_jti         ZSET   member = jti, score = token exp (prunable after that)
//   ul:revoked_sub         HASH   "role:id" -> unix s; tokens issued before it are void
//   ul:revocation_version  INCR'd after every change; servers poll it every second and
//                          reload the list only when it moved.
#include <drogon/HttpAppFramework.h>
#include <drogon/nosql/RedisClient.h>
#include <trantor/utils/Logger.h>

#include "core/observability/metrics.h"
#include "server/app.h"
#include "server/auth.h"

using namespace drogon;

namespace ul {

namespace {

HttpResponsePtr json_resp(HttpStatusCode code, const Json::Value& body) {
    auto r = HttpResponse::newHttpJsonResponse(body);
    r->setStatusCode(code);
    return r;
}
HttpResponsePtr error_resp(HttpStatusCode code, const std::string& err) {
    Json::Value j;
    j["error"] = err;
    return json_resp(code, j);
}

nosql::RedisClientPtr redis_or_null() {
    try {
        return app().getRedisClient("default");
    } catch (...) {
        return nullptr;
    }
}

int64_t now_s() { return wall_ms() / 1000; }

// ---- shared revocation list -------------------------------------------------

// Writes the change, THEN bumps the version (in the callback, so the order holds
// even though the Redis client spreads commands over several connections).
void publish(const std::string& cmd_kind, const std::string& a, int64_t b) {
    auto redis = redis_or_null();
    if (!redis) return;
    auto bump = [redis] {
        redis->execCommandAsync([](const nosql::RedisResult&) {},
                                [](const std::exception& e) { LOG_WARN << "revocation version: " << e.what(); },
                                "INCR ul:revocation_version");
    };
    auto fail = [](const std::exception& e) { LOG_WARN << "revocation publish: " << e.what(); };
    if (cmd_kind == "jti")
        redis->execCommandAsync([bump](const nosql::RedisResult&) { bump(); }, fail, "ZADD ul:revoked_jti %lld %s",
                                static_cast<long long>(b), a.c_str());
    else
        redis->execCommandAsync([bump](const nosql::RedisResult&) { bump(); }, fail, "HSET ul:revoked_sub %s %lld",
                                a.c_str(), static_cast<long long>(b));
}

void revoke_token(const std::string& jti, int64_t exp_s) {
    if (App::get().revocations.revoke_token(jti, exp_s)) metrics().revocations.fetch_add(1, std::memory_order_relaxed);
    publish("jti", jti, exp_s);
}

void revoke_subject(auth::Role role, int64_t id) {
    // +1: also void tokens issued earlier in this same second (iat has 1 s resolution).
    int64_t after = now_s() + 1;
    if (App::get().revocations.revoke_subject(role, id, after))
        metrics().revocations.fetch_add(1, std::memory_order_relaxed);
    publish("sub", auth::RevocationList::subject_key(role, id), after);
}

// Close every WebSocket whose token is no longer valid.
void close_invalid_sessions() {
    auto& a = App::get();
    if (!a.cfg.auth_enabled) return;
    int64_t now = now_s();
    std::vector<WebSocketConnectionPtr> doomed;
    auto check = [&](int64_t, const WebSocketConnectionPtr& c) {
        auto ctx = c->getContext<WsSession>();
        if (ctx && !session_still_valid(ctx->caller, now)) doomed.push_back(c);
    };
    a.driver_conns.for_each(check);
    a.rider_conns.for_each(check);
    for (auto& c : doomed) {
        metrics().ws_closed_revoked.fetch_add(1, std::memory_order_relaxed);
        c->shutdown(CloseCode::kViolation, "token revoked or expired: reconnect with a fresh token");
    }
}

std::atomic<bool> g_sync_in_flight{false};
std::string g_last_version;

void reload_from_redis(const nosql::RedisClientPtr& redis, std::string version) {
    redis->execCommandAsync(
        [redis, version](const nosql::RedisResult& jtis) {
            auth::RevocationList::Snapshot snap;
            if (jtis.type() == nosql::RedisResultType::kArray) {
                auto arr = jtis.asArray();  // member, score, member, score, ...
                for (std::size_t i = 0; i + 1 < arr.size(); i += 2)
                    snap.jti_until[arr[i].asString()] = std::atoll(arr[i + 1].asString().c_str());
            }
            redis->execCommandAsync(
                [snap = std::move(snap), version](const nosql::RedisResult& subs) mutable {
                    if (subs.type() == nosql::RedisResultType::kArray) {
                        auto arr = subs.asArray();  // field, value, ...
                        for (std::size_t i = 0; i + 1 < arr.size(); i += 2)
                            snap.subject_after[arr[i].asString()] = std::atoll(arr[i + 1].asString().c_str());
                    }
                    // Keep what this node revoked locally but Redis hasn't confirmed yet.
                    auto local = App::get().revocations.snapshot();
                    for (auto& [k, v] : local->jti_until) snap.jti_until.try_emplace(k, v);
                    for (auto& [k, v] : local->subject_after) {
                        auto& cur = snap.subject_after[k];
                        cur = std::max(cur, v);
                    }
                    App::get().revocations.replace(std::move(snap), now_s());
                    g_last_version = version;
                    metrics().revocation_syncs.fetch_add(1, std::memory_order_relaxed);
                    close_invalid_sessions();
                    g_sync_in_flight = false;
                },
                [](const std::exception& e) {
                    LOG_WARN << "revocation sync: " << e.what();
                    g_sync_in_flight = false;
                },
                "HGETALL ul:revoked_sub");
        },
        [](const std::exception& e) {
            LOG_WARN << "revocation sync: " << e.what();
            g_sync_in_flight = false;
        },
        "ZRANGEBYSCORE ul:revoked_jti %lld +inf WITHSCORES", static_cast<long long>(now_s()));
}

void sync_tick() {
    if (g_sync_in_flight.exchange(true)) return;
    auto redis = redis_or_null();
    if (!redis) {
        g_sync_in_flight = false;
        return;
    }
    redis->execCommandAsync(
        [redis](const nosql::RedisResult& r) {
            std::string v = r.type() == nosql::RedisResultType::kNil ? "0" : r.asString();
            if (v == g_last_version) {
                g_sync_in_flight = false;
                return;
            }
            reload_from_redis(redis, v);
        },
        [](const std::exception& e) {
            LOG_WARN << "revocation sync: " << e.what();
            g_sync_in_flight = false;
        },
        "GET ul:revocation_version");
}

// ---- refresh tokens ------------------------------------------------------------

// Creates a refresh token for a new session (family) or continues one.
Task<std::string> insert_refresh(auth::Role role, int64_t id, const std::string& family) {
    std::string tok = auth::random_token(32);
    co_await app().getDbClient("default")->execSqlCoro(
        "INSERT INTO refresh_tokens (token_hash, family, role, sub, expires_at) "
        "VALUES ($1, $2, $3, $4, now() + make_interval(secs => $5))",
        auth::sha256_hex(tok), family, std::string(auth::to_string(role)), id,
        static_cast<double>(App::get().cfg.refresh_token_ttl_s));
    co_return tok;
}

Json::Value token_pair(auth::Role role, int64_t id, const std::string& refresh) {
    auto& cfg = App::get().cfg;
    Json::Value j;
    std::string access = issue_token(role, id);
    j["access_token"] = access;
    j["token"] = access;  // short name kept for scripts
    j["token_type"] = "Bearer";
    j["expires_in_s"] = static_cast<Json::Int64>(cfg.token_ttl_s);
    j["refresh_token"] = refresh;
    j["refresh_expires_in_s"] = static_cast<Json::Int64>(cfg.refresh_token_ttl_s);
    j["role"] = std::string(auth::to_string(role));
    j["id"] = static_cast<Json::Int64>(id);
    return j;
}

}  // namespace

void start_revocation_sync() {
    auto& cfg = App::get().cfg;
    if (!cfg.auth_enabled) return;
    double every = cfg.revocation_sync_ms / 1000.0;
    app().getLoop()->runEvery(every, [] { sync_tick(); });
    // Expired-token sweep for long-lived WebSockets (no Redis needed).
    app().getLoop()->runEvery(10.0, [] { close_invalid_sessions(); });
    sync_tick();
}

void register_auth_routes() {
    auto& app = drogon::app();

    // Stand-in for a real login service: hands out tokens to anyone. Only for local
    // development and demos; disable with "dev_tokens_enabled": false.
    app.registerHandler(
        "/v1/auth/dev-token",
        [](HttpRequestPtr req) -> Task<HttpResponsePtr> {
            auto& a = App::get();
            if (!a.cfg.dev_tokens_enabled) co_return error_resp(k404NotFound, "dev_tokens_disabled");
            auto body = req->getJsonObject();
            auto role = body ? auth::role_from((*body).get("role", "").asString()) : std::nullopt;
            int64_t id = body ? (*body).get("id", 0).asInt64() : 0;
            if (!role || (*role != auth::Role::Admin && id <= 0))
                co_return error_resp(k400BadRequest, "need role (rider|driver|admin) and id");
            if (*role == auth::Role::Admin) id = 0;
            std::string refresh = co_await insert_refresh(*role, id, auth::random_token(16));
            co_return json_resp(k200OK, token_pair(*role, id, refresh));
        },
        {Post});

    app.registerHandler(
        "/v1/auth/refresh",
        [](HttpRequestPtr req) -> Task<HttpResponsePtr> {
            auto body = req->getJsonObject();
            std::string tok = body ? (*body).get("refresh_token", "").asString() : "";
            if (tok.empty() || tok.size() > 128) co_return error_resp(k400BadRequest, "refresh_token required");
            auto db = drogon::app().getDbClient("default");
            std::string hash = auth::sha256_hex(tok), next = auth::random_token(32);
            // One statement: use up the old token and insert its successor, atomically.
            auto r = co_await db->execSqlCoro(
                "WITH used AS ("
                "  UPDATE refresh_tokens SET used_at = now()"
                "  WHERE token_hash = $1 AND used_at IS NULL AND revoked_at IS NULL AND expires_at > now()"
                "  RETURNING family, role, sub) "
                "INSERT INTO refresh_tokens (token_hash, family, role, sub, expires_at) "
                "SELECT $2, family, role, sub, now() + make_interval(secs => $3) FROM used "
                "RETURNING role, sub",
                hash, auth::sha256_hex(next), static_cast<double>(App::get().cfg.refresh_token_ttl_s));
            if (r.size() == 1) {
                auto role = auth::role_from(r[0]["role"].as<std::string>());
                metrics().tokens_refreshed.fetch_add(1, std::memory_order_relaxed);
                co_return json_resp(k200OK, token_pair(*role, r[0]["sub"].as<int64_t>(), next));
            }
            // Not usable. Was it already used? Then someone else has it too: revoke the session.
            auto old = co_await db->execSqlCoro(
                "SELECT family, role, sub, used_at IS NOT NULL AS used FROM refresh_tokens WHERE token_hash = $1", hash);
            if (old.size() == 1 && old[0]["used"].as<bool>()) {
                metrics().refresh_reuse_detected.fetch_add(1, std::memory_order_relaxed);
                co_await db->execSqlCoro(
                    "UPDATE refresh_tokens SET revoked_at = now() WHERE family = $1 AND revoked_at IS NULL",
                    old[0]["family"].as<std::string>());
                if (auto role = auth::role_from(old[0]["role"].as<std::string>()))
                    revoke_subject(*role, old[0]["sub"].as<int64_t>());
                LOG_WARN << "refresh token reuse for " << old[0]["role"].as<std::string>() << " "
                         << old[0]["sub"].as<int64_t>() << ": session revoked";
                co_return error_resp(k401Unauthorized, "refresh_token_reused");
            }
            co_return error_resp(k401Unauthorized, "invalid_refresh_token");
        },
        {Post});

    app.registerHandler(
        "/v1/auth/logout",
        [](HttpRequestPtr req) -> Task<HttpResponsePtr> {
            HttpResponsePtr err;
            auto who = authenticate(req, err);
            if (!who) co_return err;
            revoke_token(who->jti, who->exp);
            auto body = req->getJsonObject();
            std::string rt = body ? (*body).get("refresh_token", "").asString() : "";
            if (!rt.empty())
                co_await drogon::app().getDbClient("default")->execSqlCoro(
                    "UPDATE refresh_tokens SET revoked_at = now() WHERE revoked_at IS NULL AND family = "
                    "(SELECT family FROM refresh_tokens WHERE token_hash = $1 AND role = $2 AND sub = $3)",
                    auth::sha256_hex(rt), std::string(auth::to_string(who->role)), who->id);
            close_invalid_sessions();
            Json::Value j;
            j["logged_out"] = true;
            co_return json_resp(k200OK, j);
        },
        {Post});

    app.registerHandler(
        "/v1/auth/revoke",
        [](HttpRequestPtr req) -> Task<HttpResponsePtr> {
            HttpResponsePtr err;
            auto who = authenticate(req, err);
            if (!who) co_return err;
            if (!who->is(auth::Role::Admin)) co_return forbidden("admin_only");
            auto body = req->getJsonObject();
            if (!body) co_return error_resp(k400BadRequest, "body required");
            Json::Value j;
            if (body->isMember("jti")) {
                int64_t exp = (*body).get("exp", 0).asInt64();
                if (exp <= 0) exp = now_s() + std::max<int64_t>(App::get().cfg.token_ttl_s, 86400) + 60;
                revoke_token((*body)["jti"].asString(), exp);
                j["revoked_jti"] = (*body)["jti"];
            } else {
                auto role = auth::role_from((*body).get("role", "").asString());
                int64_t id = (*body).get("id", 0).asInt64();
                if (!role || id <= 0) co_return error_resp(k400BadRequest, "need jti, or role and id");
                revoke_subject(*role, id);
                co_await drogon::app().getDbClient("default")->execSqlCoro(
                    "UPDATE refresh_tokens SET revoked_at = now() WHERE role = $1 AND sub = $2 AND revoked_at IS NULL",
                    std::string(auth::to_string(*role)), id);
                j["revoked_user"] = auth::RevocationList::subject_key(*role, id);
            }
            close_invalid_sessions();
            co_return json_resp(k200OK, j);
        },
        {Post});
}

}  // namespace ul
