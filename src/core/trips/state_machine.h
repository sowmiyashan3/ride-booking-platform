// Trip lifecycle as a compile-time transition table.
//
//   REQUESTED --match--> MATCHED --arrive--> DRIVER_ARRIVED --start--> IN_PROGRESS --end--> COMPLETED
//       |                   |                      |
//       +-expire-> EXPIRED  +------cancel----------+---------> CANCELLED
//       +-cancel-> CANCELLED
//
// Every transition says WHO may trigger it. The database enforces the same rule
// with "UPDATE ... WHERE state = <from>", so two concurrent transitions can never
// both succeed (optimistic concurrency).
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

namespace ul {

enum class TripState : uint8_t { Requested, Matched, DriverArrived, InProgress, Completed, Cancelled, Expired };
enum class TripEvent : uint8_t { Match, Arrive, Start, End, Cancel, Expire };
enum class Actor : uint8_t { Rider = 1, Driver = 2, System = 4 };

struct Transition {
    TripState from;
    TripEvent event;
    TripState to;
    uint8_t actors;  // bitmask of Actor
};

constexpr uint8_t operator|(Actor a, Actor b) { return static_cast<uint8_t>(a) | static_cast<uint8_t>(b); }
constexpr uint8_t bit(Actor a) { return static_cast<uint8_t>(a); }

inline constexpr std::array<Transition, 9> kTransitions{{
    {TripState::Requested, TripEvent::Match, TripState::Matched, bit(Actor::System)},
    {TripState::Requested, TripEvent::Cancel, TripState::Cancelled, Actor::Rider | Actor::System},
    {TripState::Requested, TripEvent::Expire, TripState::Expired, bit(Actor::System)},
    {TripState::Matched, TripEvent::Arrive, TripState::DriverArrived, bit(Actor::Driver)},
    {TripState::Matched, TripEvent::Cancel, TripState::Cancelled, Actor::Rider | Actor::Driver},
    {TripState::DriverArrived, TripEvent::Start, TripState::InProgress, bit(Actor::Driver)},
    {TripState::DriverArrived, TripEvent::Cancel, TripState::Cancelled, Actor::Rider | Actor::Driver},
    {TripState::InProgress, TripEvent::End, TripState::Completed, bit(Actor::Driver)},
    // A rider may not cancel an in-progress trip; only the driver can end it.
    {TripState::InProgress, TripEvent::Cancel, TripState::Cancelled, bit(Actor::System)},
}};

constexpr std::optional<TripState> next_state(TripState from, TripEvent ev, Actor who) {
    for (const auto& t : kTransitions)
        if (t.from == from && t.event == ev) {
            if (t.actors & bit(who)) return t.to;
            return std::nullopt;
        }
    return std::nullopt;
}

constexpr bool is_terminal(TripState s) {
    return s == TripState::Completed || s == TripState::Cancelled || s == TripState::Expired;
}
constexpr bool driver_assigned(TripState s) {
    return s == TripState::Matched || s == TripState::DriverArrived || s == TripState::InProgress;
}

// Compile-time checks: the table is validated before the program even runs.
static_assert(next_state(TripState::Requested, TripEvent::Match, Actor::System) == TripState::Matched);
static_assert(!next_state(TripState::Requested, TripEvent::Match, Actor::Rider).has_value());
static_assert(!next_state(TripState::Completed, TripEvent::Cancel, Actor::Rider).has_value());
static_assert(!next_state(TripState::InProgress, TripEvent::Cancel, Actor::Rider).has_value());

constexpr std::string_view to_string(TripState s) {
    switch (s) {
        case TripState::Requested: return "REQUESTED";
        case TripState::Matched: return "MATCHED";
        case TripState::DriverArrived: return "DRIVER_ARRIVED";
        case TripState::InProgress: return "IN_PROGRESS";
        case TripState::Completed: return "COMPLETED";
        case TripState::Cancelled: return "CANCELLED";
        case TripState::Expired: return "EXPIRED";
    }
    return "?";
}

constexpr std::optional<TripState> trip_state_from(std::string_view s) {
    for (auto st : {TripState::Requested, TripState::Matched, TripState::DriverArrived, TripState::InProgress,
                    TripState::Completed, TripState::Cancelled, TripState::Expired})
        if (to_string(st) == s) return st;
    return std::nullopt;
}

constexpr std::string_view to_string(Actor a) {
    switch (a) {
        case Actor::Rider: return "rider";
        case Actor::Driver: return "driver";
        case Actor::System: return "system";
    }
    return "?";
}

constexpr std::optional<TripEvent> trip_event_from(std::string_view s) {
    if (s == "arrived") return TripEvent::Arrive;
    if (s == "start") return TripEvent::Start;
    if (s == "end") return TripEvent::End;
    if (s == "cancel") return TripEvent::Cancel;
    return std::nullopt;
}

}  // namespace ul
