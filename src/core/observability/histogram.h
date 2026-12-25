// Lock-free latency histogram (HDR-style log-linear buckets).
//
// Pillar 8 (observability): every hot path records its latency here. record()
// is a single relaxed atomic increment, so it is safe to call from any thread at
// millions of ops/sec. Buckets: each power of two is split into 16 linear
// sub-buckets, so any reported percentile is within ~6% of the true value.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace ul {

class Histogram {
public:
    static constexpr int kSubBits = 4;
    static constexpr int kSub = 1 << kSubBits;           // 16 sub-buckets
    static constexpr int kMaxExp = 44;                   // up to ~2^44 (microseconds: ~200 days)
    static constexpr int kBuckets = kSub + (kMaxExp - kSubBits) * kSub;

    void record(uint64_t v) {
        counts_[index_of(v)].fetch_add(1, std::memory_order_relaxed);
        count_.fetch_add(1, std::memory_order_relaxed);
        sum_.fetch_add(v, std::memory_order_relaxed);
        uint64_t m = max_.load(std::memory_order_relaxed);
        while (v > m && !max_.compare_exchange_weak(m, v, std::memory_order_relaxed)) {
        }
    }

    struct Summary {
        uint64_t count = 0;
        double mean = 0;
        uint64_t p50 = 0, p90 = 0, p99 = 0, p999 = 0, max = 0;
    };

    // Snapshot + percentiles. Concurrent record()s may be partially included; fine for metrics.
    Summary summary() const {
        std::vector<uint64_t> c(kBuckets);
        uint64_t total = 0;
        for (int i = 0; i < kBuckets; ++i) {
            c[i] = counts_[i].load(std::memory_order_relaxed);
            total += c[i];
        }
        Summary s;
        s.count = total;
        if (total == 0) return s;
        s.mean = static_cast<double>(sum_.load(std::memory_order_relaxed)) / static_cast<double>(count_.load(std::memory_order_relaxed) ? count_.load(std::memory_order_relaxed) : 1);
        s.max = max_.load(std::memory_order_relaxed);
        s.p50 = std::min(s.max, value_at(c, total, 0.50));
        s.p90 = std::min(s.max, value_at(c, total, 0.90));
        s.p99 = std::min(s.max, value_at(c, total, 0.99));
        s.p999 = std::min(s.max, value_at(c, total, 0.999));
        return s;
    }

    uint64_t count() const { return count_.load(std::memory_order_relaxed); }

    void reset() {
        for (auto& c : counts_) c.store(0, std::memory_order_relaxed);
        count_.store(0);
        sum_.store(0);
        max_.store(0);
    }

    static int index_of(uint64_t v) {
        if (v < static_cast<uint64_t>(kSub)) return static_cast<int>(v);
        int exp = 63 - __builtin_clzll(v);  // floor(log2 v), >= kSubBits
        if (exp >= kMaxExp) return kBuckets - 1;
        int sub = static_cast<int>((v >> (exp - kSubBits)) & (kSub - 1));
        return kSub + (exp - kSubBits) * kSub + sub;
    }

    // Upper bound (exclusive) of a bucket -> conservative percentile.
    static uint64_t bucket_upper(int idx) {
        if (idx < kSub) return static_cast<uint64_t>(idx);
        int e = (idx - kSub) / kSub + kSubBits;
        int sub = (idx - kSub) % kSub;
        return (static_cast<uint64_t>(kSub + sub + 1) << (e - kSubBits)) - 1;
    }

private:
    static uint64_t value_at(const std::vector<uint64_t>& c, uint64_t total, double q) {
        uint64_t rank = static_cast<uint64_t>(q * static_cast<double>(total));
        if (rank >= total) rank = total - 1;
        uint64_t seen = 0;
        for (int i = 0; i < kBuckets; ++i) {
            seen += c[i];
            if (seen > rank) return bucket_upper(i);
        }
        return bucket_upper(kBuckets - 1);
    }

    std::array<std::atomic<uint64_t>, kBuckets> counts_{};
    std::atomic<uint64_t> count_{0}, sum_{0}, max_{0};
};

}  // namespace ul
