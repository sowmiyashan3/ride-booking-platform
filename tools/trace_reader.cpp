// trace_reader: verify and decode the GPS trace archive.
//
//   ./trace_reader ./data/traces            # verify every segment, print totals
//   ./trace_reader ./data/traces --dump 5   # also print the first 5 points
//   ./trace_reader ./data/traces --driver 42  # print the route of driver 42
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "core/storage/trace_format.h"

using namespace ul;

struct Ctx {
    long dump_left = 0;
    int64_t driver = -1;
};

static void sink(const trace::Point& p, void* c) {
    auto* ctx = static_cast<Ctx*>(c);
    if (ctx->driver >= 0 && p.driver_id != ctx->driver) return;
    if (ctx->driver < 0 && ctx->dump_left <= 0) return;
    if (ctx->driver < 0) --ctx->dump_left;
    std::printf("  driver=%lld ts=%lld lat=%.6f lng=%.6f\n", static_cast<long long>(p.driver_id),
                static_cast<long long>(p.ts_ms), p.lat, p.lng);
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <dir-or-file> [--dump N] [--driver ID]\n", argv[0]);
        return 2;
    }
    Ctx ctx;
    for (int i = 2; i + 1 < argc; ++i) {
        if (!std::strcmp(argv[i], "--dump")) ctx.dump_left = std::atol(argv[i + 1]);
        if (!std::strcmp(argv[i], "--driver")) ctx.driver = std::atoll(argv[i + 1]);
    }
    std::vector<std::string> files;
    std::filesystem::path p(argv[1]);
    if (std::filesystem::is_directory(p)) {
        for (auto& e : std::filesystem::directory_iterator(p))
            if (e.path().extension() == ".ulseg") files.push_back(e.path().string());
    } else {
        files.push_back(p.string());
    }
    std::sort(files.begin(), files.end());

    trace::DecodeStats total;
    for (auto& f : files) {
        trace::DecodeStats st;
        std::string err;
        bool need_sink = ctx.dump_left > 0 || ctx.driver >= 0;
        if (!trace::decode_segment(f, st, need_sink ? sink : nullptr, &ctx, &err)) {
            std::fprintf(stderr, "%s: %s\n", f.c_str(), err.c_str());
            continue;
        }
        std::printf("%s: blocks=%llu records=%llu bad=%llu skipped=%llu lz4=%llu\n", f.c_str(),
                    (unsigned long long)st.blocks, (unsigned long long)st.records,
                    (unsigned long long)st.bad_blocks, (unsigned long long)st.skipped_blocks,
                    (unsigned long long)st.lz4_blocks);
        total.blocks += st.blocks;
        total.records += st.records;
        total.bad_blocks += st.bad_blocks;
        total.skipped_blocks += st.skipped_blocks;
        total.stored_bytes += st.stored_bytes;
        total.raw_bytes += st.raw_bytes;
        total.lz4_blocks += st.lz4_blocks;
    }
    double ratio = total.stored_bytes ? static_cast<double>(total.raw_bytes) / total.stored_bytes : 0;
    std::printf(
        "\nTOTAL segments=%zu blocks=%llu points=%llu bad_blocks=%llu skipped=%llu\n"
        "      raw=%.2f MB stored=%.2f MB compression=%.2fx (%.1f bytes/point)\n",
        files.size(), (unsigned long long)total.blocks, (unsigned long long)total.records,
        (unsigned long long)total.bad_blocks, (unsigned long long)total.skipped_blocks, total.raw_bytes / 1e6,
        total.stored_bytes / 1e6, ratio, total.records ? double(total.stored_bytes) / total.records : 0.0);
    return total.bad_blocks ? 1 : 0;
}
