#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "bitcask/db.hpp"
#include "codec.hpp"
#include "fault_vfs.hpp"
#include "segment.hpp"
#include "test_harness.hpp"

using namespace bitcask;
using bitcask::test::FaultVfs;

namespace {

using OptStr = std::optional<std::string>;

std::unique_ptr<DB> OpenDb(const std::shared_ptr<FaultVfs>& vfs, const std::string& root,
                           const Options& opts = {}) {
    auto res = DB::Open(root, opts, vfs);
    if (!res.ok()) {
        throw bitcask::test::AssertionFailure("DB::Open failed: " + res.status().ToString());
    }
    return std::unique_ptr<DB>(std::move(res.value()));
}

void ExpectValue(DB& db, std::string_view key, const OptStr& expected) {
    auto res = db.Get(key);
    ASSERT_TRUE(res.ok());
    if (expected.has_value()) {
        ASSERT_TRUE(res.value().has_value());
        ASSERT_TRUE(*res.value() == *expected);
    } else {
        ASSERT_TRUE(!res.value().has_value());
    }
}

std::string RecKey(int i) {
    std::string k = "k" + std::to_string(i);
    return k;
}

} // namespace

TEST(TornWriteByteByByteRollback) {
    const std::string root = "torn_db";
    const std::string data_path = root + "/000001.data";
    Options opts;

    // Build the baseline: 10 synced records.
    std::vector<uint8_t> baseline;
    {
        auto vfs = std::make_shared<FaultVfs>();
        auto db = OpenDb(vfs, root, opts);
        for (int i = 0; i < 10; ++i) {
            ASSERT_TRUE(db->Put(RecKey(i), "base_value_" + std::to_string(i)).ok());
        }
        ASSERT_TRUE(db->Sync().ok());
        db.reset();
        ASSERT_TRUE(vfs->GetFileContent(data_path, baseline));
    }

    // Record 11 (~120 bytes) encoded independently.
    const std::string rec11_key = "torn_key_11";
    const std::string rec11_val(88, 'V');
    CodecLimits limits = CodecLimits::FromOptions(opts);
    std::vector<uint8_t> rec11;
    ASSERT_TRUE(EncodeDataRecord(DataRecordInput{rec11_key, rec11_val, 1000000ULL, false}, limits, rec11).ok());
    ASSERT_TRUE(rec11.size() >= 80 && rec11.size() <= 120);

    for (size_t len = 1; len < rec11.size(); ++len) {
        auto vfs = std::make_shared<FaultVfs>();
        std::vector<uint8_t> torn = baseline;
        torn.insert(torn.end(), rec11.begin(), rec11.begin() + static_cast<std::ptrdiff_t>(len));
        vfs->SeedFile(data_path, torn);

        auto db = OpenDb(vfs, root, opts);
        for (int i = 0; i < 10; ++i) {
            ExpectValue(*db, RecKey(i), OptStr("base_value_" + std::to_string(i)));
        }
        ExpectValue(*db, rec11_key, std::nullopt);

        // Continuing to write after recovery must work and persist.
        ASSERT_TRUE(db->Put("after_recovery", "fresh_value").ok());
        ASSERT_TRUE(db->Sync().ok());
        db.reset();
        db = OpenDb(vfs, root, opts);
        ExpectValue(*db, "after_recovery", OptStr("fresh_value"));
        ExpectValue(*db, rec11_key, std::nullopt);
        for (int i = 0; i < 10; ++i) {
            ExpectValue(*db, RecKey(i), OptStr("base_value_" + std::to_string(i)));
        }
    }
}

