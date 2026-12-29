#include "codec.hpp"

#include <cstring>
#include <limits>

#include "crc32c.hpp"

namespace bitcask {
namespace {

inline void WriteLE32(uint8_t* dst, uint32_t v) noexcept {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    dst[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

inline void WriteLE64(uint8_t* dst, uint64_t v) noexcept {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    dst[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    dst[4] = static_cast<uint8_t>((v >> 32) & 0xFFu);
    dst[5] = static_cast<uint8_t>((v >> 40) & 0xFFu);
    dst[6] = static_cast<uint8_t>((v >> 48) & 0xFFu);
    dst[7] = static_cast<uint8_t>((v >> 56) & 0xFFu);
}

inline uint32_t ReadLE32(const uint8_t* src) noexcept {
    return static_cast<uint32_t>(src[0]) |
           (static_cast<uint32_t>(src[1]) << 8) |
           (static_cast<uint32_t>(src[2]) << 16) |
           (static_cast<uint32_t>(src[3]) << 24);
}

inline uint64_t ReadLE64(const uint8_t* src) noexcept {
    return static_cast<uint64_t>(src[0]) |
           (static_cast<uint64_t>(src[1]) << 8) |
           (static_cast<uint64_t>(src[2]) << 16) |
           (static_cast<uint64_t>(src[3]) << 24) |
           (static_cast<uint64_t>(src[4]) << 32) |
           (static_cast<uint64_t>(src[5]) << 40) |
           (static_cast<uint64_t>(src[6]) << 48) |
           (static_cast<uint64_t>(src[7]) << 56);
}

} // namespace

Status EncodeDataRecord(const DataRecordInput& input,
                        const CodecLimits& limits,
                        std::vector<uint8_t>& out) {
    if (input.key.empty()) {
        return Status::InvalidArgument("key must not be empty");
    }
    if (input.key.size() > limits.max_key_bytes) {
        return Status::InvalidArgument("key exceeds max_key_bytes");
    }
    if (input.value.size() > limits.max_value_bytes) {
        return Status::InvalidArgument("value exceeds max_value_bytes");
    }
    if (input.is_tombstone && !input.value.empty()) {
        return Status::InvalidArgument("tombstone record must have empty value");
    }

    const uint64_t total_size_u64 =
        uint64_t{kDataHeaderSize} + uint64_t{input.key.size()} + uint64_t{input.value.size()};
    if (total_size_u64 > std::numeric_limits<uint32_t>::max()) {
        return Status::InvalidArgument("record total size exceeds uint32_t max");
    }

    const size_t total_size = static_cast<size_t>(total_size_u64);
    const size_t start = out.size();
    out.resize(start + total_size);

    uint8_t* base = out.data() + start;
    base[4] = input.is_tombstone ? kFlagTombstone : kFlagPut;
    WriteLE32(base + 5, static_cast<uint32_t>(input.key.size()));
    WriteLE32(base + 9, static_cast<uint32_t>(input.value.size()));
    WriteLE64(base + 13, input.timestamp_ns);

    std::memcpy(base + kDataHeaderSize, input.key.data(), input.key.size());
    if (!input.value.empty()) {
        std::memcpy(base + kDataHeaderSize + input.key.size(), input.value.data(), input.value.size());
    }

    const uint32_t crc = crc32c::Value(std::span<const uint8_t>(base + 4, total_size - 4));
    WriteLE32(base, crc);
    return Status::Ok();
}

Result<DecodedDataRecord> DecodeDataRecord(std::span<const uint8_t> buf,
                                           const CodecLimits& limits) {
    if (buf.size() < kDataHeaderSize) {
        return Status::Truncated("data record header truncated");
    }

    const uint8_t* base = buf.data();
    const uint32_t stored_crc = ReadLE32(base);
    const uint8_t flags = base[4];
    const uint32_t key_size = ReadLE32(base + 5);
    const uint32_t value_size = ReadLE32(base + 9);
    const uint64_t timestamp_ns = ReadLE64(base + 13);

    if (flags != kFlagPut && flags != kFlagTombstone) {
        return Status::Corruption("unknown data record flags");
    }
    if (key_size == 0 || key_size > limits.max_key_bytes) {
        return Status::Corruption("invalid key_size in data record");
    }
    if (value_size > limits.max_value_bytes) {
        return Status::Corruption("value_size exceeds limit in data record");
    }
    if (flags == kFlagTombstone && value_size != 0) {
        return Status::Corruption("tombstone record has non-zero value_size");
    }

    const uint64_t total_size_u64 =
        uint64_t{kDataHeaderSize} + uint64_t{key_size} + uint64_t{value_size};
    if (total_size_u64 > buf.size()) {
        return Status::Truncated("data record payload truncated");
    }

    const size_t total_size = static_cast<size_t>(total_size_u64);
    const uint32_t actual_crc = crc32c::Value(buf.subspan(4, total_size - 4));
    if (actual_crc != stored_crc) {
        return Status::Corruption("data record crc32c mismatch");
    }

    DecodedDataRecord rec;
    rec.key = std::string_view(reinterpret_cast<const char*>(base + kDataHeaderSize), key_size);
    rec.value = std::string_view(reinterpret_cast<const char*>(base + kDataHeaderSize + key_size), value_size);
    rec.timestamp_ns = timestamp_ns;
    rec.is_tombstone = (flags == kFlagTombstone);
    rec.record_size = total_size;
    return rec;
}

Status EncodeHintRecord(const HintRecordInput& input,
                        const CodecLimits& limits,
                        std::vector<uint8_t>& out) {
    if (input.key.empty()) {
        return Status::InvalidArgument("hint key must not be empty");
    }
    if (input.key.size() > limits.max_key_bytes) {
        return Status::InvalidArgument("hint key exceeds max_key_bytes");
    }
    if (input.record_size < kDataHeaderSize + input.key.size()) {
        return Status::InvalidArgument("hint record_size smaller than header + key");
    }

    const size_t total_size = kHintHeaderSize + input.key.size();
    const size_t start = out.size();
    out.resize(start + total_size);

    uint8_t* base = out.data() + start;
    WriteLE64(base + 4, input.timestamp_ns);
    WriteLE64(base + 12, input.record_offset);
    WriteLE32(base + 20, input.record_size);
    WriteLE32(base + 24, static_cast<uint32_t>(input.key.size()));
    std::memcpy(base + kHintHeaderSize, input.key.data(), input.key.size());

    const uint32_t crc = crc32c::Value(std::span<const uint8_t>(base + 4, total_size - 4));
    WriteLE32(base, crc);
    return Status::Ok();
}

Result<DecodedHintRecord> DecodeHintRecord(std::span<const uint8_t> buf,
                                           const CodecLimits& limits) {
    if (buf.size() < kHintHeaderSize) {
        return Status::Truncated("hint record header truncated");
    }

    const uint8_t* base = buf.data();
    const uint32_t stored_crc = ReadLE32(base);
    const uint64_t timestamp_ns = ReadLE64(base + 4);
    const uint64_t record_offset = ReadLE64(base + 12);
    const uint32_t record_size = ReadLE32(base + 20);
    const uint32_t key_size = ReadLE32(base + 24);

    if (key_size == 0 || key_size > limits.max_key_bytes) {
        return Status::Corruption("invalid key_size in hint record");
    }
    if (record_size < kDataHeaderSize + key_size) {
        return Status::Corruption("invalid record_size in hint record");
    }

    const uint64_t total_size_u64 = uint64_t{kHintHeaderSize} + uint64_t{key_size};
    if (total_size_u64 > buf.size()) {
        return Status::Truncated("hint record payload truncated");
    }

    const size_t total_size = static_cast<size_t>(total_size_u64);
    const uint32_t actual_crc = crc32c::Value(buf.subspan(4, total_size - 4));
    if (actual_crc != stored_crc) {
        return Status::Corruption("hint record crc32c mismatch");
    }

    DecodedHintRecord rec;
    rec.timestamp_ns = timestamp_ns;
    rec.record_offset = record_offset;
    rec.record_size = record_size;
    rec.key = std::string_view(reinterpret_cast<const char*>(base + kHintHeaderSize), key_size);
    rec.hint_record_size = total_size;
    return rec;
}

} // namespace bitcask
