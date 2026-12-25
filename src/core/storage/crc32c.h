// CRC32C on every trace block to catch torn writes, uses SSE4.2 when available
#pragma once

#include <cstddef>
#include <cstdint>

namespace ul {

uint32_t crc32c(const void* data, std::size_t len, uint32_t crc = 0);
bool crc32c_hw_available();

}  // namespace ul