TEST(TruncateRawFileRollsBackIncompleteTail) {
    const std::string root = "trunc_db";
    const std::string data_path = root + "/000001.data";
    Options opts;
    std::vector<uint8_t> baseline;
    {
        auto vfs = std::make_shared<FaultVfs>();
        auto db = OpenDb(vfs, root, opts);
        for (int i = 0; i < 10; ++i) {
            ASSERT_TRUE(db->Put(RecKey(i), "baseline").ok());
        }
        ASSERT_TRUE(db->Sync().ok());
        db.reset();
        ASSERT_TRUE(vfs->GetFileContent(data_path, baseline));
    }
    auto vfs = std::make_shared<FaultVfs>();
    vfs->SeedFile(data_path, baseline);
    {
        auto db = OpenDb(vfs, root, opts);
        ASSERT_TRUE(db->Put("eleventh", std::string(50, 'q')).ok());
        ASSERT_TRUE(db->Sync().ok());
        db.reset();
        std::vector<uint8_t> with11;
        ASSERT_TRUE(vfs->GetFileContent(data_path, with11));
        ASSERT_TRUE(with11.size() > baseline.size() + 10);
        const uint64_t cut = baseline.size() + 13; // Inside record 11's header/payload.
        ASSERT_TRUE(vfs->TruncateRawFile(data_path, cut).ok());
    }
    auto db = OpenDb(vfs, root, opts);
    for (int i = 0; i < 10; ++i) {
        ExpectValue(*db, RecKey(i), OptStr("baseline"));
    }
    ExpectValue(*db, "eleventh", std::nullopt);
    ASSERT_TRUE(db->Put("twelfth", "ok").ok());
    ASSERT_TRUE(db->Sync().ok());
    db.reset();
    db = OpenDb(vfs, root, opts);
    ExpectValue(*db, "twelfth", OptStr("ok"));
    ExpectValue(*db, "eleventh", std::nullopt);
}

TEST(MidSegmentCorruptionRejectedAndNotTruncated) {
    const std::string root = "corrupt_db";
    const std::string data_path = root + "/000001.data";
    Options opts;

    std::vector<uint8_t> original;
    uint64_t rec_offsets[20];
    size_t rec_sizes[20];
    {
        auto vfs = std::make_shared<FaultVfs>();
        auto db = OpenDb(vfs, root, opts);
        uint64_t off = 0;
        for (int i = 0; i < 20; ++i) {
            const std::string key = "key_" + std::to_string(i);
            const std::string val = "value_payload_" + std::to_string(i);
            rec_offsets[i] = off;
            rec_sizes[i] = kDataHeaderSize + key.size() + val.size();
            ASSERT_TRUE(db->Put(key, val).ok());
            off += rec_sizes[i];
        }
        ASSERT_TRUE(db->Sync().ok());
        db.reset();
        ASSERT_TRUE(vfs->GetFileContent(data_path, original));
    }
    ASSERT_TRUE(original.size() >= 12 * 10);

    auto check_rejected = [&](const std::string& label, const std::function<void(FaultVfs&)>& mutate) {
        (void)label;
        auto vfs = std::make_shared<FaultVfs>();
        vfs->SeedFile(data_path, original);
        mutate(*vfs);
        std::vector<uint8_t> corrupted_before;
        ASSERT_TRUE(vfs->GetFileContent(data_path, corrupted_before));
        auto res = DB::Open(root, opts, vfs);
        ASSERT_TRUE(!res.ok());
        ASSERT_EQ(res.status().code(), StatusCode::kCorruption);
        std::vector<uint8_t> after;
        ASSERT_TRUE(vfs->GetFileContent(data_path, after));
        ASSERT_EQ(after.size(), corrupted_before.size());
        ASSERT_TRUE(after == corrupted_before); // Must not truncate or repair.
    };

    // 1. Payload bit flip in record 5 (CRC failure in the middle).
    check_rejected("payload", [&](FaultVfs& v) {
        const uint64_t pos = rec_offsets[4] + kDataHeaderSize + 2;
        ASSERT_TRUE(v.FlipBitRawFile(data_path, pos, 3).ok());
    });

    // 2. Header flag bit flip in record 5.
    check_rejected("flags", [&](FaultVfs& v) {
        ASSERT_TRUE(v.FlipBitRawFile(data_path, rec_offsets[4] + 4, 1).ok());
    });

    // 3. Record 5 value_size tampered larger (within max_value_bytes) so the
    //    claimed record crosses EOF; intact records 6..20 follow it.
    check_rejected("value_size", [&](FaultVfs& v) {
        // value_size little-endian at offset+9..12; set high enough to exceed EOF.
        ASSERT_TRUE(v.FlipBitRawFile(data_path, rec_offsets[4] + 11, 4).ok()); // +1 MiB
    });

    // 4. Record 5 key_size tampered larger (within max_key_bytes).
    check_rejected("key_size", [&](FaultVfs& v) {
        ASSERT_TRUE(v.FlipBitRawFile(data_path, rec_offsets[4] + 6, 4).ok()); // +4096
    });

    // 5. Complete final record (20) with corrupted CRC must still be rejected:
    //    only clearly incomplete tails may be truncated.
    check_rejected("last_record_crc", [&](FaultVfs& v) {
        const uint64_t pos = rec_offsets[19] + kDataHeaderSize + 3;
        ASSERT_TRUE(v.FlipBitRawFile(data_path, pos, 0).ok());
    });
}

