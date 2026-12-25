#include <gtest/gtest.h>

#include <atomic>
#include <memory_resource>
#include <set>
#include <thread>
#include <vector>

#include "core/concurrency/arena.h"
#include "core/concurrency/ebr.h"
#include "core/concurrency/mpmc_queue.h"
#include "core/concurrency/sharded_lru.h"
#include "core/geo/driver_registry.h"

using namespace ul;

TEST(MpmcQueue, FifoSingleThread) {
    BoundedMpmcQueue<int> q(4);
    EXPECT_TRUE(q.try_push(1));
    EXPECT_TRUE(q.try_push(2));
    int v;
    EXPECT_TRUE(q.try_pop(v));
    EXPECT_EQ(v, 1);
    EXPECT_TRUE(q.try_pop(v));
    EXPECT_EQ(v, 2);
    EXPECT_FALSE(q.try_pop(v));
}

TEST(MpmcQueue, FullReturnsFalse) {
    BoundedMpmcQueue<int> q(4);
    for (int i = 0; i < 4; ++i) EXPECT_TRUE(q.try_push(i));
    EXPECT_FALSE(q.try_push(99));
}

// Many producers, one consumer: every item arrives exactly once, and each
// producer's items arrive in the order it pushed them.
TEST(MpmcQueue, MultiProducerExactlyOnceInOrder) {
    constexpr int kProducers = 8, kPerProducer = 50000;
    BoundedMpmcQueue<uint64_t> q(1024);
    std::vector<std::thread> producers;
    for (int p = 0; p < kProducers; ++p)
        producers.emplace_back([&, p] {
            for (uint64_t i = 0; i < kPerProducer; ++i) {
                uint64_t item = (static_cast<uint64_t>(p) << 32) | i;
                while (!q.try_push(item)) std::this_thread::yield();
            }
        });
    std::vector<int64_t> last(kProducers, -1);
    uint64_t received = 0;
    while (received < static_cast<uint64_t>(kProducers) * kPerProducer) {
        uint64_t item;
        if (!q.try_pop(item)) continue;
        int p = static_cast<int>(item >> 32);
        int64_t i = static_cast<int64_t>(item & 0xffffffff);
        ASSERT_EQ(i, last[p] + 1) << "producer " << p << " out of order";
        last[p] = i;
        ++received;
    }
    for (auto& t : producers) t.join();
    for (int p = 0; p < kProducers; ++p) EXPECT_EQ(last[p], kPerProducer - 1);
}

// THE core invariant of the whole system: when many matchers race to reserve
// the same driver, exactly one wins.
TEST(DriverReservation, ExactlyOneWinnerPerRound) {
    Driver d;
    constexpr int kThreads = 8, kRounds = 20000;
    std::atomic<int> round{0};
    std::atomic<int> winners_this_round{0};
    std::atomic<int> total_wins{0};
    std::atomic<int> arrived{0};
    std::vector<std::thread> ts;
    d.force_state(DriverState::Idle);
    for (int t = 0; t < kThreads; ++t)
        ts.emplace_back([&] {
            for (int r = 0; r < kRounds; ++r) {
                while (round.load() < r) std::this_thread::yield();
                if (d.try_transition(DriverState::Idle, DriverState::Reserved)) {
                    winners_this_round.fetch_add(1);
                    total_wins.fetch_add(1);
                }
                if (arrived.fetch_add(1) + 1 == kThreads * (r + 1)) {  // last thread of the round
                    ASSERT_EQ(winners_this_round.exchange(0), 1);
                    d.force_state(DriverState::Idle);
                    round.store(r + 1);
                }
            }
        });
    for (auto& t : ts) t.join();
    EXPECT_EQ(total_wins.load(), kRounds);
}

