#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "bitcask/db.hpp"
#include "bitcask/options.hpp"
#include "codec.hpp"
#include "fault_vfs.hpp"

using namespace bitcask;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0) return 0;
    // Keep per-input work bounded; the fuzzer only cares about parser/recovery paths.
    if (size > 64 * 1024) size = 64 * 1024;

    const size_t cut1 = size / 3;
    const size_t cut2 = (2 * size) / 3;
    const std::string root = "fuzzdb";

    Options opts;
    opts.max_key_bytes = 64;
    opts.max_value_bytes = 512;
    opts.max_segment_bytes = 4096;
    opts.sync_on_write = false;
    opts.verify_checksums_on_read = true;
    opts.create_if_missing = true;

    auto vfs = std::make_shared<test::FaultVfs>();
    vfs->SeedEmptyDir(root);
    const std::span<const uint8_t> bytes(data, size);
    if ((data[0] & 1U) == 0) {
        // Completely untrusted segments and hint.
        vfs->SeedFile(root + "/000001.data", bytes.first(cut1));
        vfs->SeedFile(root + "/000001.hint", bytes.subspan(cut1, cut2 - cut1));
        vfs->SeedFile(root + "/000002.data", bytes.subspan(cut2));
    } else {
        // Random input almost never has a valid CRC. Start with a real record and
        // matching hint so mutations also reach hint validation and tail recovery.
        const auto limits = CodecLimits::FromOptions(opts);
        const std::string_view payload(reinterpret_cast<const char*>(data), size < 128 ? size : 128);
        std::vector<uint8_t> record, hint;
        if (!EncodeDataRecord({"a", payload, 1U, false}, limits, record).ok() ||
            !EncodeHintRecord({1U, 0U, static_cast<uint32_t>(record.size()), "a"}, limits, hint).ok())
            std::abort(); // Invalid harness fixture, not an allowable input rejection.
        if ((data[0] & 2U) != 0)
            hint.insert(hint.end(), data + cut1, data + cut2);
        vfs->SeedFile(root + "/000001.data", record);
        vfs->SeedFile(root + "/000001.hint", hint);
        if ((data[0] & 4U) != 0)
            record.insert(record.end(), data + cut2, data + size);
        vfs->SeedFile(root + "/000002.data", record);
    }

    auto res = DB::Open(root, opts, vfs);
    if (!res.ok()) return 0;
    std::unique_ptr<DB> db(std::move(res.value()));

    (void)db->Get("a");
    (void)db->Get("fuzz_key");
    (void)db->Get(std::string_view(reinterpret_cast<const char*>(data), 1));

    std::string key = "fuzz_key";
    std::string value(reinterpret_cast<const char*>(data), size < 200 ? size : 200);
    if (db->Put(key, value).ok()) {
        auto read = db->Get(key);
        if (!read.ok() || read.value() != value) std::abort();
    }
    (void)db->Delete(key);
    (void)db->Sync();
    (void)db->Compact();
    (void)db->Put("another_key", "another_value");
    (void)db->Sync();
    (void)db->Get("another_key");
    (void)db->GetStats();
    return 0;
}
