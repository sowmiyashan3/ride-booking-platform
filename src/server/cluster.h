// several servers as one system: each owns part of the city, riders get 307 redirects, pushes go through Redis
#pragma once

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/nosql/RedisSubscriber.h>

#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/cluster/shard_map.h"

namespace ul {

struct ClusterConfig {
    int node_id = 0;
    std::vector<std::string> nodes;  // base URL of every node, as clients reach it ("http://10.0.0.5:8080")
    int shard_resolution = 6;
};

class Cluster {
public:
    void init(const ClusterConfig& c);
    bool enabled() const { return map_.clustered(); }
    uint32_t self() const { return self_; }
    uint32_t size() const { return map_.nodes(); }
    const std::string& url(uint32_t node) const { return urls_[node]; }
    const ShardMap& map() const { return map_; }

    uint32_t owner(double lat, double lng) const { return map_.owner_of(lat, lng); }
    bool owns(double lat, double lng) const { return !enabled() || owner(lat, lng) == self_; }

    // 307 to the same path (and query) on `node`, with a JSON body naming it.
    drogon::HttpResponsePtr redirect(uint32_t node, const drogon::HttpRequestPtr& req) const;

    // Rider pushes across nodes.
    void start();                                         // subscribe to this node's channel
    void rider_connected(int64_t rider_id);
    void rider_disconnected(int64_t rider_id);
    // send to the rider's socket here or relay to the node they're on (cacheable for live positions)
    void send_to_rider(int64_t rider_id, std::string payload, bool cacheable);

private:
    void relay(uint32_t node, int64_t rider_id, const std::string& payload);
    ShardMap map_;
    uint32_t self_ = 0;
    std::vector<std::string> urls_;
    std::shared_ptr<drogon::nosql::RedisSubscriber> sub_;
    struct Cached {
        uint32_t node;
        int64_t until_ms;
    };
    std::mutex cache_mu_;
    std::unordered_map<int64_t, Cached> presence_cache_;
};

}  // namespace ul
