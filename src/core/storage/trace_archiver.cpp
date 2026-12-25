#include "core/storage/trace_archiver.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <vector>

#include "core/concurrency/thread_name.h"
#include "core/observability/metrics.h"

#ifdef UL_HAVE_URING
#include <liburing.h>
#endif

namespace ul {

namespace {
constexpr int kBuffers = 8;
constexpr uint64_t kFsyncTag = UINT64_MAX;
}  // namespace

// ---------------------------------------------------------------------------
// Backends
// ---------------------------------------------------------------------------
class BlockWriter {
public:
    virtual ~BlockWriter() = default;
    // Start writing buffer `id`. The buffer must stay untouched until reaped.
    virtual void write(int fd, int id, const uint8_t* buf, std::size_t len, off_t off) = 0;
    virtual void fsync(int fd) = 0;
    // Collect finished writes; pushes freed buffer ids. wait=true blocks for >= 1.
    virtual void reap(bool wait, std::vector<int>& freed) = 0;
    virtual int in_flight() const = 0;
    virtual const char* name() const = 0;
};

class PwriteWriter final : public BlockWriter {
public:
    void write(int fd, int id, const uint8_t* buf, std::size_t len, off_t off) override {
        uint64_t t0 = now_ns();
        ssize_t r = ::pwrite(fd, buf, len, off);
        if (r != static_cast<ssize_t>(len)) std::fprintf(stderr, "[trace] pwrite failed: %s\n", std::strerror(errno));
        metrics().trace_block_write_us.record((now_ns() - t0) / 1000);
        metrics().trace_blocks_written.fetch_add(1, std::memory_order_relaxed);
        done_.push_back(id);
    }
    void fsync(int fd) override {
        ::fdatasync(fd);
        metrics().trace_fsyncs.fetch_add(1, std::memory_order_relaxed);
    }
    void reap(bool, std::vector<int>& freed) override {
        freed.insert(freed.end(), done_.begin(), done_.end());
        done_.clear();
    }
    int in_flight() const override { return 0; }
    const char* name() const override { return "pwrite"; }

private:
    std::vector<int> done_;
};

#ifdef UL_HAVE_URING
class UringWriter final : public BlockWriter {
public:
    static std::unique_ptr<UringWriter> create(std::string* why) {
        auto w = std::unique_ptr<UringWriter>(new UringWriter());
        int r = io_uring_queue_init(64, &w->ring_, 0);
        if (r < 0) {
            if (why) *why = std::strerror(-r);
            return nullptr;
        }
        w->ok_ = true;
        return w;
    }
    ~UringWriter() override {
        if (ok_) {
            std::vector<int> tmp;
            while (in_flight_ > 0) reap(true, tmp);
            io_uring_queue_exit(&ring_);
        }
    }
    void write(int fd, int id, const uint8_t* buf, std::size_t len, off_t off) override {
        io_uring_sqe* sqe = get_sqe();
        io_uring_prep_write(sqe, fd, buf, static_cast<unsigned>(len), static_cast<uint64_t>(off));
        io_uring_sqe_set_data64(sqe, static_cast<uint64_t>(id));
        submit_ns_[id] = now_ns();
        len_[id] = len;
        ++in_flight_;
        io_uring_submit(&ring_);
    }
    void fsync(int fd) override {
        io_uring_sqe* sqe = get_sqe();
        io_uring_prep_fsync(sqe, fd, IORING_FSYNC_DATASYNC);
        sqe->flags |= IOSQE_IO_DRAIN;  // runs only after every earlier write completed
        io_uring_sqe_set_data64(sqe, kFsyncTag);
        ++in_flight_;
        io_uring_submit(&ring_);
    }
    void reap(bool wait, std::vector<int>& freed) override {
        io_uring_cqe* cqe = nullptr;
        if (wait && in_flight_ > 0) {
            if (io_uring_wait_cqe(&ring_, &cqe) == 0) handle(cqe, freed);
        }
        while (io_uring_peek_cqe(&ring_, &cqe) == 0) handle(cqe, freed);
    }
    int in_flight() const override { return in_flight_; }
    const char* name() const override { return "io_uring"; }

private:
    UringWriter() = default;
    io_uring_sqe* get_sqe() {
        io_uring_sqe* sqe;
        while (!(sqe = io_uring_get_sqe(&ring_))) {  // submission queue full: wait for one completion
            std::vector<int> tmp;
            reap(true, tmp);
            pending_free_.insert(pending_free_.end(), tmp.begin(), tmp.end());
        }
        return sqe;
    }
    void handle(io_uring_cqe* cqe, std::vector<int>& freed) {
        uint64_t tag = io_uring_cqe_get_data64(cqe);
        int res = cqe->res;
        io_uring_cqe_seen(&ring_, cqe);
        --in_flight_;
        if (tag == kFsyncTag) {
            if (res < 0) std::fprintf(stderr, "[trace] fsync failed: %s\n", std::strerror(-res));
            metrics().trace_fsyncs.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        int id = static_cast<int>(tag);
        if (res < 0 || static_cast<std::size_t>(res) != len_[id])
            std::fprintf(stderr, "[trace] write failed: %s\n", res < 0 ? std::strerror(-res) : "short write");
        metrics().trace_block_write_us.record((now_ns() - submit_ns_[id]) / 1000);
        metrics().trace_blocks_written.fetch_add(1, std::memory_order_relaxed);
        freed.push_back(id);
        freed.insert(freed.end(), pending_free_.begin(), pending_free_.end());
        pending_free_.clear();
    }

    io_uring ring_{};
    bool ok_ = false;
    int in_flight_ = 0;
    uint64_t submit_ns_[kBuffers]{};
    std::size_t len_[kBuffers]{};
    std::vector<int> pending_free_;
};
#endif

// ---------------------------------------------------------------------------
// Archiver
// ---------------------------------------------------------------------------
namespace {
struct AlignedBuffers {
    uint8_t* buf[kBuffers]{};
    std::vector<int> free_ids;
    AlignedBuffers() {
        for (int i = 0; i < kBuffers; ++i) {
            void* p = nullptr;
            if (posix_memalign(&p, trace::kAlign, trace::kBlockSize) != 0) std::abort();
            buf[i] = static_cast<uint8_t*>(p);
            free_ids.push_back(i);
        }
    }
    ~AlignedBuffers() {
        for (auto* b : buf) std::free(b);
    }
};
AlignedBuffers& buffers() {
    static thread_local AlignedBuffers b;  // owned by the archiver thread
    return b;
}
}  // namespace

TraceArchiver::TraceArchiver(ArchiverConfig cfg) : cfg_(std::move(cfg)), q_(cfg_.queue_capacity) {}

TraceArchiver::~TraceArchiver() { stop(); }

bool TraceArchiver::start(std::string* err) {
    std::error_code ec;
    std::filesystem::create_directories(cfg_.dir, ec);
    if (ec) {
        if (err) *err = "cannot create " + cfg_.dir + ": " + ec.message();
        return false;
    }
    std::string why = "disabled in config";
#ifdef UL_HAVE_URING
    if (cfg_.use_io_uring) {
        if (auto w = UringWriter::create(&why)) writer_ = std::move(w);
    }
#else
    why = "built without liburing";
#endif
    if (!writer_) {
        writer_ = std::make_unique<PwriteWriter>();
        if (cfg_.use_io_uring) std::fprintf(stderr, "[trace] io_uring unavailable (%s), using pwrite\n", why.c_str());
    }
    running_.store(true);
    th_ = std::thread([this] { run(); });
    return true;
}

void TraceArchiver::stop() {
    if (!running_.exchange(false)) return;
    if (th_.joinable()) th_.join();
}

bool TraceArchiver::push(const trace::Point& p) {
    if (q_.try_push(p)) {
        metrics().trace_points.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    metrics().trace_dropped.fetch_add(1, std::memory_order_relaxed);
    return false;
}

std::string TraceArchiver::current_segment() const { return seg_path_; }

bool TraceArchiver::open_segment() {
    char name[96];
    std::snprintf(name, sizeof name, "trace-%lld-%04u.ulseg", static_cast<long long>(wall_ms()), seg_no_++);
    seg_path_ = cfg_.dir + "/" + name;
    bool direct = false;
    if (cfg_.use_odirect) {
        fd_ = ::open(seg_path_.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_DIRECT, 0644);
        direct = fd_ >= 0;
    }
    if (fd_ < 0) fd_ = ::open(seg_path_.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd_ < 0) {
        std::fprintf(stderr, "[trace] cannot open %s: %s\n", seg_path_.c_str(), std::strerror(errno));
        return false;
    }
    backend_ = std::string(writer_->name()) + (direct ? "+O_DIRECT" : "+buffered");
    seg_off_ = 0;
    enc_.start_segment();
    return true;
}

void TraceArchiver::reap(bool wait) {
    std::vector<int> freed;
    writer_->reap(wait, freed);
    auto& b = buffers();
    b.free_ids.insert(b.free_ids.end(), freed.begin(), freed.end());
}

void TraceArchiver::write_block() {
    if (enc_.empty()) return;
    auto& b = buffers();
    while (b.free_ids.empty()) reap(true);  // all buffers in flight: wait for one
    int id = b.free_ids.back();
    b.free_ids.pop_back();
    std::size_t len = enc_.seal(b.buf[id], cfg_.lz4);
    writer_->write(fd_, id, b.buf[id], len, static_cast<off_t>(seg_off_));
    seg_off_ += len;
    metrics().trace_bytes_stored.fetch_add(len, std::memory_order_relaxed);
    dirty_since_fsync_ = true;
    reap(false);
    if (seg_off_ >= cfg_.segment_bytes) {
        close_segment();
        open_segment();
    }
}

void TraceArchiver::close_segment() {
    if (fd_ < 0) return;
    writer_->fsync(fd_);
    while (writer_->in_flight() > 0) reap(true);
    ::close(fd_);
    fd_ = -1;
    dirty_since_fsync_ = false;
}

void TraceArchiver::run() {
    set_thread_name("ul-archiver");
    if (!open_segment()) return;
    using clock = std::chrono::steady_clock;
    auto last_flush = clock::now(), last_fsync = clock::now();
    trace::Point p;
    for (;;) {
        bool got = false;
        for (int i = 0; i < 4096 && q_.try_pop(p); ++i) {
            got = true;
            if (!enc_.add(p)) {  // block full
                write_block();
                last_flush = clock::now();
                enc_.add(p);
            }
            metrics().trace_bytes_raw.fetch_add(trace::kRawPointBytes, std::memory_order_relaxed);
        }
        auto now = clock::now();
        if (now - last_flush >= std::chrono::milliseconds(cfg_.flush_interval_ms)) {
            write_block();  // time-based flush: bounds how much is lost on crash
            last_flush = now;
        }
        if (dirty_since_fsync_ && now - last_fsync >= std::chrono::milliseconds(cfg_.fsync_interval_ms)) {
            writer_->fsync(fd_);  // group commit
            dirty_since_fsync_ = false;
            last_fsync = now;
        }
        reap(false);
        if (!running_.load(std::memory_order_relaxed) && q_.size_approx() == 0) break;
        if (!got) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    write_block();
    close_segment();
}

}  // namespace ul
