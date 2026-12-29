#include <cstdint>
#include <cstring>
#include <exception>
#include <iostream>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "bitcask/db.hpp"
#include "bitcask/options.hpp"
#include "bitcask/status.hpp"
#include "bitcask/vfs.hpp"
#include "codec.hpp"
#include "segment.hpp"

using namespace bitcask;

namespace {

uint32_t ReadLE32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t ReadLE64(const uint8_t* p) {
    return static_cast<uint64_t>(p[0]) | (static_cast<uint64_t>(p[1]) << 8) |
           (static_cast<uint64_t>(p[2]) << 16) | (static_cast<uint64_t>(p[3]) << 24) |
           (static_cast<uint64_t>(p[4]) << 32) | (static_cast<uint64_t>(p[5]) << 40) |
           (static_cast<uint64_t>(p[6]) << 48) | (static_cast<uint64_t>(p[7]) << 56);
}

std::string EscapeBytes(std::string_view s) {
    std::string out;
    const size_t limit = s.size() > 64 ? 64 : s.size();
    static const char* kHex = "0123456789abcdef";
    for (size_t i = 0; i < limit; ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c >= 0x20 && c < 0x7f && c != '\\') {
            out.push_back(static_cast<char>(c));
        } else {
            out += "\\x";
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    if (s.size() > limit) out += "...";
    return out;
}

int Usage() {
    std::cerr << "Usage:\n"
              << "  bitcask_cli put <dir> <key> <value>\n"
              << "  bitcask_cli get <dir> <key>\n"
              << "  bitcask_cli del <dir> <key>\n"
              << "  bitcask_cli compact <dir>\n"
              << "  bitcask_cli stats <dir>\n"
              << "  bitcask_cli inspect <data-or-hint-file>\n";
    return 2;
}

int InspectDataFile(const std::shared_ptr<Vfs>& vfs, const std::string& path) {
    auto rd = vfs->OpenReadable(path);
    if (!rd.ok()) {
        std::cerr << "error: " << rd.status().ToString() << "\n";
        return 1;
    }
    auto size_res = rd.value()->Size();
    if (!size_res.ok()) {
        std::cerr << "error: " << size_res.status().ToString() << "\n";
        return 1;
    }
    const uint64_t file_size = size_res.value();
    const CodecLimits limits;
    uint64_t offset = 0;
    std::vector<uint8_t> record;
    while (offset < file_size) {
        const uint64_t remaining = file_size - offset;
        if (remaining < kDataHeaderSize) {
            std::cout << "offset=" << offset << " status=TRUNCATED remaining=" << remaining
                      << " (incomplete data header)\n";
            return 1;
        }
        uint8_t header[kDataHeaderSize];
        size_t got = 0;
        Status st = PReadExact(*rd.value(), offset, std::span<uint8_t>(header, kDataHeaderSize), &got);
        if (!st.ok() || got != kDataHeaderSize) {
            std::cout << "offset=" << offset << " status=IO_ERROR " << st.message() << "\n";
            return 1;
        }
        const uint32_t stored_crc = ReadLE32(header);
        (void)stored_crc;
        const uint8_t flags = header[4];
        const uint32_t key_size = ReadLE32(header + 5);
        const uint32_t value_size = ReadLE32(header + 9);
        const uint64_t ts = ReadLE64(header + 13);

        auto hdr_res = DecodeDataHeader(std::span<const uint8_t>(header, kDataHeaderSize), limits);
        if (!hdr_res.ok()) {
            std::cout << "offset=" << offset << " flags=" << static_cast<unsigned>(flags)
                      << " timestamp=" << ts << " key_size=" << key_size
                      << " value_size=" << value_size << " status=CORRUPT("
                      << hdr_res.status().message() << ")\n";
            return 1;
        }
        const uint64_t total = hdr_res.value().total_size;
        if (total > remaining) {
            std::cout << "offset=" << offset << " flags=" << static_cast<unsigned>(flags)
                      << " timestamp=" << ts << " key_size=" << key_size
                      << " value_size=" << value_size << " claimed_size=" << total
                      << " remaining=" << remaining << " status=TRUNCATED\n";
            return 1;
        }
        record.resize(static_cast<size_t>(total));
        std::memcpy(record.data(), header, kDataHeaderSize);
        if (total > kDataHeaderSize) {
            size_t payload_got = 0;
            Status pst = PReadExact(*rd.value(), offset + kDataHeaderSize,
                                    std::span<uint8_t>(record.data() + kDataHeaderSize,
                                                       static_cast<size_t>(total) - kDataHeaderSize),
                                    &payload_got);
            if (!pst.ok() || payload_got != static_cast<size_t>(total) - kDataHeaderSize) {
                std::cout << "offset=" << offset << " status=IO_ERROR " << pst.message() << "\n";
                return 1;
            }
        }
        auto decoded = DecodeDataRecord(std::span<const uint8_t>(record.data(), record.size()), limits);
        std::cout << "offset=" << offset << " flags=" << static_cast<unsigned>(flags) << " ("
                  << ((flags == kFlagTombstone) ? "TOMBSTONE" : "PUT") << ")"
                  << " timestamp=" << ts << " key_size=" << key_size
                  << " value_size=" << value_size << " total_size=" << total
                  << " crc=" << (decoded.ok() ? "OK" : "FAIL");
        if (decoded.ok()) {
            std::cout << " key=" << EscapeBytes(decoded.value().key);
        } else {
            std::cout << " status=CORRUPT(" << decoded.status().message() << ")";
        }
        std::cout << "\n";
        if (!decoded.ok()) return 1;
        offset += total;
    }
    std::cout << "summary: " << file_size << " bytes, all records valid\n";
    return 0;
}

int InspectHintFile(const std::shared_ptr<Vfs>& vfs, const std::string& path) {
    auto rd = vfs->OpenReadable(path);
    if (!rd.ok()) {
        std::cerr << "error: " << rd.status().ToString() << "\n";
        return 1;
    }
    auto size_res = rd.value()->Size();
    if (!size_res.ok()) {
        std::cerr << "error: " << size_res.status().ToString() << "\n";
        return 1;
    }
    const uint64_t file_size = size_res.value();
    const CodecLimits limits;
    uint64_t offset = 0;
    std::vector<uint8_t> record;
    while (offset < file_size) {
        const uint64_t remaining = file_size - offset;
        if (remaining < kHintHeaderSize) {
            std::cout << "offset=" << offset << " status=TRUNCATED remaining=" << remaining
                      << " (incomplete hint header)\n";
            return 1;
        }
        uint8_t header[kHintHeaderSize];
        size_t got = 0;
        Status st = PReadExact(*rd.value(), offset, std::span<uint8_t>(header, kHintHeaderSize), &got);
        if (!st.ok() || got != kHintHeaderSize) {
            std::cout << "offset=" << offset << " status=IO_ERROR " << st.message() << "\n";
            return 1;
        }
        const uint64_t ts = ReadLE64(header + 4);
        const uint64_t record_offset = ReadLE64(header + 12);
        const uint32_t record_size = ReadLE32(header + 20);
        const uint32_t key_size = ReadLE32(header + 24);
        if (key_size == 0 || key_size > limits.max_key_bytes) {
            std::cout << "offset=" << offset << " timestamp=" << ts
                      << " record_offset=" << record_offset << " record_size=" << record_size
                      << " key_size=" << key_size << " status=CORRUPT(invalid key_size)\n";
            return 1;
        }
        const uint64_t total = static_cast<uint64_t>(kHintHeaderSize) + key_size;
        if (total > remaining) {
            std::cout << "offset=" << offset << " timestamp=" << ts
                      << " record_offset=" << record_offset << " record_size=" << record_size
                      << " key_size=" << key_size << " claimed_size=" << total
                      << " remaining=" << remaining << " status=TRUNCATED\n";
            return 1;
        }
        record.resize(static_cast<size_t>(total));
        std::memcpy(record.data(), header, kHintHeaderSize);
        size_t key_got = 0;
        Status kst = PReadExact(*rd.value(), offset + kHintHeaderSize,
                                std::span<uint8_t>(record.data() + kHintHeaderSize, key_size), &key_got);
        if (!kst.ok() || key_got != key_size) {
            std::cout << "offset=" << offset << " status=IO_ERROR " << kst.message() << "\n";
            return 1;
        }
        auto decoded = DecodeHintRecord(std::span<const uint8_t>(record.data(), record.size()), limits);
        std::cout << "offset=" << offset << " timestamp=" << ts
                  << " record_offset=" << record_offset << " record_size=" << record_size
                  << " key_size=" << key_size << " hint_size=" << total
                  << " crc=" << (decoded.ok() ? "OK" : "FAIL");
        if (decoded.ok()) {
            std::cout << " key=" << EscapeBytes(decoded.value().key);
        } else {
            std::cout << " status=CORRUPT(" << decoded.status().message() << ")";
        }
        std::cout << "\n";
        if (!decoded.ok()) return 1;
        offset += total;
    }
    std::cout << "summary: " << file_size << " bytes, all hint records valid\n";
    return 0;
}

int CmdInspect(const std::string& path) {
    std::shared_ptr<Vfs> vfs = DefaultVfs();
    const size_t slash = path.find_last_of("/\\");
    const std::string base = (slash == std::string::npos) ? path : path.substr(slash + 1);
    auto ends_with = [&](std::string_view suffix) {
        return base.size() >= suffix.size() &&
               base.compare(base.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    if (ends_with(".hint") || ends_with(".hint.tmp")) {
        return InspectHintFile(vfs, path);
    }
    return InspectDataFile(vfs, path);
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) return Usage();
    const std::string cmd = argv[1];
    try {
        if (cmd == "inspect") {
            if (argc != 3) return Usage();
            return CmdInspect(argv[2]);
        }
        if (cmd == "put") {
            if (argc != 5) return Usage();
            auto res = DB::Open(argv[2], Options{});
            if (!res.ok()) {
                std::cerr << "error: " << res.status().ToString() << "\n";
                return 1;
            }
            Status st = res.value()->Put(argv[3], argv[4]);
            if (!st.ok()) {
                std::cerr << "error: " << st.ToString() << "\n";
                return 1;
            }
            Status sync = res.value()->Sync();
            if (!sync.ok()) {
                std::cerr << "error: " << sync.ToString() << "\n";
                return 1;
            }
            std::cout << "OK\n";
            return 0;
        }
        if (cmd == "get") {
            if (argc != 4) return Usage();
            Options opts;
            opts.create_if_missing = false;
            auto res = DB::Open(argv[2], opts);
            if (!res.ok()) {
                std::cerr << "error: " << res.status().ToString() << "\n";
                return 1;
            }
            auto got = res.value()->Get(argv[3]);
            if (!got.ok()) {
                std::cerr << "error: " << got.status().ToString() << "\n";
                return 1;
            }
            if (!got.value().has_value()) {
                std::cerr << "not found: " << argv[3] << "\n";
                return 1;
            }
            std::cout << *got.value() << "\n";
            return 0;
        }
        if (cmd == "del") {
            if (argc != 4) return Usage();
            Options opts;
            opts.create_if_missing = false;
            auto res = DB::Open(argv[2], opts);
            if (!res.ok()) {
                std::cerr << "error: " << res.status().ToString() << "\n";
                return 1;
            }
            Status st = res.value()->Delete(argv[3]);
            if (!st.ok()) {
                std::cerr << "error: " << st.ToString() << "\n";
                return 1;
            }
            Status sync = res.value()->Sync();
            if (!sync.ok()) {
                std::cerr << "error: " << sync.ToString() << "\n";
                return 1;
            }
            std::cout << "OK\n";
            return 0;
        }
        if (cmd == "compact") {
            if (argc != 3) return Usage();
            Options opts;
            opts.create_if_missing = false;
            auto res = DB::Open(argv[2], opts);
            if (!res.ok()) {
                std::cerr << "error: " << res.status().ToString() << "\n";
                return 1;
            }
            Status st = res.value()->Compact();
            if (!st.ok()) {
                std::cerr << "error: " << st.ToString() << "\n";
                return 1;
            }
            std::cout << "OK\n";
            return 0;
        }
        if (cmd == "stats") {
            if (argc != 3) return Usage();
            Options opts;
            opts.create_if_missing = false;
            auto res = DB::Open(argv[2], opts);
            if (!res.ok()) {
                std::cerr << "error: " << res.status().ToString() << "\n";
                return 1;
            }
            const Stats st = res.value()->GetStats();
            std::cout << "live_keys: " << st.live_keys << "\n"
                      << "live_bytes: " << st.live_bytes << "\n"
                      << "total_disk_bytes: " << st.total_disk_bytes << "\n"
                      << "segment_count: " << st.segment_count << "\n";
            return 0;
        }
        return Usage();
    } catch (const std::exception& ex) {
        std::cerr << "error: " << ex.what() << "\n";
        return 1;
    }
}
