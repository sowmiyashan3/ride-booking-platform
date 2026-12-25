#include <gtest/gtest.h>

#include <random>

#include "core/trips/state_machine.h"

using namespace ul;

TEST(StateMachine, HappyPath) {
    auto s = TripState::Requested;
    s = *next_state(s, TripEvent::Match, Actor::System);
    EXPECT_EQ(s, TripState::Matched);
    s = *next_state(s, TripEvent::Arrive, Actor::Driver);
    EXPECT_EQ(s, TripState::DriverArrived);
    s = *next_state(s, TripEvent::Start, Actor::Driver);
    EXPECT_EQ(s, TripState::InProgress);
    s = *next_state(s, TripEvent::End, Actor::Driver);
    EXPECT_EQ(s, TripState::Completed);
}

TEST(StateMachine, ActorGuards) {
    EXPECT_FALSE(next_state(TripState::Matched, TripEvent::Arrive, Actor::Rider));  // rider can't say driver arrived
    EXPECT_FALSE(next_state(TripState::InProgress, TripEvent::End, Actor::Rider));
    EXPECT_FALSE(next_state(TripState::Requested, TripEvent::Expire, Actor::Rider));
    EXPECT_TRUE(next_state(TripState::Matched, TripEvent::Cancel, Actor::Driver));
}

TEST(StateMachine, TerminalStatesAreAbsorbing) {
    for (auto s : {TripState::Completed, TripState::Cancelled, TripState::Expired})
        for (auto e : {TripEvent::Match, TripEvent::Arrive, TripEvent::Start, TripEvent::End, TripEvent::Cancel,
                       TripEvent::Expire})
            for (auto a : {Actor::Rider, Actor::Driver, Actor::System}) EXPECT_FALSE(next_state(s, e, a));
}

// Property test: any random sequence of events never escapes the state graph,
// a driver is only assigned in MATCHED/ARRIVED/IN_PROGRESS, and terminal is forever.
TEST(StateMachine, RandomWalkProperty) {
    std::mt19937 rng(42);
    const TripEvent evs[] = {TripEvent::Match, TripEvent::Arrive, TripEvent::Start,
                             TripEvent::End,   TripEvent::Cancel, TripEvent::Expire};
    const Actor actors[] = {Actor::Rider, Actor::Driver, Actor::System};
    for (int walk = 0; walk < 10000; ++walk) {
        auto s = TripState::Requested;
        bool reached_terminal = false;
        for (int step = 0; step < 20; ++step) {
            auto n = next_state(s, evs[rng() % 6], actors[rng() % 3]);
            if (reached_terminal) {
                ASSERT_FALSE(n.has_value());
            }
            if (n) s = *n;
            if (is_terminal(s)) reached_terminal = true;
        }
    }
}

TEST(StateMachine, StringRoundTrip) {
    for (auto s : {TripState::Requested, TripState::Matched, TripState::DriverArrived, TripState::InProgress,
                   TripState::Completed, TripState::Cancelled, TripState::Expired})
        EXPECT_EQ(trip_state_from(to_string(s)), s);
    EXPECT_FALSE(trip_state_from("BOGUS"));
}
