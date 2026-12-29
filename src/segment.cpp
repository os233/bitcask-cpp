#include "segment.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>

namespace bitcask {
namespace {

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

std::string FormatName(uint32_t file_id, const char* suffix) {
    char buf[32];
    const int n = std::snprintf(buf, sizeof(buf), "%06u", static_cast<unsigned>(file_id));
    std::string out;
    if (n > 0) out.assign(buf, static_cast<size_t>(n));
    out += suffix;
    return out;
}

} // namespace

std::string DataFileName(uint32_t file_id) { return FormatName(file_id, ".data"); }
std::string HintFileName(uint32_t file_id) { return FormatName(file_id, ".hint"); }
std::string DataTmpFileName(uint32_t file_id) { return FormatName(file_id, ".data.tmp"); }
std::string HintTmpFileName(uint32_t file_id) { return FormatName(file_id, ".hint.tmp"); }

ParsedFileName ParseFileName(std::string_view name) {
    ParsedFileName result;
    size_t i = 0;
    uint64_t value = 0;
    while (i < name.size() && name[i] >= '0' && name[i] <= '9') {
        const uint64_t digit = static_cast<uint64_t>(name[i] - '0');
        if (value > (static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()) - digit) / 10ULL) {
            return result; // Overflow -> unknown.
        }
        value = value * 10ULL + digit;
        ++i;
    }
    if (i == 0) return result;
    const std::string_view rest = name.substr(i);
    if (rest == ".data.tmp") {
        result.kind = FileKind::kDataTmp;
    } else if (rest == ".hint.tmp") {
        result.kind = FileKind::kHintTmp;
    } else if (rest == ".data") {
        result.kind = FileKind::kData;
    } else if (rest == ".hint") {
        result.kind = FileKind::kHint;
    } else {
        return result;
    }
    result.file_id = static_cast<uint32_t>(value);
    return result;
}

Result<DataHeaderInfo> DecodeDataHeader(std::span<const uint8_t> header, const CodecLimits& limits) {
    if (header.size() < kDataHeaderSize) {
        return Status::Truncated("data record header truncated");
    }
    const uint8_t* base = header.data();
    (void)ReadLE32(base); // crc32c (validated when decoding full record)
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
    const uint64_t total_size =
        uint64_t{kDataHeaderSize} + uint64_t{key_size} + uint64_t{value_size};
    if (total_size > std::numeric_limits<uint32_t>::max()) {
        return Status::Corruption("data record total size overflow");
    }
    DataHeaderInfo info;
    info.flags = flags;
    info.key_size = key_size;
    info.value_size = value_size;
    info.timestamp_ns = timestamp_ns;
    info.total_size = total_size;
    return info;
}

Status PReadExact(const ReadableFile& file, uint64_t offset, std::span<uint8_t> dst,
                  size_t* bytes_read) {
    size_t got = 0;
    Status st = file.PRead(offset, dst, &got);
    if (bytes_read != nullptr) *bytes_read = got;
    if (!st.ok()) return st;
    return Status::Ok();
}

namespace {

// These reads are wholly inside the size observed by recovery. A short read is
// not evidence of a torn append; treating it as EOF could discard synced data.
Status ReadKnownRange(const ReadableFile& file, uint64_t offset, std::span<uint8_t> dst) {
    size_t got = 0;
    Status st = PReadExact(file, offset, dst, &got);
    if (!st.ok()) return st;
    if (got != dst.size()) return Status::IoError("short read within reported data file size");
    return Status::Ok();
}

// A single complete, CRC-valid record after a suspect header is enough to
// refuse truncation; there can also be a genuinely torn append after it.
// Inconclusive I/O must propagate, not authorize repair. Embedded record-shaped
// payload can cause a conservative refusal, never deletion of an intact record.
Status CheckForIntactSuccessor(const ReadableFile& file, uint64_t search_start, uint64_t file_size,
                               const CodecLimits& limits) {
    constexpr uint64_t kMinRecordSize = kDataHeaderSize + 1;
    if (file_size < kMinRecordSize) return Status::Ok();
    std::vector<uint8_t> buf;
    for (uint64_t pos = search_start; pos <= file_size - kMinRecordSize; ++pos) {
        uint8_t header_bytes[kDataHeaderSize];
        Status st = ReadKnownRange(file, pos, header_bytes);
        if (!st.ok()) return st;
        auto hdr = DecodeDataHeader(header_bytes, limits);
        if (!hdr.ok() || hdr.value().total_size > file_size - pos) continue;
        buf.resize(static_cast<size_t>(hdr.value().total_size));
        std::memcpy(buf.data(), header_bytes, kDataHeaderSize);
        st = ReadKnownRange(file, pos + kDataHeaderSize, std::span<uint8_t>(buf).subspan(kDataHeaderSize));
        if (!st.ok()) return st;
        if (DecodeDataRecord(buf, limits).ok()) {
            return Status::Corruption("incomplete record claims beyond EOF but an intact record follows");
        }
    }
    return Status::Ok();
}

} // namespace