TEST(Seqlock, ReadersNeverSeeTornPosition) {
    Driver d;
    std::atomic<bool> stop{false};
    std::thread writer([&] {
        for (int i = 1; i < 200000; ++i) d.write_position(i, -i, i);  // lat == -lng == ts
        stop = true;
    });
    std::vector<std::thread> readers;
    for (int r = 0; r < 3; ++r)
        readers.emplace_back([&] {
            while (!stop.load()) {
                Position p = d.read_position();
                ASSERT_EQ(p.lat, -p.lng);
                ASSERT_EQ(static_cast<int64_t>(p.lat), p.ts_ms);
            }
        });
    writer.join();
    for (auto& t : readers) t.join();
}

TEST(Ebr, NoUseAfterFreeUnderChurn) {
    struct Obj {
        std::atomic<uint64_t> magic{0xC0FFEE};
        ~Obj() { magic.store(0xDEAD); }
    };
    EpochManager ebr;
    std::atomic<Obj*> cur{new Obj};
    std::atomic<bool> stop{false};
    std::vector<std::thread> readers;
    for (int i = 0; i < 4; ++i)
        readers.emplace_back([&] {
            while (!stop.load()) {
                auto g = ebr.pin();
                Obj* o = cur.load();
                ASSERT_EQ(o->magic.load(), 0xC0FFEEu);  // ASan would also flag a freed read
            }
        });
    for (int i = 0; i < 20000; ++i) {
        Obj* old = cur.exchange(new Obj);
        ebr.retire([old] { delete old; });
        if (i % 16 == 0) ebr.try_reclaim();
    }
    stop = true;
    for (auto& t : readers) t.join();
    ebr.try_reclaim();
    EXPECT_EQ(ebr.pending(), 0u);
    delete cur.load();
}

TEST(Arena, BumpAndReset) {
    Arena a(1024);
    std::pmr::vector<int> v(&a);
    for (int i = 0; i < 1000; ++i) v.push_back(i);  // grows past first block
    EXPECT_GT(a.block_count(), 1u);
    v.clear();
    v.shrink_to_fit();
    a.reset();
    EXPECT_EQ(a.block_count(), 1u);
    EXPECT_EQ(a.bytes_in_use(), 0u);
    std::pmr::vector<int> w(&a);
    w.reserve(16);
    EXPECT_GT(a.bytes_in_use(), 0u);
}

TEST(ShardedLru, EvictsLeastRecentlyUsed) {
    ShardedLru<int, int> c(2, 1);  // 1 shard, capacity 2 -> deterministic
    c.put(1, 10);
    c.put(2, 20);
    EXPECT_EQ(c.get(1), 10);  // 1 is now most recent
    c.put(3, 30);             // evicts 2
    EXPECT_FALSE(c.get(2).has_value());
    EXPECT_EQ(c.get(1), 10);
    EXPECT_EQ(c.get(3), 30);
}

TEST(ShardedLru, ConcurrentAccess) {
    ShardedLru<int, int> c(1000, 16);
    std::vector<std::thread> ts;
    for (int t = 0; t < 8; ++t)
        ts.emplace_back([&, t] {
            for (int i = 0; i < 20000; ++i) {
                c.put((i * 7 + t) % 2000, i);
                (void)c.get(i % 2000);
            }
        });
    for (auto& t : ts) t.join();
    EXPECT_LE(c.size(), 1008u);  // capacity rounds up per shard
}

TEST(DriverRegistry, ConcurrentRegistrationIsUnique) {
    DriverRegistry reg(10000);
    std::vector<std::thread> ts;
    std::vector<std::vector<uint32_t>> got(4);
    for (int t = 0; t < 4; ++t)
        ts.emplace_back([&, t] {
            for (int id = 1; id <= 5000; ++id) got[t].push_back(*reg.get_or_register(id));
        });
    for (auto& t : ts) t.join();
    EXPECT_EQ(reg.size(), 5000u);
    for (int t = 1; t < 4; ++t) EXPECT_EQ(got[t], got[0]);  // same id -> same slot on every thread
}
