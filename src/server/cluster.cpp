#include "server/cluster.h"

#include <drogon/HttpAppFramework.h>
#include <drogon/nosql/RedisClient.h>
#include <trantor/utils/Logger.h>

#include <stdexcept>

#include "core/observability/metrics.h"
#include "server/app.h"

using namespace drogon;

namespace ul {

namespace {
nosql::RedisClientPtr redis_or_null() {
    try {
        return app().getRedisClient("default");
    } catch (...) {
        return nullptr;
    }
}
}  // namespace

void Cluster::init(const ClusterConfig& c) {
    urls_ = c.nodes;
    uint32_t n = static_cast<uint32_t>(std::max<std::size_t>(1, c.nodes.size()));
    if (c.shard_resolution < 0 || c.shard_resolution > 7)
        throw std::runtime_error("cluster.shard_resolution must be 0..7 (no coarser than the res-7 matching zones)");
    if (n > 1 && (c.node_id < 0 || static_cast<uint32_t>(c.node_id) >= n))
        throw std::runtime_error("cluster.node_id must index cluster.nodes");
    map_ = ShardMap(n, c.shard_resolution);
    self_ = n > 1 ? static_cast<uint32_t>(c.node_id) : 0;
    if (urls_.empty()) urls_.push_back("");
}

HttpResponsePtr Cluster::redirect(uint32_t node, const HttpRequestPtr& req) const {
    std::string loc = urls_[node] + req->path();
    if (!req->query().empty()) loc += "?" + req->query();
    Json::Value j;
    j["error"] = "wrong_node";
    j["node"] = static_cast<Json::UInt>(node);
    j["url"] = urls_[node];
    auto r = HttpResponse::newHttpJsonResponse(j);
    r->setStatusCode(k307TemporaryRedirect);  // 307: the client repeats the SAME method and body
    r->addHeader("Location", loc);
    metrics().cluster_redirects.fetch_add(1, std::memory_order_relaxed);
    return r;
}

void Cluster::start() {
    if (!enabled()) return;
    auto redis = redis_or_null();
    if (!redis) {
        LOG_ERROR << "cluster mode needs Redis for cross-node rider pushes";
        return;
    }
    sub_ = redis->newSubscriber();
    sub_->subscribe("ul:node:" + std::to_string(self_), [](const std::string&, const std::string& msg) {
        auto nl = msg.find('\n');  // "<rider_id>\n<payload>"
        if (nl == std::string::npos) return;
        int64_t rider = std::atoll(msg.substr(0, nl).c_str());
        if (auto c = App::get().rider_conns.get(rider)) {
            c->send(msg.data() + nl + 1, msg.size() - nl - 1);
            metrics().cluster_pushes_delivered.fetch_add(1, std::memory_order_relaxed);
        }
    });
    LOG_INFO << "cluster: node " << self_ << " of " << size() << " (" << urls_[self_] << "), shards at H3 res "
             << map_.resolution();
}

void Cluster::rider_connected(int64_t rider_id) {
    if (!enabled()) return;
    if (auto redis = redis_or_null())
        redis->execCommandAsync([](const nosql::RedisResult&) {}, [](const std::exception&) {},
                                "HSET ul:rider_node %lld %u", static_cast<long long>(rider_id), self_);
}

void Cluster::rider_disconnected(int64_t rider_id) {
    if (!enabled()) return;
    // Only clear the entry if it still points here (the rider may have moved on).
    if (auto redis = redis_or_null())
        redis->execCommandAsync(
            [](const nosql::RedisResult&) {}, [](const std::exception&) {},
            "EVAL %s 1 ul:rider_node %lld %u",
            "if redis.call('HGET', KEYS[1], ARGV[1]) == ARGV[2] then return redis.call('HDEL', KEYS[1], ARGV[1]) end return 0",
            static_cast<long long>(rider_id), self_);
}

void Cluster::relay(uint32_t node, int64_t rider_id, const std::string& payload) {
    if (node == self_) return;  // they're not here after all: nothing to do
    auto redis = redis_or_null();
    if (!redis) return;
    std::string msg = std::to_string(rider_id) + "\n" + payload;
    redis->execCommandAsync([](const nosql::RedisResult&) {}, [](const std::exception&) {}, "PUBLISH ul:node:%u %b",
                            node, msg.data(), msg.size());
    metrics().cluster_pushes_relayed.fetch_add(1, std::memory_order_relaxed);
}

void Cluster::send_to_rider(int64_t rider_id, std::string payload, bool cacheable) {
    if (auto c = App::get().rider_conns.get(rider_id)) {
        c->send(payload);
        return;
    }
    if (!enabled()) return;
    int64_t now = wall_ms();
    if (cacheable) {
        std::lock_guard<std::mutex> lk(cache_mu_);
        auto it = presence_cache_.find(rider_id);
        if (it != presence_cache_.end() && it->second.until_ms > now) {
            relay(it->second.node, rider_id, payload);
            return;
        }
    }
    auto redis = redis_or_null();
    if (!redis) return;
    redis->execCommandAsync(
        [this, rider_id, payload = std::move(payload), now](const nosql::RedisResult& r) {
            if (r.type() == nosql::RedisResultType::kNil) return;  // rider has no socket anywhere
            uint32_t node = static_cast<uint32_t>(std::atoi(r.asString().c_str()));
            if (node >= size()) return;
            {
                std::lock_guard<std::mutex> lk(cache_mu_);
                if (presence_cache_.size() > 200000) presence_cache_.clear();
                presence_cache_[rider_id] = {node, now + 5000};
            }
            relay(node, rider_id, payload);
        },
        [](const std::exception& e) { LOG_WARN << "rider presence: " << e.what(); }, "HGET ul:rider_node %lld",
        static_cast<long long>(rider_id));
}

}  // namespace ul
