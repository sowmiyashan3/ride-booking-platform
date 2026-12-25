// CRC32C (Castagnoli) checksum. Every trace block on disk carries one, so a torn
// write or a flipped bit is detected on read instead of silently returning garbage.
// Uses the SSE4.2 crc32 instruction when the CPU has it, else a lookup table.
#pragma once

#include <cstddef>
#include <cstdint>

namespace ul {

uint32_t crc32c(const void* data, std::size_t len, uint32_t crc = 0);
bool crc32c_hw_available();

}  // namespace ul
