// Epoch-Based Reclamation (EBR).
//
// Pillar 3 + 7: lets readers use a shared, immutable snapshot (e.g. the surge
// pricing table) with NO locks, while a writer swaps in a new snapshot and frees
// the old one only once no reader can still be looking at it.
//
//   reader:  auto g = ebr.pin();  auto* snap = ptr.load();  ... use snap ...
//   writer:  old = ptr.exchange(new_snap); ebr.retire(old); ebr.try_reclaim();
//
// Rule: an object retired at epoch r is freed only when every pinned thread has
// an epoch > r. A thread that pinned at <= r may have read the old pointer.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace ul {

class EpochManager {
public:
    static constexpr int kMaxThreads = 512;
    static constexpr uint64_t kIdle = UINT64_MAX;

    class Guard {
    public:
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
        Guard(Guard&& o) noexcept : slot_(o.slot_) { o.slot_ = nullptr; }
        ~Guard() {
            if (slot_) slot_->store(kIdle, std::memory_order_release);
        }

    private:
        friend class EpochManager;
        explicit Guard(std::atomic<uint64_t>* s) : slot_(s) {}
        std::atomic<uint64_t>* slot_;
    };

    EpochManager();
    ~EpochManager();
    EpochManager(const EpochManager&) = delete;
    EpochManager& operator=(const EpochManager&) = delete;

    // Enter a read-side critical section. Not re-entrant on the same thread.
    Guard pin();

    // Schedule `deleter()` to run once no reader can observe the object.
    void retire(std::function<void()> deleter);

    // Frees what is safe to free. Returns number of objects reclaimed.
    std::size_t try_reclaim();

    std::size_t pending() const;
    uint64_t epoch() const { return global_.load(std::memory_order_seq_cst); }

private:
    struct alignas(64) Slot {
        std::atomic<uint64_t> epoch{kIdle};
        std::atomic<bool> used{false};
    };
    struct Retired {
        uint64_t epoch;
        std::function<void()> deleter;
    };

    std::atomic<uint64_t>* my_slot();
    friend struct EbrThreadSlots;

    int id_;
    uint64_t gen_;
    Slot slots_[kMaxThreads];
    std::atomic<uint64_t> global_{1};
    mutable std::mutex retire_mu_;
    std::vector<Retired> retired_;
};

}  // namespace ul
