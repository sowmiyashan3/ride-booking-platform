// Distributed Real-Time Ride-Booking Platform: server entry point.
//   ./uberlite_server [config/config.json]
#include <drogon/drogon.h>
#include <sys/resource.h>

#include <cstdio>
#include <fstream>

#include "server/app.h"

int main(int argc, char** argv) {
    const char* cfg_path = argc > 1 ? argv[1] : "config/config.json";

    // Each WebSocket is a file descriptor: raise the soft limit as far as allowed.
    rlimit rl{};
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < rl.rlim_max) {
        rl.rlim_cur = rl.rlim_max;
        setrlimit(RLIMIT_NOFILE, &rl);
    }

    drogon::app().loadConfigFile(cfg_path);
    // Refuse to start if a listener asks for HTTPS but this Drogon build has no TLS
    // backend: Drogon would otherwise log an error and serve PLAIN HTTP on that port.
    {
        Json::Value root;
        std::ifstream in(cfg_path);
        Json::CharReaderBuilder rb;
        std::string errs;
        if (in && Json::parseFromStream(rb, in, &root, &errs))
            for (const auto& l : root["listeners"])
                if (l.get("https", false).asBool() && !drogon::app().supportSSL()) {
                    std::fprintf(stderr,
                                 "FATAL: listener on port %d has \"https\": true, but this Drogon build has no TLS "
                                 "support.\n  Use the TLS proxy instead: ./scripts/tls_proxy.sh start with "
                                 "config/config.proxied.json\n",
                                 l.get("port", 0).asInt());
                    return 1;
                }
    }
    ul::App::init(ul::ServerConfig::from_json(drogon::app().getCustomConfig()["uberlite"]));
    {
        auto& cfg = ul::App::get().cfg;
        if (!cfg.auth_enabled) LOG_WARN << "authentication is DISABLED (auth_enabled=false): every request acts as admin";
        else if (cfg.jwt_secret.size() < 32 || cfg.jwt_secret.rfind("change-me", 0) == 0)
            LOG_WARN << "using the default/weak JWT secret: set UL_JWT_SECRET (>= 32 random bytes) outside local dev";
    }
    ul::register_http_routes();
    // Over TLS, tell browsers to never fall back to plain HTTP for this host.
    drogon::app().registerPostHandlingAdvice([](const drogon::HttpRequestPtr& req, const drogon::HttpResponsePtr& resp) {
        if (req->isOnSecureConnection()) resp->addHeader("Strict-Transport-Security", "max-age=31536000");
    });
    drogon::app().registerBeginningAdvice([] { ul::App::get().on_started(); });
    // Graceful shutdown order: our threads first, then Drogon's clients.
    auto quit = [] {
        ul::App::get().begin_shutdown();
        drogon::app().quit();
    };
    drogon::app().setTermSignalHandler(quit);
    drogon::app().setIntSignalHandler(quit);

    LOG_INFO << "ride-booking server listening (config: " << cfg_path << ")";
    drogon::app().run();  // blocks until SIGINT/SIGTERM

    ul::App::get().shutdown();
    return 0;
}
