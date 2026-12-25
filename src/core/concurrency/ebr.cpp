#include "core/concurrency/ebr.h"

#include <stdexcept>

namespace ul {

namespace {
constexpr int kMaxManagers = 64;
std::atomic<EpochManager*> g_managers[kMaxManagers];
std::mutex g_manager_mu;
std::atomic<uint64_t> g_generation{1};
}  // namespace

// Each thread remembers which slot it owns in each manager, and gives the
// slot back when the thread exits (if the manager still exists).
struct EbrThreadSlots {
    int slot[kMaxManagers];
    EpochManager* owner[kMaxManagers];
    uint64_t gen[kMaxManagers];
    EbrThreadSlots() {
        for (int i = 0; i < kMaxManagers; ++i) {
            slot[i] = -1;
            owner[i] = nullptr;
            gen[i] = 0;
        }
    }
    ~EbrThreadSlots() {
        std::lock_guard<std::mutex> lk(g_manager_mu);
        for (int i = 0; i < kMaxManagers; ++i) {
            if (slot[i] >= 0 && owner[i] != nullptr && g_managers[i].load() == owner[i] &&
                owner[i]->gen_ == gen[i]) {
                owner[i]->slots_[slot[i]].epoch.store(EpochManager::kIdle);
                owner[i]->slots_[slot[i]].used.store(false);
            }
        }
    }
};

static thread_local EbrThreadSlots t_slots;

EpochManager::EpochManager() : id_(-1), gen_(g_generation.fetch_add(1)) {
    std::lock_guard<std::mutex> lk(g_manager_mu);
    for (int i = 0; i < kMaxManagers; ++i) {
        if (g_managers[i].load() == nullptr) {
            g_managers[i].store(this);
            id_ = i;
            break;
        }
    }
    if (id_ < 0) throw std::runtime_error("too many EpochManagers");
}

EpochManager::~EpochManager() {
    {
        std::lock_guard<std::mutex> lk(g_manager_mu);
        g_managers[id_].store(nullptr);
    }
    std::lock_guard<std::mutex> lk(retire_mu_);
    for (auto& r : retired_) r.deleter();
    retired_.clear();
}

std::atomic<uint64_t>* EpochManager::my_slot() {
    if (t_slots.owner[id_] != this || t_slots.gen[id_] != gen_) {  // first use on this thread
        t_slots.owner[id_] = this;
        t_slots.gen[id_] = gen_;
        t_slots.slot[id_] = -1;
    }
    int s = t_slots.slot[id_];
    if (s < 0) {
        for (int i = 0; i < kMaxThreads; ++i) {
            bool expected = false;
            if (slots_[i].used.compare_exchange_strong(expected, true)) {
                s = i;
                break;
            }
        }
        if (s < 0) throw std::runtime_error("EpochManager: out of thread slots");
        t_slots.slot[id_] = s;
    }
    return &slots_[s].epoch;
}

EpochManager::Guard EpochManager::pin() {
    auto* slot = my_slot();
    uint64_t e = global_.load(std::memory_order_seq_cst);
    slot->store(e, std::memory_order_seq_cst);
    // If the epoch moved while we were announcing, re-announce: this guarantees
    // the writer sees our announcement before it computes the safe epoch.
    for (;;) {
        uint64_t e2 = global_.load(std::memory_order_seq_cst);
        if (e2 == e) break;
        e = e2;
        slot->store(e, std::memory_order_seq_cst);
    }
    return Guard(slot);
}

void EpochManager::retire(std::function<void()> deleter) {
    std::lock_guard<std::mutex> lk(retire_mu_);
    uint64_t e = global_.load(std::memory_order_seq_cst);
    retired_.push_back({e, std::move(deleter)});
    global_.fetch_add(1, std::memory_order_seq_cst);
}

std::size_t EpochManager::try_reclaim() {
    uint64_t min_epoch = global_.load(std::memory_order_seq_cst);
    for (auto& s : slots_) {
        if (!s.used.load(std::memory_order_acquire)) continue;
        uint64_t e = s.epoch.load(std::memory_order_seq_cst);
        if (e < min_epoch) min_epoch = e;
    }
    std::vector<std::function<void()>> to_free;
    {
        std::lock_guard<std::mutex> lk(retire_mu_);
        auto it = retired_.begin();
        while (it != retired_.end()) {
            if (it->epoch < min_epoch) {
                to_free.push_back(std::move(it->deleter));
                it = retired_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& d : to_free) d();
    return to_free.size();
}

std::size_t EpochManager::pending() const {
    std::lock_guard<std::mutex> lk(retire_mu_);
    return retired_.size();
}

}  // namespace ul
