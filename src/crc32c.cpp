#include "crc32c.hpp"

#include <array>
#include <cstddef>

namespace bitcask::crc32c {
namespace {

constexpr uint32_t kPoly = 0x82F63B78u;

constexpr std::array<std::array<uint32_t, 256>, 8> MakeSlicingTables() {
    std::array<std::array<uint32_t, 256>, 8> table{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) {
            c = (c & 1u) ? (kPoly ^ (c >> 1)) : (c >> 1);
        }
        table[0][i] = c;
    }
    for (size_t slice = 1; slice < 8; ++slice) {
        for (uint32_t i = 0; i < 256; ++i) {
            const uint32_t prev = table[slice - 1][i];
            table[slice][i] = table[0][prev & 0xFFu] ^ (prev >> 8);
        }
    }
    return table;
}

constexpr auto kTable = MakeSlicingTables();

inline uint32_t ReadLE32(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

} // namespace

uint32_t Extend(uint32_t init_crc, std::span<const uint8_t> data) noexcept {
    uint32_t crc = init_crc ^ 0xFFFFFFFFu;
    const uint8_t* ptr = data.data();
    size_t remaining = data.size();

    while (remaining >= 8) {
        const uint32_t one = ReadLE32(ptr) ^ crc;
        const uint32_t two = ReadLE32(ptr + 4);
        crc = kTable[7][one & 0xFFu] ^
              kTable[6][(one >> 8) & 0xFFu] ^
              kTable[5][(one >> 16) & 0xFFu] ^
              kTable[4][(one >> 24) & 0xFFu] ^
              kTable[3][two & 0xFFu] ^
              kTable[2][(two >> 8) & 0xFFu] ^
              kTable[1][(two >> 16) & 0xFFu] ^
              kTable[0][(two >> 24) & 0xFFu];
        ptr += 8;
        remaining -= 8;
    }

    while (remaining > 0) {
        crc = kTable[0][(crc ^ *ptr) & 0xFFu] ^ (crc >> 8);
        ++ptr;
        --remaining;
    }

    return crc ^ 0xFFFFFFFFu;
}

uint32_t Value(std::span<const uint8_t> data) noexcept {
    return Extend(0, data);
}

uint32_t Value(std::string_view data) noexcept {
    if (data.empty()) {
        return 0;
    }
    const auto* bytes = reinterpret_cast<const uint8_t*>(data.data());
    return Extend(0, std::span<const uint8_t>(bytes, data.size()));
}

} // namespace bitcask::crc32c
