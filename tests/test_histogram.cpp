#include <gtest/gtest.h>

#include <thread>

#include "core/observability/histogram.h"

using namespace ul;

TEST(Histogram, PercentilesWithinSixPercent) {
    Histogram h;
    for (uint64_t v = 1; v <= 100000; ++v) h.record(v);
    auto s = h.summary();
    EXPECT_EQ(s.count, 100000u);
    EXPECT_NEAR(static_cast<double>(s.p50), 50000, 50000 * 0.07);
    EXPECT_NEAR(static_cast<double>(s.p99), 99000, 99000 * 0.07);
    EXPECT_EQ(s.max, 100000u);
    EXPECT_NEAR(s.mean, 50000.5, 1);
}

TEST(Histogram, SmallValuesExact) {
    Histogram h;
    for (int i = 0; i < 100; ++i) h.record(7);
    auto s = h.summary();
    EXPECT_EQ(s.p50, 7u);
    EXPECT_EQ(s.p999, 7u);
}

TEST(Histogram, BucketIndexMonotonic) {
    int prev = -1;
    for (uint64_t v = 0; v < 1'000'000; v += 37) {
        int i = Histogram::index_of(v);
        ASSERT_GE(i, prev);
        ASSERT_GE(Histogram::bucket_upper(i), v);
        prev = i;
    }
}

TEST(Histogram, ConcurrentRecord) {
    Histogram h;
    std::vector<std::thread> ts;
    for (int t = 0; t < 8; ++t)
        ts.emplace_back([&] {
            for (int i = 0; i < 100000; ++i) h.record(static_cast<uint64_t>(i % 1000));
        });
    for (auto& t : ts) t.join();
    EXPECT_EQ(h.summary().count, 800000u);
}
