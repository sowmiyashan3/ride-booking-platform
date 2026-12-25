// GPS trace archiver (pillar 4: async disk I/O, pillar 5: durability).
//
// Every applied location ping is also appended to an archive on disk (think:
// "replay a disputed trip's route"). Writing raw pings into Postgres would cost a
// row + index entry each; instead one dedicated thread packs them into compressed
// 64 KiB blocks and writes them with Linux io_uring:
//
//   shard threads --lock-free queue--> archiver thread --> BlockEncoder (delta+varint+LZ4)
//        --> 4096-aligned buffer --> io_uring WRITE (O_DIRECT, bypasses page cache)
//        --> periodic io_uring FSYNC (group commit: one fsync covers many blocks)
//
// The thread never blocks on a single write: up to kBuffers blocks are in flight.
// If io_uring is unavailable (old kernel, Docker seccomp) it falls back to pwrite().
#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <thread>

#include "core/concurrency/mpmc_queue.h"
#include "core/storage/trace_format.h"

namespace ul {

struct ArchiverConfig {
    std::string dir = "./data/traces";
    std::size_t queue_capacity = 1 << 18;
    std::size_t segment_bytes = 64ull << 20;
    int flush_interval_ms = 1000;  // seal a partial block at least this often
    int fsync_interval_ms = 1000;  // group commit interval
    bool use_io_uring = true;
    bool use_odirect = true;
    bool lz4 = true;
};

class BlockWriter;  // io_uring or pwrite backend

class TraceArchiver {
public:
    explicit TraceArchiver(ArchiverConfig cfg);
    ~TraceArchiver();

    bool start(std::string* err = nullptr);
    void stop();  // flushes everything and fsyncs

    // Any thread. False if the queue is full (point dropped).
    bool push(const trace::Point& p);

    std::string backend() const { return backend_; }
    std::string current_segment() const;
    std::size_t queue_depth() const { return q_.size_approx(); }

private:
    void run();
    bool open_segment();
    void close_segment();
    void write_block();
    void reap(bool wait);

    ArchiverConfig cfg_;
    BoundedMpmcQueue<trace::Point> q_;
    std::thread th_;
    std::atomic<bool> running_{false};
    std::unique_ptr<BlockWriter> writer_;
    std::string backend_;
    trace::BlockEncoder enc_;

    int fd_ = -1;
    std::size_t seg_off_ = 0;
    uint32_t seg_no_ = 0;
    std::string seg_path_;
    bool dirty_since_fsync_ = false;
};

}  // namespace ul
