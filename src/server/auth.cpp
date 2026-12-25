#include "server/auth.h"

#include <json/json.h>

#include "core/observability/metrics.h"
#include "server/app.h"

using namespace drogon;

namespace ul {

namespace {

std::string token_from(const HttpRequestPtr& req) {
    const std::string& h = req->getHeader("Authorization");
    if (h.size() > 7 && (h.compare(0, 7, "Bearer ") == 0 || h.compare(0, 7, "bearer ") == 0)) return h.substr(7);
    return req->getParameter("token");
}

HttpResponsePtr json_error(HttpStatusCode code, const std::string& err) {
    Json::Value j;
    j["error"] = err;
    auto r = HttpResponse::newHttpJsonResponse(j);
    r->setStatusCode(code);
    return r;
}

}  // namespace

std::optional<Caller> authenticate(const HttpRequestPtr& req, HttpResponsePtr& err) {
    auto& cfg = App::get().cfg;
    if (!cfg.auth_enabled) return Caller{auth::Role::Admin, 0, {}, 0, 0};
    std::string tok = token_from(req);
    if (tok.empty()) {
        metrics().auth_failures.fetch_add(1, std::memory_order_relaxed);
        err = json_error(k401Unauthorized, "missing_token");
        err->addHeader("WWW-Authenticate", "Bearer");
        return std::nullopt;
    }
    auto res = auth::verify(tok, cfg.jwt_secret, wall_ms() / 1000);
    if (!res.claims) {
        metrics().auth_failures.fetch_add(1, std::memory_order_relaxed);
        err = json_error(k401Unauthorized, std::string(auth::to_string(res.error)));
        err->addHeader("WWW-Authenticate", "Bearer error=\"invalid_token\"");
        return std::nullopt;
    }
    if (App::get().revocations.is_revoked(*res.claims)) {
        metrics().auth_revoked.fetch_add(1, std::memory_order_relaxed);
        err = json_error(k401Unauthorized, "token_revoked");
        err->addHeader("WWW-Authenticate", "Bearer error=\"invalid_token\"");
        return std::nullopt;
    }
    const auth::Claims& c = *res.claims;
    return Caller{c.role, c.sub, c.jti, c.iat, c.exp};
}

bool session_still_valid(const Caller& c, int64_t now_s) {
    if (!App::get().cfg.auth_enabled) return true;
    if (c.exp && now_s > c.exp + 30) return false;
    return !App::get().revocations.is_revoked(c.claims());
}

HttpResponsePtr forbidden(const std::string& why) { return json_error(k403Forbidden, why); }

std::string issue_token(auth::Role role, int64_t id) {
    auto& cfg = App::get().cfg;
    int64_t now = wall_ms() / 1000;
    return auth::sign({id, role, now, now + cfg.token_ttl_s, ""}, cfg.jwt_secret);
}

}  // namespace ul