namespace {

// Four actually synced 23-byte records, then a bad length in B. C and D must
// remain recoverable by an operator even when DB::Open cannot proceed.
std::vector<uint8_t> FourSyncedRecords(bool damage_second) {
    auto vfs = std::make_shared<FaultVfs>();
    auto db = OpenDb(vfs, "resync");
    for (char key : std::string("abcd")) {
        ASSERT_TRUE(db->Put(std::string(1, key), "v").ok());
    }
    ASSERT_TRUE(db->Sync().ok());
    db.reset();
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(vfs->GetFileContent("resync/000001.data", bytes));
    ASSERT_EQ(bytes.size(), 4 * (kDataHeaderSize + 2));
    if (damage_second) bytes[kDataHeaderSize + 2 + 10] ^= 1; // value_size += 256
    return bytes;
}

void ExpectFailedOpenWithoutMutation(const std::shared_ptr<FaultVfs>& vfs,
                                     const std::vector<uint8_t>& before, StatusCode expected) {
    auto opened = DB::Open("resync", {}, vfs);
    std::vector<uint8_t> after;
    ASSERT_TRUE(vfs->GetFileContent("resync/000001.data", after));
    if (before != after) {
        throw bitcask::test::AssertionFailure("Open changed the active segment: " +
            std::to_string(before.size()) + " -> " + std::to_string(after.size()) + " bytes");
    }
    ASSERT_EQ(opened.status().code(), expected);
}

// A successful PRead is short even though the advertised Size still includes
// all requested bytes. The fixture is immutable; this must not signal a torn EOF.
class ShortReadAt final : public ReadableFile {
public:
    ShortReadAt(const ReadableFile& file, uint64_t bad_byte) : file_(file), bad_byte_(bad_byte) {}
    Status PRead(uint64_t offset, std::span<uint8_t> dst, size_t* got) const override {
        if (offset <= bad_byte_ && bad_byte_ - offset < dst.size()) {
            hit = true;
            dst = dst.first(static_cast<size_t>(bad_byte_ - offset));
        }
        return file_.PRead(offset, dst, got);
    }
    Result<uint64_t> Size() const override { return file_.Size(); }
    mutable bool hit = false;
private:
    const ReadableFile& file_;
    uint64_t bad_byte_;
};

void ExpectShortReadRejected(bool damaged_length, uint64_t bad_byte) {
    const auto bytes = FourSyncedRecords(damaged_length);
    auto vfs = std::make_shared<FaultVfs>();
    vfs->SeedFile("resync/000001.data", bytes);
    auto raw = vfs->OpenReadable("resync/000001.data");
    ASSERT_TRUE(raw.ok());
    ShortReadAt file(*raw.value(), bad_byte);
    ScanOutcome outcome;
    auto st = ScanDataFile(file, bytes.size(), CodecLimits::FromOptions({}), true,
        [](uint64_t, const DecodedDataRecord&) { return Status::Ok(); }, outcome);
    ASSERT_TRUE(file.hit);
    ASSERT_EQ(st.code(), StatusCode::kIoError);
}

} // namespace

