// Running several uber-lite servers as one system.
//
// Each server ("node") owns part of the city (core/cluster/shard_map.h): it holds
// the live positions of the drivers there and matches the trips that start there.
// Postgres and Redis are shared.
//
//   riders   POST /v1/quotes and /v1/trips go to the owner of the pickup point. A node
//            that gets one for another node's area answers 307 Temporary Redirect
//            (Location = the owner's URL), so a client that doesn't know the map
//            still ends up in the right place. GET /v1/cluster/owner?lat=&lng= tells
//            a client the owner directly.
//   drivers  connect to the owner of where they are. A FREE driver who drives into
//            another node's area is told {"type":"handoff","node":url} and reconnects
//            there. A driver on a trip stays with the trip's node until it ends.
//   pushes   a rider's WebSocket may be on any node. The trip's node sends trip
//            updates and the live car position to wherever the rider is connected:
//            each node records "rider R is connected here" in Redis
//            (HSET ul:rider_node), and the sender PUBLISHes to that node's channel
//            (ul:node:<id>), which the node relays to the rider's socket.
//   trips    every trip row records the node that owns it (trips.node_id). On restart
//            a node recovers only its own trips.
//
// Correctness does not depend on the routing being perfect: even if two nodes
// somehow both matched one driver, the database's one_active_trip_per_driver index
// would refuse the second assignment.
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
    // Sends to the rider's socket on this node, or relays it to the node they're on.
    // `cacheable` (live positions, 1/s): may use a few-seconds-old presence entry.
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
