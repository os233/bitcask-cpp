#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "bitcask/options.hpp"
#include "bitcask/status.hpp"
#include "bitcask/vfs.hpp"
#include "codec.hpp"

namespace bitcask {

enum class FileKind : uint8_t {
    kUnknown = 0,
    kData,
    kHint,
    kDataTmp,
    kHintTmp,
};

struct ParsedFileName {
    FileKind kind = FileKind::kUnknown;
    uint32_t file_id = 0;
};

std::string DataFileName(uint32_t file_id);
std::string HintFileName(uint32_t file_id);
std::string DataTmpFileName(uint32_t file_id);
std::string HintTmpFileName(uint32_t file_id);
ParsedFileName ParseFileName(std::string_view name);

struct DataHeaderInfo {
    uint8_t flags = 0;
    uint32_t key_size = 0;
    uint32_t value_size = 0;
    uint64_t timestamp_ns = 0;
    uint64_t total_size = 0;
};

// Parses and validates the 21-byte data record header without touching payload.
Result<DataHeaderInfo> DecodeDataHeader(std::span<const uint8_t> header, const CodecLimits& limits);

// Reads exactly dst.size() bytes unless EOF; bytes_read receives actual count.
Status PReadExact(const ReadableFile& file, uint64_t offset, std::span<uint8_t> dst,
                  size_t* bytes_read);

using DataRecordVisitor = std::function<Status(uint64_t offset, const DecodedDataRecord& record)>;

struct ScanOutcome {
    uint64_t valid_end = 0;
    uint64_t max_timestamp = 0;
    uint64_t record_count = 0;
};

// Sequentially scans a .data file starting at offset 0.
// - Strict mode (allow_incomplete_tail=false): any truncation or corruption
//   immediately returns kCorruption.
// - Recovery mode (allow_incomplete_tail=true): only an incomplete trailing
//   record (or trailing bytes shorter than the header) stops the scan cleanly;
//   any corrupt header or complete record with a failed CRC returns kCorruption.
Status ScanDataFile(const ReadableFile& file, uint64_t file_size, const CodecLimits& limits,
                    bool allow_incomplete_tail, const DataRecordVisitor& visitor, ScanOutcome& outcome);

struct HintEntry {
    std::string key;
    uint64_t timestamp_ns = 0;
    uint64_t record_offset = 0;
    uint32_t record_size = 0;
};

// Parses an entire .hint file. Returns an error (kCorruption/kTruncated/kIoError)
// if any entry is malformed or trailing bytes remain.
Status ReadHintEntries(const ReadableFile& file, uint64_t file_size, const CodecLimits& limits,
                       std::vector<HintEntry>& entries);

} // namespace bitcask
