#include <gtest/gtest.h>

#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <thread>

#include "core/storage/crc32c.h"
#include "core/storage/trace_archiver.h"
#include "core/storage/trace_format.h"
#include "core/storage/varint.h"

using namespace ul;
namespace fs = std::filesystem;

TEST(Crc32c, KnownVector) {
    EXPECT_EQ(crc32c("123456789", 9), 0xE3069283u);  // standard CRC32C check value
    EXPECT_EQ(crc32c("", 0), 0u);
}

TEST(Crc32c, IncrementalEqualsOneShot) {
    std::string s = "The quick brown fox jumps over the lazy dog";
    EXPECT_EQ(crc32c(s.data() + 10, s.size() - 10, crc32c(s.data(), 10)), crc32c(s.data(), s.size()));
}

TEST(Varint, RoundTripAndSizes) {
    uint8_t buf[10];
    for (uint64_t v : {0ull, 1ull, 127ull, 128ull, 16383ull, 16384ull, ~0ull}) {
        size_t n = varint::put(buf, v);
        uint64_t out;
        EXPECT_EQ(varint::get(buf, n, out), n);
        EXPECT_EQ(out, v);
    }
    EXPECT_EQ(varint::put(buf, 127), 1u);
    EXPECT_EQ(varint::put(buf, 128), 2u);
    for (int64_t v : std::initializer_list<int64_t>{0, -1, 1, -64, 63, INT64_MIN, INT64_MAX}) EXPECT_EQ(varint::unzigzag(varint::zigzag(v)), v);
    EXPECT_EQ(varint::zigzag(-1), 1u);
    uint64_t out;
    EXPECT_EQ(varint::get(buf, 0, out), 0u);  // truncated input detected
}

namespace {
struct Collected {
    std::vector<trace::Point> pts;
};
void collect(const trace::Point& p, void* ctx) { static_cast<Collected*>(ctx)->pts.push_back(p); }

std::string tmpdir(const char* name) {
    auto d = fs::temp_directory_path() / (std::string("ul_test_") + name + "_" + std::to_string(::getpid()));
    fs::remove_all(d);
    fs::create_directories(d);
    return d.string();
}

std::vector<trace::Point> make_points(int drivers, int seconds) {
    std::vector<trace::Point> pts;
    std::mt19937 rng(1);
    std::uniform_real_distribution<double> step(-0.0001, 0.0001);
    std::vector<std::pair<double, double>> pos(drivers, {32.78, -96.80});
    for (int s = 0; s < seconds; ++s)
        for (int d = 0; d < drivers; ++d) {
            pos[d].first += step(rng);
            pos[d].second += step(rng);
            pts.push_back({d + 1, 1'700'000'000'000LL + s * 1000 + d % 7, pos[d].first, pos[d].second});
        }
    return pts;
}
}  // namespace

TEST(TraceFormat, EncodeDecodeRoundTripWithCompression) {
    auto dir = tmpdir("fmt");
    auto pts = make_points(200, 60);
    std::string path = dir + "/seg.ulseg";
    {
        trace::BlockEncoder enc;
        std::vector<uint8_t> block(trace::kBlockSize);
        std::ofstream f(path, std::ios::binary);
        for (auto& p : pts) {
            if (!enc.add(p)) {
                size_t n = enc.seal(block.data(), true);
                f.write(reinterpret_cast<char*>(block.data()), static_cast<std::streamsize>(n));
                ASSERT_TRUE(enc.add(p));
            }
        }
        size_t n = enc.seal(block.data(), true);
        f.write(reinterpret_cast<char*>(block.data()), static_cast<std::streamsize>(n));
    }
    trace::DecodeStats st;
    Collected c;
    ASSERT_TRUE(trace::decode_segment(path, st, collect, &c));
    ASSERT_EQ(c.pts.size(), pts.size());
    for (size_t i = 0; i < pts.size(); ++i) {
        EXPECT_EQ(c.pts[i].driver_id, pts[i].driver_id);
        EXPECT_EQ(c.pts[i].ts_ms, pts[i].ts_ms);
        EXPECT_NEAR(c.pts[i].lat, pts[i].lat, 1e-6);  // microdegree precision (~11 cm)
        EXPECT_NEAR(c.pts[i].lng, pts[i].lng, 1e-6);
    }
    EXPECT_EQ(st.bad_blocks, 0u);
    double ratio = static_cast<double>(st.raw_bytes) / static_cast<double>(st.stored_bytes);
    std::printf("      compression ratio %.2fx over %llu blocks\n", ratio, static_cast<unsigned long long>(st.blocks));
    EXPECT_GT(ratio, 3.0);
    fs::remove_all(dir);
}

TEST(TraceFormat, CorruptBlockDetectedAndRecoveryResumesAtKeyframe) {
    auto dir = tmpdir("corrupt");
    std::string path = dir + "/seg.ulseg";
    std::vector<size_t> block_offsets;
    size_t total_points = 0;
    {
        trace::BlockEncoder enc;
        std::vector<uint8_t> block(trace::kBlockSize);
        std::ofstream f(path, std::ios::binary);
        size_t off = 0;
        // 40 tiny blocks of 10 points -> keyframes at block 0, 16, 32
        for (int b = 0; b < 40; ++b) {
            for (int i = 0; i < 10; ++i) enc.add({i + 1, 1000LL + b * 10 + i, 32.78 + b * 1e-4, -96.8});
            total_points += 10;
            size_t n = enc.seal(block.data(), false);
            block_offsets.push_back(off);
            f.write(reinterpret_cast<char*>(block.data()), static_cast<std::streamsize>(n));
            off += n;
        }
    }
    {  // flip one payload byte in block 5
        std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(static_cast<std::streamoff>(block_offsets[5] + sizeof(trace::BlockHeader) + 3));
        char x = 0x5A;
        f.write(&x, 1);
    }
    trace::DecodeStats st;
    ASSERT_TRUE(trace::decode_segment(path, st));
    EXPECT_EQ(st.bad_blocks, 1u);
    EXPECT_EQ(st.skipped_blocks, 10u);  // blocks 6..15 depend on the bad one
    EXPECT_EQ(st.records, total_points - 11 * 10);
    fs::remove_all(dir);
}

TEST(TraceArchiver, WritesReadableSegments) {
    auto dir = tmpdir("arch");
    ArchiverConfig cfg;
    cfg.dir = dir;
    cfg.flush_interval_ms = 50;
    TraceArchiver a(cfg);
    ASSERT_TRUE(a.start());
    auto pts = make_points(100, 30);
    for (auto& p : pts)
        while (!a.push(p)) std::this_thread::yield();
    a.stop();
    std::printf("      backend: %s\n", a.backend().c_str());
    uint64_t records = 0;
    for (auto& e : fs::directory_iterator(dir)) {
        trace::DecodeStats st;
        ASSERT_TRUE(trace::decode_segment(e.path().string(), st));
        EXPECT_EQ(st.bad_blocks, 0u);
        records += st.records;
    }
    EXPECT_EQ(records, pts.size());
    fs::remove_all(dir);
}
