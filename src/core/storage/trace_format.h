// trace file format: 4 KiB aligned blocks with a CRC, delta + varint + LZ4, keyframe every few blocks
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace ul::trace {

inline constexpr uint32_t kMagic = 0x42544C55;  // "ULTB" little-endian
inline constexpr uint16_t kVersion = 1;
inline constexpr std::size_t kAlign = 4096;
inline constexpr std::size_t kBlockSize = 64 * 1024;           // buffer size per block
inline constexpr uint32_t kKeyframeInterval = 16;
inline constexpr std::size_t kRawPointBytes = 32;
inline constexpr uint16_t kFlagLz4 = 1;
inline constexpr uint16_t kFlagKeyframe = 2;

struct Point {
    int64_t driver_id;
    int64_t ts_ms;
    double lat, lng;
};

#pragma pack(push, 1)
struct BlockHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t flags;
    uint32_t records;
    uint32_t payload_len;  // bytes stored after header (compressed if flag)
    uint32_t raw_len;      // uncompressed payload bytes
    int64_t base_ts_ms;
    uint32_t block_no;
    uint32_t crc;
    uint32_t reserved;
};
#pragma pack(pop)
static_assert(sizeof(BlockHeader) == 40);

inline constexpr std::size_t kMaxPayload = kBlockSize - sizeof(BlockHeader);

inline std::size_t align_up(std::size_t v) { return (v + kAlign - 1) & ~(kAlign - 1); }

// Encodes points into block-sized payloads. Not thread-safe (archiver thread only).
class BlockEncoder {
public:
    BlockEncoder();

    // Appends one point. Returns false if the block is full (call seal() first).
    bool add(const Point& p);

    bool empty() const { return records_ == 0; }
    uint32_t records() const { return records_; }

    // writes the block into out, returns how many bytes to write
    std::size_t seal(uint8_t* out, bool try_lz4);

    void start_segment() { block_no_ = 0; }  // each segment file starts at block 0

private:
    struct Last {
        int64_t ts;
        int64_t lat_e6, lng_e6;
    };
    std::vector<uint8_t> raw_;
    std::size_t used_ = 0;
    uint32_t records_ = 0;
    int64_t base_ts_ = 0;
    uint32_t block_no_ = 0;
    std::unordered_map<int64_t, Last> last_;
};

struct DecodeStats {
    uint64_t blocks = 0, records = 0, bad_blocks = 0, skipped_blocks = 0;
    uint64_t stored_bytes = 0, raw_bytes = 0, lz4_blocks = 0;
};

// reads a whole segment file, skips the rest of a keyframe group after a bad block
bool decode_segment(const std::string& path, DecodeStats& st, void (*sink)(const Point&, void*) = nullptr,
                    void* ctx = nullptr, std::string* err = nullptr);

}  // namespace ul::trace
