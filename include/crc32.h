#pragma once
#include <cstddef>
#include <cstdint>

// Standard CRC-32 (IEEE 802.3, reflected, poly 0xEDB88320). Chainable:
//   crc32(b, nb, crc32(a, na)) == crc32(a || b).
uint32_t crc32(const void* data, size_t size, uint32_t crc = 0);
