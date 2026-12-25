#include "core/storage/crc32c.h"

#include <array>
#include <cstring>

namespace ul {

namespace {

constexpr uint32_t kPoly = 0x82F63B78u;  // reversed Castagnoli polynomial

constexpr std::array<uint32_t, 256> make_table() {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? (c >> 1) ^ kPoly : c >> 1;
        t[i] = c;
    }
    return t;
}
constexpr auto kTable = make_table();

uint32_t crc_sw(const uint8_t* p, std::size_t n, uint32_t crc) {
    crc = ~crc;
    while (n--) crc = kTable[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

#if defined(__x86_64__)
__attribute__((target("sse4.2"))) uint32_t crc_hw(const uint8_t* p, std::size_t n, uint32_t crc) {
    uint64_t c = ~crc;
    while (n >= 8) {
        uint64_t v;
        std::memcpy(&v, p, 8);
        c = __builtin_ia32_crc32di(c, v);
        p += 8;
        n -= 8;
    }
    uint32_t c32 = static_cast<uint32_t>(c);
    while (n--) c32 = __builtin_ia32_crc32qi(c32, *p++);
    return ~c32;
}
bool detect_hw() { return __builtin_cpu_supports("sse4.2"); }
#else
uint32_t crc_hw(const uint8_t* p, std::size_t n, uint32_t crc) { return crc_sw(p, n, crc); }
bool detect_hw() { return false; }
#endif

const bool g_hw = detect_hw();

}  // namespace

uint32_t crc32c(const void* data, std::size_t len, uint32_t crc) {
    auto* p = static_cast<const uint8_t*>(data);
    return g_hw ? crc_hw(p, len, crc) : crc_sw(p, len, crc);
}

bool crc32c_hw_available() { return g_hw; }

}  // namespace ul
