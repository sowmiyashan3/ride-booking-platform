// Sharded LRU cache.
//
// Pillar 1 + 3: one big LRU behind one mutex becomes a bottleneck when many
// threads hit it. We split keys across N independent shards (each with its own
// mutex, list and hash map), so threads only contend when they touch the same shard.
// Used for the Idempotency-Key -> response cache.
#pragma once

#include <cstddef>
#include <functional>
#include <list>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ul {

template <typename K, typename V, typename Hash = std::hash<K>>
class ShardedLru {
public:
    ShardedLru(std::size_t total_capacity, std::size_t shards = 16)
        : shards_(shards), per_shard_cap_((total_capacity + shards - 1) / shards) {}

    std::optional<V> get(const K& key) {
        auto& s = shard_for(key);
        std::lock_guard<std::mutex> lk(s.mu);
        auto it = s.map.find(key);
        if (it == s.map.end()) {
            ++s.misses;
            return std::nullopt;
        }
        s.items.splice(s.items.begin(), s.items, it->second);  // move to front (most recent)
        ++s.hits;
        return it->second->second;
    }

    void put(const K& key, V value) {
        auto& s = shard_for(key);
        std::lock_guard<std::mutex> lk(s.mu);
        auto it = s.map.find(key);
        if (it != s.map.end()) {
            it->second->second = std::move(value);
            s.items.splice(s.items.begin(), s.items, it->second);
            return;
        }
        s.items.emplace_front(key, std::move(value));
        s.map[key] = s.items.begin();
        if (s.items.size() > per_shard_cap_) {  // evict least recently used
            s.map.erase(s.items.back().first);
            s.items.pop_back();
        }
    }

    bool erase(const K& key) {
        auto& s = shard_for(key);
        std::lock_guard<std::mutex> lk(s.mu);
        auto it = s.map.find(key);
        if (it == s.map.end()) return false;
        s.items.erase(it->second);
        s.map.erase(it);
        return true;
    }

    std::size_t size() const {
        std::size_t n = 0;
        for (auto& s : shards_) {
            std::lock_guard<std::mutex> lk(s.mu);
            n += s.items.size();
        }
        return n;
    }

    std::pair<uint64_t, uint64_t> hits_misses() const {
        uint64_t h = 0, m = 0;
        for (auto& s : shards_) {
            std::lock_guard<std::mutex> lk(s.mu);
            h += s.hits;
            m += s.misses;
        }
        return {h, m};
    }

private:
    struct Shard {
        mutable std::mutex mu;
        std::list<std::pair<K, V>> items;
        std::unordered_map<K, typename std::list<std::pair<K, V>>::iterator, Hash> map;
        uint64_t hits = 0, misses = 0;
    };
    Shard& shard_for(const K& key) {
        // mix the hash so shard choice doesn't use the same bits as the inner map
        std::size_t h = Hash{}(key) * 0x9E3779B97F4A7C15ull;
        return shards_[(h >> 32) % shards_.size()];
    }

    std::vector<Shard> shards_;
    std::size_t per_shard_cap_;
};

}  // namespace ul