TEST(ResyncRefusesIntactSuccessorsBeforeTornTail) {
    auto bytes = FourSyncedRecords(true);
    bytes.insert(bytes.end(), {1, 2, 3}); // incomplete final (unsynced) header
    auto vfs = std::make_shared<FaultVfs>();
    vfs->SeedFile("resync/000001.data", bytes);
    ExpectFailedOpenWithoutMutation(vfs, bytes, StatusCode::kCorruption);
}

TEST(ResyncReadErrorDoesNotAuthorizeTruncation) {
    const auto bytes = FourSyncedRecords(true);
    auto vfs = std::make_shared<FaultVfs>();
    vfs->SeedFile("resync/000001.data", bytes);
    // A header/payload, B header, then the first resync probe.
    vfs->InjectIoError(FaultVfs::OpType::kPRead, 4);
    ExpectFailedOpenWithoutMutation(vfs, bytes, StatusCode::kIoError);
    ExpectFailedOpenWithoutMutation(vfs, bytes, StatusCode::kCorruption); // retry
}

TEST(ActiveScanRejectsInBoundsShortReads) {
    ExpectShortReadRejected(false, 0);                // A header
    ExpectShortReadRejected(false, kDataHeaderSize);  // A payload
}

TEST(ResyncRejectsShortProbeHeader) {
    ExpectShortReadRejected(true, kDataHeaderSize + 2 + kDataHeaderSize);
}

TEST(ResyncRejectsShortCandidatePayload) {
    ExpectShortReadRejected(true, 2 * (kDataHeaderSize + 2) + kDataHeaderSize);
}

TEST(ActiveTrailingGarbageIsTruncated) {
    const std::string root = "garbage_db";
    const std::string data_path = root + "/000001.data";
    Options opts;
    std::vector<uint8_t> original;
    {
        auto vfs = std::make_shared<FaultVfs>();
        auto db = OpenDb(vfs, root, opts);
        ASSERT_TRUE(db->Put("alpha", "one").ok());
        ASSERT_TRUE(db->Put("beta", "two").ok());
        ASSERT_TRUE(db->Sync().ok());
        db.reset();
        ASSERT_TRUE(vfs->GetFileContent(data_path, original));
    }
    auto vfs = std::make_shared<FaultVfs>();
    std::vector<uint8_t> with_garbage = original;
    with_garbage.insert(with_garbage.end(), {0xDE, 0xAD, 0xBE, 0xEF, 0x01}); // 5 trailing bytes
    vfs->SeedFile(data_path, with_garbage);
    auto db = OpenDb(vfs, root, opts);
    ExpectValue(*db, "alpha", OptStr("one"));
    ExpectValue(*db, "beta", OptStr("two"));
    std::vector<uint8_t> recovered;
    ASSERT_TRUE(vfs->GetFileContent(data_path, recovered));
    ASSERT_EQ(recovered.size(), original.size());
    ASSERT_TRUE(db->Put("gamma", "three").ok());
    ASSERT_TRUE(db->Sync().ok());
}

