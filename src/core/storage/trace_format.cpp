#include "core/storage/trace_format.h"

#include <cmath>
#include <cstring>
#include <fstream>

#include "core/storage/crc32c.h"
#include "core/storage/varint.h"

#ifdef UL_HAVE_LZ4
#include <lz4.h>
#endif

namespace ul::trace {

namespace {
constexpr std::size_t kMaxRecordBytes = 40;  // 4 varints x 10 bytes worst case
inline int64_t to_e6(double deg) { return static_cast<int64_t>(std::llround(deg * 1e6)); }
}  // namespace

BlockEncoder::BlockEncoder() : raw_(kMaxPayload) {}

bool BlockEncoder::add(const Point& p) {
    if (records_ == 0) {
        base_ts_ = p.ts_ms;
        if (block_no_ % kKeyframeInterval == 0) last_.clear();  // keyframe: fresh delta state
    }
    if (used_ + kMaxRecordBytes > raw_.size()) return false;

    int64_t lat = to_e6(p.lat), lng = to_e6(p.lng);
    int64_t dts, dlat, dlng;
    auto it = last_.find(p.driver_id);
    if (it == last_.end()) {  // first point of this driver in the group: absolute values
        dts = p.ts_ms - base_ts_;
        dlat = lat;
        dlng = lng;
        last_.emplace(p.driver_id, Last{p.ts_ms, lat, lng});
    } else {
        dts = p.ts_ms - it->second.ts;
        dlat = lat - it->second.lat_e6;
        dlng = lng - it->second.lng_e6;
        it->second = Last{p.ts_ms, lat, lng};
    }
    uint8_t* w = raw_.data() + used_;
    std::size_t n = varint::put(w, static_cast<uint64_t>(p.driver_id));
    n += varint::put(w + n, varint::zigzag(dts));
    n += varint::put(w + n, varint::zigzag(dlat));
    n += varint::put(w + n, varint::zigzag(dlng));
    used_ += n;
    ++records_;
    return true;
}

std::size_t BlockEncoder::seal(uint8_t* out, bool try_lz4) {
    BlockHeader h{};
    h.magic = kMagic;
    h.version = kVersion;
    h.flags = (block_no_ % kKeyframeInterval == 0) ? kFlagKeyframe : 0;
    h.records = records_;
    h.raw_len = static_cast<uint32_t>(used_);
    h.base_ts_ms = base_ts_;
    h.block_no = block_no_;

    uint8_t* payload = out + sizeof(BlockHeader);
    std::size_t plen = used_;
    bool compressed = false;
#ifdef UL_HAVE_LZ4
    if (try_lz4 && used_ > 0) {
        int c = LZ4_compress_default(reinterpret_cast<const char*>(raw_.data()), reinterpret_cast<char*>(payload),
                                     static_cast<int>(used_), static_cast<int>(kMaxPayload));
        if (c > 0 && static_cast<std::size_t>(c) < used_) {
            plen = static_cast<std::size_t>(c);
            compressed = true;
        }
    }
#else
    (void)try_lz4;
#endif
    if (!compressed) std::memcpy(payload, raw_.data(), used_);
    if (compressed) h.flags |= kFlagLz4;
    h.payload_len = static_cast<uint32_t>(plen);

    h.crc = 0;
    std::memcpy(out, &h, sizeof h);
    h.crc = crc32c(payload, plen, crc32c(out, sizeof h));
    std::memcpy(out, &h, sizeof h);

    std::size_t total = align_up(sizeof(BlockHeader) + plen);
    std::memset(out + sizeof(BlockHeader) + plen, 0, total - sizeof(BlockHeader) - plen);

    used_ = 0;
    records_ = 0;
    ++block_no_;
    return total;
}

bool decode_segment(const std::string& path, DecodeStats& st, void (*sink)(const Point&, void*), void* ctx,
                    std::string* err) {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        if (err) *err = "cannot open " + path;
        return false;
    }
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::vector<uint8_t> raw(kMaxPayload);
    struct Last {
        int64_t ts, lat, lng;
    };
    std::unordered_map<int64_t, Last> last;
    bool group_broken = true;  // until we see a keyframe we cannot decode deltas

    std::size_t off = 0;
    while (off + sizeof(BlockHeader) <= data.size()) {
        BlockHeader h;
        std::memcpy(&h, data.data() + off, sizeof h);
        if (h.magic != kMagic) {
            // zeros = clean end; anything else = torn/corrupt tail
            bool zero = true;
            for (std::size_t i = 0; i < sizeof h; ++i)
                if (data[off + i]) zero = false;
            if (!zero) ++st.bad_blocks;
            break;
        }
        bool plausible = h.version == kVersion && h.payload_len <= kMaxPayload && h.raw_len <= kMaxPayload &&
                         off + sizeof h + h.payload_len <= data.size();
        if (!plausible) {
            ++st.bad_blocks;
            break;  // header itself is garbage: treat as torn tail
        }
        std::size_t next = off + align_up(sizeof h + h.payload_len);
        BlockHeader hz = h;
        hz.crc = 0;
        uint32_t crc = crc32c(data.data() + off + sizeof h, h.payload_len, crc32c(&hz, sizeof hz));
        bool keyframe = h.flags & kFlagKeyframe;
        if (crc != h.crc) {
            ++st.bad_blocks;
            group_broken = true;
            off = next;
            continue;
        }
        if (keyframe) {
            last.clear();
            group_broken = false;
        }
        if (group_broken) {
            ++st.skipped_blocks;
            off = next;
            continue;
        }

        const uint8_t* p = data.data() + off + sizeof h;
        std::size_t plen = h.payload_len;
        if (h.flags & kFlagLz4) {
#ifdef UL_HAVE_LZ4
            int r = LZ4_decompress_safe(reinterpret_cast<const char*>(p), reinterpret_cast<char*>(raw.data()),
                                        static_cast<int>(h.payload_len), static_cast<int>(raw.size()));
            if (r < 0 || static_cast<uint32_t>(r) != h.raw_len) {
                ++st.bad_blocks;
                group_broken = true;
                off = next;
                continue;
            }
            p = raw.data();
            plen = h.raw_len;
            ++st.lz4_blocks;
#else
            if (err) *err = "segment uses LZ4 but reader was built without it";
            return false;
#endif
        }

        std::size_t pos = 0;
        for (uint32_t r = 0; r < h.records; ++r) {
            uint64_t id, zts, zlat, zlng;
            std::size_t n;
            if (!(n = varint::get(p + pos, plen - pos, id))) break;
            pos += n;
            if (!(n = varint::get(p + pos, plen - pos, zts))) break;
            pos += n;
            if (!(n = varint::get(p + pos, plen - pos, zlat))) break;
            pos += n;
            if (!(n = varint::get(p + pos, plen - pos, zlng))) break;
            pos += n;
            auto did = static_cast<int64_t>(id);
            int64_t dts = varint::unzigzag(zts), dlat = varint::unzigzag(zlat), dlng = varint::unzigzag(zlng);
            Last cur;
            auto it = last.find(did);
            if (it == last.end()) {
                cur = {h.base_ts_ms + dts, dlat, dlng};
            } else {
                cur = {it->second.ts + dts, it->second.lat + dlat, it->second.lng + dlng};
            }
            last[did] = cur;
            ++st.records;
            if (sink) sink(Point{did, cur.ts, cur.lat / 1e6, cur.lng / 1e6}, ctx);
        }
        ++st.blocks;
        st.stored_bytes += next - off;
        st.raw_bytes += static_cast<uint64_t>(h.records) * kRawPointBytes;
        off = next;
    }
    return true;
}

}  // namespace ul::trace
