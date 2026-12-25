// Fare calculation. All money is integer cents: never use floating point for money
// (0.1 + 0.2 != 0.3). Surge is an integer "x100" multiplier: 150 means 1.5x.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace ul {

struct FareConfig {
    int64_t base_cents = 250;
    int64_t per_km_cents = 120;
    int64_t per_min_cents = 25;
    int64_t min_fare_cents = 600;
    int64_t booking_fee_cents = 150;  // not multiplied by surge
    double road_factor = 1.3;         // straight line -> road distance estimate
    double avg_speed_mps = 8.33;      // ~30 km/h city average
};

struct FareEstimate {
    int64_t distance_m = 0;
    int64_t duration_s = 0;
    int64_t fare_cents = 0;
    int surge_x100 = 100;
};

// Rounded integer division (half up) for non-negative values.
constexpr int64_t div_round(int64_t a, int64_t b) { return (a + b / 2) / b; }

inline FareEstimate estimate_fare(const FareConfig& c, double straight_line_m, int surge_x100) {
    FareEstimate f;
    f.surge_x100 = std::max(100, surge_x100);
    f.distance_m = static_cast<int64_t>(std::llround(std::max(0.0, straight_line_m) * c.road_factor));
    f.duration_s = static_cast<int64_t>(std::llround(static_cast<double>(f.distance_m) / c.avg_speed_mps));
    int64_t subtotal = c.base_cents + div_round(c.per_km_cents * f.distance_m, 1000) +
                       div_round(c.per_min_cents * f.duration_s, 60);
    subtotal = std::max(subtotal, c.min_fare_cents);
    f.fare_cents = div_round(subtotal * f.surge_x100, 100) + c.booking_fee_cents;
    return f;
}

}  // namespace ul