TEST(RandomCrashOracle1000Rounds) {
    const std::string root = "crash_oracle_db";
    auto vfs = std::make_shared<FaultVfs>();
    Options opts;
    opts.sync_on_write = false;

    std::mt19937_64 rng(0xC0FFEE20261229ULL);
    const std::vector<std::string> keys = {"a", "b", "c", std::string("d\0e", 3), "f", "g", "h", "i", "j"};
    std::vector<std::string> values = {"", "v1", "value-two", std::string("x\0y", 3), "longer-value-1234567890"};
    std::vector<std::string> all_keys;

    std::unordered_map<std::string, std::string> synced_map;
    std::unordered_map<std::string, std::set<OptStr>> allowed;
    std::unordered_map<std::string, std::string> current;

    auto db = OpenDb(vfs, root, opts);

    for (int round = 0; round < 1000; ++round) {
        current = synced_map;
        allowed.clear();

        auto touch = [&](const std::string& key) {
            if (allowed.find(key) != allowed.end()) return;
            auto it = synced_map.find(key);
            std::set<OptStr> s;
            if (it == synced_map.end()) {
                s.insert(std::nullopt);
            } else {
                s.insert(OptStr(it->second));
            }
            allowed.emplace(key, std::move(s));
        };

        const int op_count = 10 + static_cast<int>(rng() % 21);
        for (int op = 0; op < op_count; ++op) {
            const std::string& key = keys[static_cast<size_t>(rng() % keys.size())];
            if (std::find(all_keys.begin(), all_keys.end(), key) == all_keys.end()) {
                all_keys.push_back(key);
            }
            const uint64_t action = rng() % 100;
            if (action < 55) {
                const std::string val = values[static_cast<size_t>(rng() % values.size())] + "r" +
                                        std::to_string(round);
                touch(key);
                ASSERT_TRUE(db->Put(key, val).ok());
                allowed[key].insert(OptStr(val));
                current[key] = val;
            } else if (action < 80) {
                touch(key);
                ASSERT_TRUE(db->Delete(key).ok());
                allowed[key].insert(std::nullopt);
                current.erase(key);
            } else {
                ASSERT_TRUE(db->Sync().ok());
                synced_map = current;
                allowed.clear();
            }
        }

        FaultVfs::CrashConfig cfg;
        cfg.mode = static_cast<FaultVfs::CrashMode>(round % 3);
        cfg.seed = static_cast<uint64_t>(round) * uint64_t{1315423911} + uint64_t{17};
        cfg.model_dir_durability = true;
        vfs->SimulateCrash(cfg);
        db.reset();
        auto reopened = DB::Open(root, opts, vfs);
        ASSERT_TRUE(reopened.ok());
        db = std::unique_ptr<DB>(std::move(reopened.value()));

        // Verify every key ever seen against the durability oracle.
        std::unordered_map<std::string, std::string> recovered_map;
        for (const std::string& key : all_keys) {
            auto res = db->Get(key);
            ASSERT_TRUE(res.ok());
            const OptStr& got = res.value();
            auto ait = allowed.find(key);
            if (ait != allowed.end()) {
                ASSERT_TRUE(ait->second.find(got) != ait->second.end());
            } else {
                auto sit = synced_map.find(key);
                if (sit == synced_map.end()) {
                    ASSERT_TRUE(!got.has_value());
                } else {
                    ASSERT_TRUE(got.has_value());
                    ASSERT_TRUE(*got == sit->second);
                }
            }
            if (got.has_value()) recovered_map[key] = *got;
        }
        const Stats stats = db->GetStats();
        ASSERT_EQ(stats.live_keys, static_cast<uint64_t>(recovered_map.size()));

        // The recovered state is now the durable baseline for the next round.
        synced_map = std::move(recovered_map);
        allowed.clear();
    }
}

