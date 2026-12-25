// Bounded lock-free queue (Dmitry Vyukov's bounded MPMC design).
//
// Pillar 3 (concurrency control): producers and consumers coordinate only with
// CAS on two cursors plus a per-cell sequence number. No mutex, no allocation
// after construction. We use it as an MPSC queue: many WebSocket IO threads push
// location pings, one shard thread pops them.
#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <new>
#include <stdexcept>
#include <type_traits>

namespace ul {

inline constexpr std::size_t kCacheLine = 64;

template <typename T>
class BoundedMpmcQueue {
    static_assert(std::is_trivially_copyable_v<T> || std::is_nothrow_move_assignable_v<T>,
                  "queue items should be cheap to move");

    struct Cell {
        std::atomic<std::size_t> seq;
        T data;
    };

public:
    explicit BoundedMpmcQueue(std::size_t capacity)
        : buf_(new Cell[round_up_pow2(capacity)]), mask_(round_up_pow2(capacity) - 1) {
        for (std::size_t i = 0; i <= mask_; ++i) buf_[i].seq.store(i, std::memory_order_relaxed);
        enqueue_pos_.store(0, std::memory_order_relaxed);
        dequeue_pos_.store(0, std::memory_order_relaxed);
    }

    BoundedMpmcQueue(const BoundedMpmcQueue&) = delete;
    BoundedMpmcQueue& operator=(const BoundedMpmcQueue&) = delete;

    // Returns false when the queue is full (caller decides: drop = backpressure).
    bool try_push(const T& value) {
        Cell* cell;
        std::size_t pos = enqueue_pos_.load(std::memory_order_relaxed);
        for (;;) {
            cell = &buf_[pos & mask_];
            std::size_t seq = cell->seq.load(std::memory_order_acquire);
            auto diff = static_cast<std::ptrdiff_t>(seq) - static_cast<std::ptrdiff_t>(pos);
            if (diff == 0) {
                if (enqueue_pos_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) break;
            } else if (diff < 0) {
                return false;  // full
            } else {
                pos = enqueue_pos_.load(std::memory_order_relaxed);
            }
        }
        cell->data = value;
        cell->seq.store(pos + 1, std::memory_order_release);  // publish to consumer
        return true;
    }

    bool try_pop(T& out) {
        Cell* cell;
        std::size_t pos = dequeue_pos_.load(std::memory_order_relaxed);
        for (;;) {
            cell = &buf_[pos & mask_];
            std::size_t seq = cell->seq.load(std::memory_order_acquire);
            auto diff = static_cast<std::ptrdiff_t>(seq) - static_cast<std::ptrdiff_t>(pos + 1);
            if (diff == 0) {
                if (dequeue_pos_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) break;
            } else if (diff < 0) {
                return false;  // empty
            } else {
                pos = dequeue_pos_.load(std::memory_order_relaxed);
            }
        }
        out = std::move(cell->data);
        cell->seq.store(pos + mask_ + 1, std::memory_order_release);  // hand cell back to producers
        return true;
    }

    std::size_t capacity() const { return mask_ + 1; }

    std::size_t size_approx() const {
        auto e = enqueue_pos_.load(std::memory_order_relaxed);
        auto d = dequeue_pos_.load(std::memory_order_relaxed);
        return e > d ? e - d : 0;
    }

private:
    static std::size_t round_up_pow2(std::size_t v) {
        if (v < 2) v = 2;
        std::size_t p = 1;
        while (p < v) p <<= 1;
        return p;
    }

    std::unique_ptr<Cell[]> buf_;
    const std::size_t mask_;
    alignas(kCacheLine) std::atomic<std::size_t> enqueue_pos_;  // separate cache lines:
    alignas(kCacheLine) std::atomic<std::size_t> dequeue_pos_;  // no false sharing
};

}  // namespace ul
