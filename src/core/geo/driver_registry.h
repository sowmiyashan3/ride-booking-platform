// In-memory table of drivers.
//
// Each Driver lives at a fixed index for the process lifetime (no reallocation),
// so any thread can hold a reference without locks.
//
// Concurrency rules:
//   * state       : atomic; changed ONLY via compare-and-swap (try_transition).
//                   IDLE -> RESERVED is how a matcher claims a driver. If two
//                   matchers race, exactly one CAS wins: no double booking.
//   * position    : written by exactly one shard thread, read by many threads
//                   through a seqlock (readers retry if a write was in progress).
//   * last_ping_* : owned by the shard thread (single writer, no atomics needed).
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string_view>
#include <unordered_map>

namespace ul {

enum class DriverState : uint8_t { Offline = 0, Idle = 1, Reserved = 2, OnTrip = 3 };

inline std::string_view to_string(DriverState s) {
    switch (s) {
        case DriverState::Offline: return "OFFLINE";
        case DriverState::Idle: return "IDLE";
        case DriverState::Reserved: return "RESERVED";
        case DriverState::OnTrip: return "ON_TRIP";
    }
    return "?";
}

struct Position {
    double lat = 0, lng = 0;
    int64_t ts_ms = 0;
};

struct Driver {
    int64_t id = 0;  // external driver id; immutable after registration

    std::atomic<uint8_t> state{static_cast<uint8_t>(DriverState::Offline)};
    std::atomic<int64_t> trip_id{0};      // trip offered/assigned (0 = none)
    // Step of the assigned trip (a ul::TripState value; kNoTripState = none). Sent to the
    // driver on reconnect so the app resumes at the right step instead of guessing.
    static constexpr uint8_t kNoTripState = 255;
    std::atomic<uint8_t> trip_state{kNoTripState};
    std::atomic<int64_t> rider_watch{0};  // rider who receives this driver's live location
    std::atomic<uint64_t> cell{0};        // current H3 cell (0 = unknown)
    std::atomic<bool> dirty{false};       // position changed since last Redis flush
    std::atomic<bool> connected{false};
    std::atomic<bool> handoff_check{false};  // cluster: re-check area ownership on the next ping

    // shard-thread-owned
    uint64_t last_ping_seq = 0;
    int64_t last_ping_ts_ms = 0;

    DriverState get_state() const { return static_cast<DriverState>(state.load(std::memory_order_acquire)); }

    // The ONLY way to change state. Returns true if we won.
    bool try_transition(DriverState from, DriverState to) {
        auto f = static_cast<uint8_t>(from);
        return state.compare_exchange_strong(f, static_cast<uint8_t>(to), std::memory_order_acq_rel);
    }

    void force_state(DriverState s) { state.store(static_cast<uint8_t>(s), std::memory_order_release); }

    // --- seqlock: single writer ---
    void write_position(double lat, double lng, int64_t ts_ms) {
        uint32_t s = pos_seq_.load(std::memory_order_relaxed);
        pos_seq_.store(s + 1, std::memory_order_relaxed);  // odd = write in progress
        std::atomic_thread_fence(std::memory_order_release);
        lat_.store(lat, std::memory_order_relaxed);
        lng_.store(lng, std::memory_order_relaxed);
        ts_.store(ts_ms, std::memory_order_relaxed);
        pos_seq_.store(s + 2, std::memory_order_release);  // even = stable
    }

    // --- seqlock: many readers, never block the writer ---
    Position read_position() const {
        Position p;
        for (;;) {
            uint32_t s1 = pos_seq_.load(std::memory_order_acquire);
            if (s1 & 1u) continue;
            p.lat = lat_.load(std::memory_order_relaxed);
            p.lng = lng_.load(std::memory_order_relaxed);
            p.ts_ms = ts_.load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (pos_seq_.load(std::memory_order_relaxed) == s1) return p;
        }
    }

    bool has_position() const { return ts_.load(std::memory_order_acquire) != 0; }

private:
    std::atomic<uint32_t> pos_seq_{0};
    std::atomic<double> lat_{0}, lng_{0};
    std::atomic<int64_t> ts_{0};
};

class DriverRegistry {
public:
    explicit DriverRegistry(uint32_t capacity) : capacity_(capacity), drivers_(new Driver[capacity]) {}

    // Find or create the slot for an external driver id. Thread-safe.
    std::optional<uint32_t> get_or_register(int64_t driver_id) {
        {
            std::shared_lock lk(mu_);
            auto it = index_.find(driver_id);
            if (it != index_.end()) return it->second;
        }
        std::unique_lock lk(mu_);
        auto it = index_.find(driver_id);
        if (it != index_.end()) return it->second;
        uint32_t n = size_.load(std::memory_order_relaxed);
        if (n >= capacity_) return std::nullopt;
        drivers_[n].id = driver_id;
        index_.emplace(driver_id, n);
        size_.store(n + 1, std::memory_order_release);  // publish
        return n;
    }

    std::optional<uint32_t> find(int64_t driver_id) const {
        std::shared_lock lk(mu_);
        auto it = index_.find(driver_id);
        if (it == index_.end()) return std::nullopt;
        return it->second;
    }

    Driver& at(uint32_t idx) { return drivers_[idx]; }
    const Driver& at(uint32_t idx) const { return drivers_[idx]; }
    uint32_t size() const { return size_.load(std::memory_order_acquire); }
    uint32_t capacity() const { return capacity_; }

private:
    const uint32_t capacity_;
    std::unique_ptr<Driver[]> drivers_;
    std::atomic<uint32_t> size_{0};
    mutable std::shared_mutex mu_;
    std::unordered_map<int64_t, uint32_t> index_;
};

}  // namespace ul
