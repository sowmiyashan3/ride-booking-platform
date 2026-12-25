// Bump-pointer arena allocator.
//
// Pillar 1 (memory management): matching a trip needs scratch memory (candidate
// lists). Instead of malloc/free per request, each worker thread owns an arena:
// allocation is a pointer bump, and reset() frees everything at once.
// It plugs into std::pmr containers, e.g. std::pmr::vector<Candidate>(&arena).
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <vector>

namespace ul {

class Arena final : public std::pmr::memory_resource {
public:
    explicit Arena(std::size_t block_size = 64 * 1024) : block_size_(block_size) { add_block(block_size_); }

    // Drops all allocations. Keeps the first block so steady state = zero mallocs.
    void reset() {
        if (blocks_.size() > 1) blocks_.resize(1);
        cur_ = blocks_[0].data.get();
        end_ = cur_ + blocks_[0].size;
        bytes_in_use_ = 0;
    }

    std::size_t bytes_in_use() const { return bytes_in_use_; }
    std::size_t block_count() const { return blocks_.size(); }

private:
    void* do_allocate(std::size_t bytes, std::size_t align) override {
        auto p = reinterpret_cast<std::uintptr_t>(cur_);
        auto aligned = (p + align - 1) & ~(static_cast<std::uintptr_t>(align) - 1);
        if (aligned + bytes > reinterpret_cast<std::uintptr_t>(end_)) {
            add_block(bytes + align > block_size_ ? bytes + align : block_size_);
            p = reinterpret_cast<std::uintptr_t>(cur_);
            aligned = (p + align - 1) & ~(static_cast<std::uintptr_t>(align) - 1);
        }
        cur_ = reinterpret_cast<std::byte*>(aligned + bytes);
        bytes_in_use_ += bytes;
        return reinterpret_cast<void*>(aligned);
    }
    void do_deallocate(void*, std::size_t, std::size_t) override {}  // freed by reset()
    bool do_is_equal(const std::pmr::memory_resource& o) const noexcept override { return this == &o; }

    void add_block(std::size_t size) {
        blocks_.push_back({std::make_unique<std::byte[]>(size), size});
        cur_ = blocks_.back().data.get();
        end_ = cur_ + size;
    }

    struct Block {
        std::unique_ptr<std::byte[]> data;
        std::size_t size;
    };
    std::size_t block_size_;
    std::vector<Block> blocks_;
    std::byte* cur_ = nullptr;
    std::byte* end_ = nullptr;
    std::size_t bytes_in_use_ = 0;
};

}  // namespace ul