TEST(IoErrorAppendShortWriteRollsBackOrMarksUnwritable) {
    const std::string root = "io_db";
    const std::string data_path = root + "/000001.data";
    auto vfs = std::make_shared<FaultVfs>();
    Options opts;
    auto db = OpenDb(vfs, root, opts);

    ASSERT_TRUE(db->Put("k", "old_value").ok());
    ASSERT_TRUE(db->Sync().ok());
    std::vector<uint8_t> clean;
    ASSERT_TRUE(vfs->GetFileContent(data_path, clean));
    const size_t clean_size = clean.size();

    // Short append followed by successful rollback.
    vfs->InjectShortAppend(1, 7);
    Status st = db->Put("k", "new_value_that_fails");
    ASSERT_EQ(st.code(), StatusCode::kIoError);
    ExpectValue(*db, "k", OptStr("old_value"));
    std::vector<uint8_t> after_rollback;
    ASSERT_TRUE(vfs->GetFileContent(data_path, after_rollback));
    ASSERT_EQ(after_rollback.size(), clean_size);
    ASSERT_TRUE(after_rollback == clean);

    // Database remains usable after the rolled-back failure.
    ASSERT_TRUE(db->Put("k", "newer_value").ok());
    ASSERT_TRUE(db->Sync().ok());
    db.reset();
    db = OpenDb(vfs, root, opts);
    ExpectValue(*db, "k", OptStr("newer_value"));

    // Rollback failure (Truncate also fails) -> explicit unwritable state.
    vfs->ClearInjections();
    vfs->InjectShortAppend(1, 5);
    vfs->InjectIoError(FaultVfs::OpType::kTruncate, 1);
    st = db->Put("k", "cannot_write");
    ASSERT_EQ(st.code(), StatusCode::kIoError);
    ExpectValue(*db, "k", OptStr("newer_value"));
    st = db->Put("k2", "should_not_append");
    ASSERT_EQ(st.code(), StatusCode::kIoError);
    ExpectValue(*db, "k2", std::nullopt);
    ExpectValue(*db, "k", OptStr("newer_value"));
    // Sync is also refused in the explicit unwritable state.
    ASSERT_EQ(db->Sync().code(), StatusCode::kIoError);

    // A crash drops the torn partial tail; the last synced data is intact.
    FaultVfs::CrashConfig cfg;
    cfg.mode = FaultVfs::CrashMode::kDropUnsynced;
    cfg.seed = 7;
    vfs->SimulateCrash(cfg);
    db.reset();
    db = OpenDb(vfs, root, opts);
    ExpectValue(*db, "k", OptStr("newer_value"));
    ExpectValue(*db, "k2", std::nullopt);
}

TEST(IoErrorSyncFailurePreservesSyncedDataAndKeyDir) {
    // sync_on_write = true: Sync failure during Put must not pollute KeyDir
    // and must not lose previously synced data.
    const std::string root = "sync_io_db";
    auto vfs = std::make_shared<FaultVfs>();
    Options opts;
    opts.sync_on_write = true;
    auto db = OpenDb(vfs, root, opts);

    ASSERT_TRUE(db->Put("k", "old").ok());
    ASSERT_TRUE(db->Put("j", "base").ok());

    vfs->InjectIoError(FaultVfs::OpType::kSync, 1);
    Status st = db->Put("k", "new_should_fail");
    ASSERT_EQ(st.code(), StatusCode::kIoError);
    ExpectValue(*db, "k", OptStr("old"));

    // Crash right after the failed Put: synced data preserved, failed value absent.
    FaultVfs::CrashConfig cfg;
    cfg.mode = FaultVfs::CrashMode::kTornWriteGarbledTail;
    cfg.seed = 99;
    vfs->SimulateCrash(cfg);
    db.reset();
    auto reopened = DB::Open(root, opts, vfs);
    ASSERT_TRUE(reopened.ok());
    db = std::unique_ptr<DB>(std::move(reopened.value()));
    ExpectValue(*db, "k", OptStr("old"));
    ExpectValue(*db, "j", OptStr("base"));

    // After recovery, writes work again.
    ASSERT_TRUE(db->Put("k", "new2").ok());
    ExpectValue(*db, "k", OptStr("new2"));
    db.reset();
    db = OpenDb(vfs, root, opts);
    ExpectValue(*db, "k", OptStr("new2"));
    ExpectValue(*db, "j", OptStr("base"));
}

TEST(IoErrorExplicitSyncFailurePreservesPreviousDurableData) {
    const std::string root = "explicit_sync_db";
    auto vfs = std::make_shared<FaultVfs>();
    Options opts;
    opts.sync_on_write = false;
    auto db = OpenDb(vfs, root, opts);
    ASSERT_TRUE(db->Put("k", "old").ok());
    ASSERT_TRUE(db->Sync().ok());
    ASSERT_TRUE(db->Put("k", "unsynced_new").ok());
    vfs->InjectIoError(FaultVfs::OpType::kSync, 1);
    ASSERT_EQ(db->Sync().code(), StatusCode::kIoError);
    // Another Sync succeeds and persists the buffered record.
    ASSERT_TRUE(db->Sync().ok());
    db.reset();
    db = OpenDb(vfs, root, opts);
    ExpectValue(*db, "k", OptStr("unsynced_new"));
}

int main() {
    return bitcask::test::RunAll();
}
