// Variable-length integers (LEB128) + zigzag encoding.
// Small numbers take few bytes: 0..127 -> 1 byte, 128..16383 -> 2 bytes.
// Zigzag maps signed deltas to small unsigned numbers: 0,-1,1,-2,2 -> 0,1,2,3,4.
#pragma once

#include <cstddef>
#include <cstdint>

namespace ul::varint {

inline uint64_t zigzag(int64_t v) { return (static_cast<uint64_t>(v) << 1) ^ static_cast<uint64_t>(v >> 63); }
inline int64_t unzigzag(uint64_t v) { return static_cast<int64_t>(v >> 1) ^ -static_cast<int64_t>(v & 1); }

// Writes at most 10 bytes. Returns bytes written.
inline std::size_t put(uint8_t* dst, uint64_t v) {
    std::size_t n = 0;
    while (v >= 0x80) {
        dst[n++] = static_cast<uint8_t>(v | 0x80);
        v >>= 7;
    }
    dst[n++] = static_cast<uint8_t>(v);
    return n;
}

// Returns bytes consumed, 0 on malformed/truncated input.
inline std::size_t get(const uint8_t* src, std::size_t avail, uint64_t& out) {
    uint64_t v = 0;
    for (std::size_t i = 0; i < avail && i < 10; ++i) {
        v |= static_cast<uint64_t>(src[i] & 0x7F) << (7 * i);
        if (!(src[i] & 0x80)) {
            out = v;
            return i + 1;
        }
    }
    return 0;
}

}  // namespace ul::varint
