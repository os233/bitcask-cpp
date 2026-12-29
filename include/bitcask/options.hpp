#pragma once

#include <cstdint>

namespace bitcask {

struct Options {
    uint64_t max_segment_bytes = 64ULL * 1024ULL * 1024ULL; // 64 MiB
    uint32_t max_key_bytes = 64U * 1024U;                   // 64 KiB
    uint32_t max_value_bytes = 16U * 1024U * 1024U;         // 16 MiB
    bool sync_on_write = false;
    bool verify_checksums_on_read = true;
    bool create_if_missing = true;
};

} // namespace bitcask