Status ScanDataFile(const ReadableFile& file, uint64_t file_size, const CodecLimits& limits,
                    bool allow_incomplete_tail, const DataRecordVisitor& visitor,
                    ScanOutcome& outcome) {
    outcome = ScanOutcome{};
    uint64_t offset = 0;
    std::vector<uint8_t> record_buf;
    while (offset < file_size) {
        const uint64_t remaining = file_size - offset;
        if (remaining < kDataHeaderSize) {
            if (allow_incomplete_tail) {
                // Fewer than a header's worth of bytes cannot contain a successor.
                outcome.valid_end = offset;
                return Status::Ok();
            }
            return Status::Corruption("truncated record header in immutable segment");
        }
        uint8_t header_bytes[kDataHeaderSize];
        Status st = ReadKnownRange(file, offset, header_bytes);
        if (!st.ok()) return st;
        auto header_res = DecodeDataHeader(std::span<const uint8_t>(header_bytes, kDataHeaderSize), limits);
        if (!header_res.ok()) {
            // A corrupt header is never treated as an incomplete tail: prefix
            // truncation of a valid record always leaves a valid header.
            return Status::Corruption(std::string("corrupt data header: ") +
                                      std::string(header_res.status().message()));
        }
        const DataHeaderInfo& hdr = header_res.value();
        if (hdr.total_size > remaining) {
            if (allow_incomplete_tail) {
                st = CheckForIntactSuccessor(file, offset + 1, file_size, limits);
                if (!st.ok()) return st;
                outcome.valid_end = offset;
                return Status::Ok();
            }
            return Status::Corruption("truncated data record in immutable segment");
        }
        const size_t total = static_cast<size_t>(hdr.total_size);
        record_buf.resize(total);
        std::memcpy(record_buf.data(), header_bytes, kDataHeaderSize);
        st = ReadKnownRange(file, offset + kDataHeaderSize,
                            std::span<uint8_t>(record_buf).subspan(kDataHeaderSize));
        if (!st.ok()) return st;
        auto decoded = DecodeDataRecord(std::span<const uint8_t>(record_buf.data(), total), limits);
        if (!decoded.ok()) {
            // Complete record present but malformed/CRC failed -> never truncate,
            // even at EOF of the active segment.
            return Status::Corruption(std::string("data record error: ") +
                                      std::string(decoded.status().message()));
        }
        const DecodedDataRecord& rec = decoded.value();
        st = visitor(offset, rec);
        if (!st.ok()) return st;
        outcome.max_timestamp = std::max(outcome.max_timestamp, rec.timestamp_ns);
        ++outcome.record_count;
        offset += total;
        outcome.valid_end = offset;
    }
    outcome.valid_end = offset;
    return Status::Ok();
}

Status ReadHintEntries(const ReadableFile& file, uint64_t file_size, const CodecLimits& limits,
                       std::vector<HintEntry>& entries) {
    entries.clear();
    uint64_t offset = 0;
    uint8_t header_bytes[kHintHeaderSize];
    std::vector<uint8_t> buf;
    while (offset < file_size) {
        const uint64_t remaining = file_size - offset;
        if (remaining < kHintHeaderSize) {
            return Status::Truncated("hint header truncated");
        }
        size_t got = 0;
        Status st = PReadExact(file, offset, std::span<uint8_t>(header_bytes, kHintHeaderSize), &got);
        if (!st.ok()) return st;
        if (got != kHintHeaderSize) return Status::Truncated("hint header short read");

        const uint32_t key_size = ReadLE32(header_bytes + 24);
        if (key_size == 0 || key_size > limits.max_key_bytes) {
            return Status::Corruption("invalid key_size in hint record");
        }
        const uint64_t total = uint64_t{kHintHeaderSize} + uint64_t{key_size};
        if (total > remaining) {
            return Status::Truncated("hint record truncated");
        }
        buf.resize(static_cast<size_t>(total));
        std::memcpy(buf.data(), header_bytes, kHintHeaderSize);
        size_t key_got = 0;
        st = PReadExact(file, offset + kHintHeaderSize,
                        std::span<uint8_t>(buf.data() + kHintHeaderSize, key_size), &key_got);
        if (!st.ok()) return st;
        if (key_got != key_size) return Status::Truncated("hint key short read");

        auto decoded = DecodeHintRecord(std::span<const uint8_t>(buf.data(), buf.size()), limits);
        if (!decoded.ok()) {
            return Status::Corruption(std::string("hint record error: ") +
                                      std::string(decoded.status().message()));
        }
        const DecodedHintRecord& rec = decoded.value();
        HintEntry entry;
        entry.key.assign(rec.key.data(), rec.key.size());
        entry.timestamp_ns = rec.timestamp_ns;
        entry.record_offset = rec.record_offset;
        entry.record_size = rec.record_size;
        entries.push_back(std::move(entry));
        offset += total;
    }
    if (offset != file_size) {
        return Status::Corruption("hint file trailing bytes");
    }
    return Status::Ok();
}

} // namespace bitcask
