#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "bitcask/options.hpp"
#include "bitcask/status.hpp"

namespace bitcask {

inline constexpr size_t kDataHeaderSize = 21;
inline constexpr size_t kHintHeaderSize = 28;
inline constexpr uint8_t kFlagPut = 0x00;
inline constexpr uint8_t kFlagTombstone = 0x01;

struct CodecLimits {
    uint32_t max_key_bytes = 64U * 1024U;
    uint32_t max_value_bytes = 16U * 1024U * 1024U;

    static CodecLimits FromOptions(const Options& opts) noexcept {
        return CodecLimits{opts.max_key_bytes, opts.max_value_bytes};
    }
};

struct DataRecordInput {
    std::string_view key;
    std::string_view value;
    uint64_t timestamp_ns = 0;
    bool is_tombstone = false;
};

struct DecodedDataRecord {
    std::string_view key;
    std::string_view value;
    uint64_t timestamp_ns = 0;
    bool is_tombstone = false;
    size_t record_size = 0;
};

struct HintRecordInput {
    uint64_t timestamp_ns = 0;
    uint64_t record_offset = 0;
    uint32_t record_size = 0;
    std::string_view key;
};

struct DecodedHintRecord {
    uint64_t timestamp_ns = 0;
    uint64_t record_offset = 0;
    uint32_t record_size = 0;
    std::string_view key;
    size_t hint_record_size = 0;
};

// Appends encoded record to `out`. On error, `out` is untouched.
Status EncodeDataRecord(const DataRecordInput& input,
                        const CodecLimits& limits,
                        std::vector<uint8_t>& out);

// Zero-copy decode referencing `buf`. Returns kTruncated if incomplete, kCorruption if malformed or CRC fails.
Result<DecodedDataRecord> DecodeDataRecord(std::span<const uint8_t> buf,
                                           const CodecLimits& limits);

Status EncodeHintRecord(const HintRecordInput& input,
                        const CodecLimits& limits,
                        std::vector<uint8_t>& out);

Result<DecodedHintRecord> DecodeHintRecord(std::span<const uint8_t> buf,
                                           const CodecLimits& limits);

} // namespace bitcask
