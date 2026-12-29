#pragma once

#include <cstdint>
#include <span>
#include <string_view>

namespace bitcask::crc32c {

// Incremental Castagnoli CRC32C (RFC 3720). Pass init_crc = 0 for the first chunk.
uint32_t Extend(uint32_t init_crc, std::span<const uint8_t> data) noexcept;

uint32_t Value(std::span<const uint8_t> data) noexcept;
uint32_t Value(std::string_view data) noexcept;

} // namespace bitcask::crc32c
