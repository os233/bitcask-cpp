#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "bitcask/db.hpp"
#include "codec.hpp"
#include "fault_vfs.hpp"
#include "segment.hpp"
#include "test_harness.hpp"
#include "test_tempdir.hpp"

using namespace bitcask;
using bitcask::test::FaultVfs;
using bitcask::test::TempDir;

namespace {

using EntryMap = std::unordered_map<std::string, std::string>;
using FileSnapshot = std::map<std::string, std::vector<uint8_t>>;

struct AbortCrash {};

FileSnapshot SnapshotFiles(FaultVfs& vfs, const std::string& root) {
    auto listing = vfs.ListDir(root);
    if (!listing.ok()) {
        throw bitcask::test::AssertionFailure("SnapshotFiles ListDir failed: " + listing.status().ToString());
    }
    FileSnapshot snap;
    for (const std::string& name : listing.value()) {
        std::vector<uint8_t> bytes;
        if (!vfs.GetFileContent(root + "/" + name, bytes)) {
            throw bitcask::test::AssertionFailure("SnapshotFiles missing content for " + name);
        }
        snap[name] = std::move(bytes);
    }
    return snap;
}

void SeedSnapshot(FaultVfs& vfs, const std::string& root, const FileSnapshot& snap) {
    ASSERT_TRUE(vfs.CreateDirIfMissing(root).ok());
    for (const auto& [name, bytes] : snap) {
        vfs.SeedFile(root + "/" + name, std::span<const uint8_t>(bytes));
    }
}

std::unique_ptr<DB> OpenDb(const std::shared_ptr<FaultVfs>& vfs, const std::string& root,
                           const Options& opts) {
    auto res = DB::Open(root, opts, vfs);
    if (!res.ok()) {
        throw bitcask::test::AssertionFailure("DB::Open failed: " + res.status().ToString());
    }
    return std::unique_ptr<DB>(std::move(res.value()));
}

void CheckModel(DB& db, const EntryMap& live, const std::vector<std::string>& all_keys) {
    const Stats stats = db.GetStats();
    const uint64_t expected_live = static_cast<uint64_t>(live.size());
    ASSERT_EQ(stats.live_keys, expected_live);
    for (const std::string& key : all_keys) {
        auto res = db.Get(key);
        ASSERT_TRUE(res.ok());
        auto it = live.find(key);
        if (it == live.end()) {
            ASSERT_TRUE(!res.value().has_value());
        } else {
            ASSERT_TRUE(res.value().has_value());
            ASSERT_TRUE(*res.value() == it->second);
        }
    }
}

void ReopenCheck(const std::shared_ptr<FaultVfs>& vfs, const std::string& root, const Options& opts,
                 const EntryMap& live, const std::vector<std::string>& all_keys) {
    auto res = DB::Open(root, opts, vfs);
    ASSERT_TRUE(res.ok());
    std::unique_ptr<DB> db(std::move(res.value()));
    CheckModel(*db, live, all_keys);
}

// ---------------------------------------------------------------------------
// Space reclamation under 100k overwrites
// ---------------------------------------------------------------------------

TEST(SpaceReclamation100kOverwrites) {
    auto vfs = std::make_shared<FaultVfs>();
    const std::string root = "space_db";
    Options opts;
    opts.max_segment_bytes = 64U * 1024U;
    std::mt19937_64 rng(0x5EED1234ULL);

    const int kKeyCount = 500;
    std::vector<std::string> keys;
    keys.reserve(kKeyCount);
    for (int i = 0; i < kKeyCount; ++i) {
        keys.push_back("key_" + std::to_string(i));
    }

    EntryMap model;
    std::vector<std::string> all_keys = keys;
    {
        auto db = OpenDb(vfs, root, opts);
        for (int i = 0; i < kKeyCount; ++i) {
            std::string val = "initial_" + std::to_string(i) + "_" + std::string(40, 'x');
            ASSERT_TRUE(db->Put(keys[static_cast<size_t>(i)], val).ok());
            model[keys[static_cast<size_t>(i)]] = val;
        }
        std::vector<uint8_t> valbuf(160);
        for (int op = 0; op < 100000; ++op) {
            const std::string& key = keys[static_cast<size_t>(rng() % static_cast<uint64_t>(kKeyCount))];
            if (rng() % 100 < 85) {
                const size_t len = 30 + static_cast<size_t>(rng() % 130);
                for (size_t i = 0; i < len; ++i) {
                    valbuf[i] = static_cast<uint8_t>((rng() & 0xFFu));
                }
                std::string val(reinterpret_cast<const char*>(valbuf.data()), len);
                ASSERT_TRUE(db->Put(key, val).ok());
                model[key] = val;
            } else {
                ASSERT_TRUE(db->Delete(key).ok());
                model.erase(key);
            }
        }
        ASSERT_TRUE(db->Sync().ok());

        const Stats before = db->GetStats();
        ASSERT_TRUE(before.segment_count > 20);
        ASSERT_TRUE(before.total_disk_bytes > 1024 * 1024);
        const uint64_t live_before = before.live_keys;
        const uint64_t expected_live = static_cast<uint64_t>(model.size());
        ASSERT_EQ(live_before, expected_live);

        ASSERT_TRUE(db->Compact().ok());
        const Stats after = db->GetStats();
        // Superseded payloads are reclaimed; the newest tombstones may remain.
        ASSERT_TRUE(after.total_disk_bytes * 4 < before.total_disk_bytes);
        ASSERT_TRUE(after.segment_count < before.segment_count);
        ASSERT_TRUE(after.segment_count <= 4);
        CheckModel(*db, model, all_keys);
        ASSERT_TRUE(db->Sync().ok());
    }

    // Reopen through hint-based recovery and verify again.
    auto res = DB::Open(root, opts, vfs);
    ASSERT_TRUE(res.ok());
    std::unique_ptr<DB> reopened(std::move(res.value()));
    CheckModel(*reopened, model, all_keys);
    const Stats after_reopen = reopened->GetStats();
    ASSERT_TRUE(after_reopen.total_disk_bytes < 1024 * 1024);
}

TEST(DefaultVfsMultiSegmentCompactReopen) {
    TempDir tmp("compact_default");
    auto vfs = DefaultVfs();
    const std::string root = tmp.Child("db");
    Options opts;
    opts.max_segment_bytes = 256;
    EntryMap model;
    std::vector<std::string> all_keys;
    {
        auto res = DB::Open(root, opts, vfs);
        ASSERT_TRUE(res.ok());
        std::unique_ptr<DB> db(std::move(res.value()));
        for (int i = 0; i < 40; ++i) {
            std::string key = "dk" + std::to_string(i % 12);
            std::string val = "real_vfs_value_" + std::to_string(i) + "_" + std::string(20, 'r');
            if (all_keys.end() == std::find(all_keys.begin(), all_keys.end(), key)) {
                all_keys.push_back(key);
            }
            if (i % 7 == 6) {
                ASSERT_TRUE(db->Delete(key).ok());
                model.erase(key);
            } else {
                ASSERT_TRUE(db->Put(key, val).ok());
                model[key] = val;
            }
        }
        ASSERT_TRUE(db->Sync().ok());
        const Stats before = db->GetStats();
        ASSERT_TRUE(before.segment_count > 2);
        ASSERT_TRUE(db->Compact().ok());
        CheckModel(*db, model, all_keys);
    }
    auto res = DB::Open(root, opts, vfs);
    ASSERT_TRUE(res.ok());
    std::unique_ptr<DB> db(std::move(res.value()));
    CheckModel(*db, model, all_keys);
    auto listing = vfs->ListDir(root);
    ASSERT_TRUE(listing.ok());
    bool saw_hint = false;
    for (const std::string& name : listing.value()) {
        ASSERT_TRUE(name.size() < 4 || name.substr(name.size() - 4) != ".tmp");
        if (name.size() >= 5 && name.substr(name.size() - 5) == ".hint") saw_hint = true;
    }
    ASSERT_TRUE(saw_hint);
}

// ---------------------------------------------------------------------------
// Hint recovery and corrupted hint/data fallback
// ---------------------------------------------------------------------------

struct SimpleHint {
    uint64_t ts = 0;
    uint64_t off = 0;
    uint32_t rec_size = 0;
    std::string key;
};

std::vector<SimpleHint> ParseHints(const std::vector<uint8_t>& bytes, const CodecLimits& limits) {
    std::vector<SimpleHint> out;
    std::span<const uint8_t> view(bytes);
    while (!view.empty()) {
        auto res = DecodeHintRecord(view, limits);
        ASSERT_TRUE(res.ok());
        SimpleHint h;
        h.ts = res.value().timestamp_ns;
        h.off = res.value().record_offset;
        h.rec_size = res.value().record_size;
        h.key = std::string(res.value().key);
        out.push_back(std::move(h));
        view = view.subspan(res.value().hint_record_size);
    }
    return out;
}

std::vector<uint8_t> BuildHints(const std::vector<SimpleHint>& entries, const CodecLimits& limits) {
    std::vector<uint8_t> out;
    for (const SimpleHint& e : entries) {
        HintRecordInput in;
        in.timestamp_ns = e.ts;
        in.record_offset = e.off;
        in.record_size = e.rec_size;
        in.key = e.key;
        ASSERT_TRUE(EncodeHintRecord(in, limits, out).ok());
    }
    return out;
}

TEST(HintRecoveryAndCorruptionFallback) {
    const std::string root = "hint_db";
    Options opts;
    EntryMap expected;
    std::vector<std::string> all_keys;
    std::vector<uint8_t> baseline_hint_bytes;
    std::string hint_rel;
    std::string data_rel;
    std::vector<uint8_t> baseline_data_bytes;

    // Fresh baseline snapshot from a rebuilt DB, kept for all variants.
    FileSnapshot base_snapshot;
    {
        auto vfs = std::make_shared<FaultVfs>();
        SeedSnapshot(*vfs, root, FileSnapshot{});
        auto db = OpenDb(vfs, root, opts);
        for (int i = 0; i < 10; ++i) {
            const std::string key = "hk" + std::to_string(i);
            const std::string val = "value_payload_" + std::to_string(i) + "_" + std::string(18, 'h');
            ASSERT_TRUE(db->Put(key, val).ok());
            all_keys.push_back(key);
            expected[key] = val;
        }
        ASSERT_TRUE(db->Sync().ok());
        ASSERT_TRUE(db->Delete("hk3").ok());
        expected.erase("hk3");
        ASSERT_TRUE(db->Delete("hk7").ok());
        expected.erase("hk7");
        ASSERT_TRUE(db->Put("hk1", "updated_hk1_value").ok());
        expected["hk1"] = "updated_hk1_value";
        ASSERT_TRUE(db->Sync().ok());
        ASSERT_TRUE(db->Compact().ok());
        db.reset();
        base_snapshot = SnapshotFiles(*vfs, root);
    }
    // Refresh hint/data references from base_snapshot (same layout).
    for (const auto& [name, bytes] : base_snapshot) {
        if (name.size() >= 5 && name.substr(name.size() - 5) == ".hint") {
            hint_rel = name;
            baseline_hint_bytes = bytes;
            data_rel = name.substr(0, name.size() - 5) + ".data";
            baseline_data_bytes = base_snapshot.at(data_rel);
        }
    }
    ASSERT_TRUE(!hint_rel.empty());
    const CodecLimits limits;
    const std::string hint_path = root + "/" + hint_rel;
    const std::string data_path = root + "/" + data_rel;

    auto check_open_ok = [&](const FileSnapshot& snap, bool reopen_twice) {
        auto vfs = std::make_shared<FaultVfs>();
        SeedSnapshot(*vfs, root, snap);
        auto db = OpenDb(vfs, root, opts);
        CheckModel(*db, expected, all_keys);
        if (reopen_twice) {
            db.reset();
            ReopenCheck(vfs, root, opts, expected, all_keys);
        }
    };

    // Baseline: valid hint restores correctly.
    check_open_ok(base_snapshot, true);

    // Parse entries to make precise hint mutations.
    const std::vector<SimpleHint> entries = ParseHints(baseline_hint_bytes, limits);
    ASSERT_TRUE(entries.size() >= 2);

    // 1. Truncate hint at an entry boundary, dropping the last entry.
    {
        FileSnapshot snap = base_snapshot;
        const size_t last_size = kHintHeaderSize + entries.back().key.size();
        ASSERT_TRUE(baseline_hint_bytes.size() > last_size);
        snap[hint_rel].resize(baseline_hint_bytes.size() - last_size);
        check_open_ok(snap, true);
    }
    // 2. Truncate hint in the middle of a header.
    {
        FileSnapshot snap = base_snapshot;
        snap[hint_rel].resize(baseline_hint_bytes.size() - 3);
        check_open_ok(snap, false);
    }
    // 3. Flip a bit in the hint (CRC/payload corruption).
    {
        auto vfs = std::make_shared<FaultVfs>();
        SeedSnapshot(*vfs, root, base_snapshot);
        ASSERT_TRUE(vfs->FlipBitRawFile(hint_path, 5, 0).ok());
        ReopenCheck(vfs, root, opts, expected, all_keys);
    }
    // 4. CRC-correct hint with wrong timestamp.
    {
        FileSnapshot snap = base_snapshot;
        std::vector<SimpleHint> mod = entries;
        mod[0].ts += 1;
        snap[hint_rel] = BuildHints(mod, limits);
        check_open_ok(snap, false);
    }
    // 5. CRC-correct hint with wrong key.
    {
        FileSnapshot snap = base_snapshot;
        std::vector<SimpleHint> mod = entries;
        mod[0].key = "wrong_key";
        snap[hint_rel] = BuildHints(mod, limits);
        check_open_ok(snap, false);
    }
    // 6. CRC-correct hint with offset pointing into the middle of data.
    {
        FileSnapshot snap = base_snapshot;
        std::vector<SimpleHint> mod = entries;
        mod[0].off += 1;
        snap[hint_rel] = BuildHints(mod, limits);
        check_open_ok(snap, false);
    }
    // 7. CRC-correct hint pointing at another valid record (wrong key/size for slot).
    {
        FileSnapshot snap = base_snapshot;
        std::vector<SimpleHint> mod = entries;
        mod[0].off = entries[1].off;
        snap[hint_rel] = BuildHints(mod, limits);
        check_open_ok(snap, false);
    }
    // 8. Valid hint but the immutable data payload is bit-flipped -> kCorruption.
    {
        auto vfs = std::make_shared<FaultVfs>();
        SeedSnapshot(*vfs, root, base_snapshot);
        std::vector<uint8_t> before_data;
        ASSERT_TRUE(vfs->GetFileContent(data_path, before_data));
        ASSERT_TRUE(before_data.size() > 30);
        ASSERT_TRUE(vfs->FlipBitRawFile(data_path, 26, 4).ok());
        std::vector<uint8_t> corrupted_data;
        ASSERT_TRUE(vfs->GetFileContent(data_path, corrupted_data));
        auto res = DB::Open(root, opts, vfs);
        ASSERT_TRUE(!res.ok());
        ASSERT_EQ(res.status().code(), StatusCode::kCorruption);
        std::vector<uint8_t> after_data;
        ASSERT_TRUE(vfs->GetFileContent(data_path, after_data));
        ASSERT_TRUE(after_data == corrupted_data); // Must not repair/truncate immutable segment.
    }
    // 9. Truncated immutable data with valid hint -> kCorruption, no truncation.
    {
        auto vfs = std::make_shared<FaultVfs>();
        SeedSnapshot(*vfs, root, base_snapshot);
        ASSERT_TRUE(vfs->TruncateRawFile(data_path, baseline_data_bytes.size() - 2).ok());
        std::vector<uint8_t> corrupted_data;
        ASSERT_TRUE(vfs->GetFileContent(data_path, corrupted_data));
        auto res = DB::Open(root, opts, vfs);
        ASSERT_TRUE(!res.ok());
        ASSERT_EQ(res.status().code(), StatusCode::kCorruption);
        std::vector<uint8_t> after_data;
        ASSERT_TRUE(vfs->GetFileContent(data_path, after_data));
        ASSERT_EQ(after_data.size(), corrupted_data.size());
    }
    // 10. Immutable data without hint with mid-record corruption -> kCorruption.
    {
        auto vfs = std::make_shared<FaultVfs>();
        SeedSnapshot(*vfs, root, base_snapshot);
        ASSERT_TRUE(vfs->RemoveFile(hint_path).ok());
        ASSERT_TRUE(vfs->SyncDir(root).ok());
        ASSERT_TRUE(vfs->FlipBitRawFile(data_path, 25, 1).ok());
        auto res = DB::Open(root, opts, vfs);
        ASSERT_TRUE(!res.ok());
        ASSERT_EQ(res.status().code(), StatusCode::kCorruption);
    }
}

// ---------------------------------------------------------------------------
// An advisory hint may be corrupt even when its CRC and file bounds agree.
// All fixture records fit in 32 bytes. Flag an oversized read without requiring
// an actual multi-gigabyte file/allocation to exercise the allocation boundary.
class SmallRecordVfs final : public Vfs {
    class Reader final : public ReadableFile {
    public:
        explicit Reader(std::unique_ptr<ReadableFile> file) : file_(std::move(file)) {}
        Status PRead(uint64_t off, std::span<uint8_t> out, size_t* got) const override {
            if (out.size() > 32) return Status::IoError("test: oversized read of a small record");
            return file_->PRead(off, out, got);
        }
        Result<uint64_t> Size() const override { return file_->Size(); }
    private:
        std::unique_ptr<ReadableFile> file_;
    };
public:
    FaultVfs files;
    Status CreateDirIfMissing(const std::string& p) override { return files.CreateDirIfMissing(p); }
    Result<std::vector<std::string>> ListDir(const std::string& p) override { return files.ListDir(p); }
    Result<std::unique_ptr<ReadableFile>> OpenReadable(const std::string& p) override {
        auto f = files.OpenReadable(p);
        if (!f.ok()) return f.status();
        return std::unique_ptr<ReadableFile>(std::make_unique<Reader>(std::move(f.value())));
    }
    Result<std::unique_ptr<WritableFile>> OpenAppend(const std::string& p) override { return files.OpenAppend(p); }
    Status RenameAtomic(const std::string& p, const std::string& q) override { return files.RenameAtomic(p, q); }
    Status RemoveFile(const std::string& p) override { return files.RemoveFile(p); }
    Status SyncDir(const std::string& p) override { return files.SyncDir(p); }
    Result<std::unique_ptr<FileLock>> LockFile(const std::string& p) override { return files.LockFile(p); }
};

TEST(HintSizeIsCheckedAgainstSourceHeaderBeforePayloadRead) {
    const std::string root = "hint_bounds";
    for (const uint32_t max_value : {16U, 4096U}) {
        Options opts;
        opts.max_key_bytes = 8;
        opts.max_value_bytes = max_value;
        const auto limits = CodecLimits::FromOptions(opts);
        auto vfs = std::make_shared<SmallRecordVfs>();
        std::vector<uint8_t> data;
        for (uint64_t ts = 1; ts <= 32; ++ts) {
            ASSERT_TRUE(EncodeDataRecord({"a", "x", ts, false}, limits, data).ok());
        }
        std::vector<uint8_t> hint;
        ASSERT_TRUE(EncodeHintRecord({1, 0, static_cast<uint32_t>(data.size()), "a"}, limits, hint).ok());
        vfs->files.SeedFile(root + "/" + DataFileName(1), data);
        vfs->files.SeedFile(root + "/" + HintFileName(1), hint);
        vfs->files.SeedFile(root + "/" + DataFileName(2), "");
        auto db = DB::Open(root, opts, vfs);
        ASSERT_TRUE(db.ok());
        auto got = db.value()->Get("a");
        ASSERT_TRUE(got.ok() && got.value() == std::optional<std::string>("x"));
        ASSERT_TRUE(!vfs->files.FileExists(root + "/" + HintFileName(1)));
    }
}

TEST(OpenRejectsAmbiguousSegmentNamesWithoutCleaningFiles) {
    const std::string root = "segment_names";
    for (const auto* name : {"1.data", "000000.data", "0000001.hint", "000000.hint"}) {
        auto vfs = std::make_shared<FaultVfs>();
        vfs->SeedFile(root + "/" + DataFileName(1), "");
        vfs->SeedFile(root + "/" + HintFileName(1), "");
        vfs->SeedFile(root + "/" + name, "");
        const std::string tmp = root + "/" + DataTmpFileName(2);
        vfs->SeedFile(tmp, "keep on ambiguous open");
        auto db = DB::Open(root, {}, vfs);
        ASSERT_TRUE(!db.ok());
        ASSERT_EQ(db.status().code(), StatusCode::kCorruption);
        ASSERT_TRUE(vfs->FileExists(root + "/" + name));
        ASSERT_TRUE(vfs->FileExists(tmp));
    }
    auto vfs = std::make_shared<FaultVfs>();
    const std::string foreign = root + "/1.data.tmp";
    vfs->SeedFile(foreign, "not an engine-generated temp name");
    auto db = OpenDb(vfs, root, {});
    ASSERT_TRUE(db->Put("a", "b").ok());
    ASSERT_TRUE(db->Compact().ok());
    ASSERT_TRUE(vfs->FileExists(foreign));
}

// ---------------------------------------------------------------------------
// Compaction fixture with old values, overwritten values and tombstones
// spreading over multiple segments
// ---------------------------------------------------------------------------

struct CompactionFixture {
    std::string root;
    Options opts;
    FileSnapshot files;
    EntryMap live;
    std::vector<std::string> all_keys;
};

CompactionFixture BuildCompactionFixture(const std::string& root) {
    CompactionFixture fx;
    fx.root = root;
    fx.opts.max_segment_bytes = 120;
    auto vfs = std::make_shared<FaultVfs>();
    auto db = OpenDb(vfs, root, fx.opts);
    std::unordered_set<std::string> seen;
    auto put = [&](const std::string& key, const std::string& val) {
        ASSERT_TRUE(db->Put(key, val).ok());
        fx.live[key] = val;
        if (seen.insert(key).second) fx.all_keys.push_back(key);
    };
    auto del = [&](const std::string& key) {
        ASSERT_TRUE(db->Delete(key).ok());
        fx.live.erase(key);
        if (seen.insert(key).second) fx.all_keys.push_back(key);
    };

    put("del_a", "DELETED_MARKER_A_OLD_111111");
    put("del_b", "DELETED_MARKER_B_OLD_222222");
    put("del_c", "DELETED_MARKER_C_OLD_333333");
    ASSERT_TRUE(db->Sync().ok());

    put("live_a", "old_live_a_marker_444444");
    put("del_re", "DEL_RE_MARKER_1_555555");
    put("live_b", "live_b_value_version1_666666");
    ASSERT_TRUE(db->Sync().ok());

    put("del_a", "DELETED_MARKER_A_NEW_777777");
    del("del_a");
    del("del_b");
    put("del_re", "DEL_RE_MARKER_2_888888");
    del("del_re");
    ASSERT_TRUE(db->Sync().ok());

    put("live_a", "new_live_a_value_999999");
    put("live_b", "live_b_value_version2_aaaaaa");
    put("live_c", "live_c_value_bbbbbb");
    put("live_d", "live_d_value_cccccc");
    for (int i = 0; i < 12; ++i) {
        put("fill_" + std::to_string(i), "filler_value_padding_" + std::to_string(i) + "_dddddd");
    }
    ASSERT_TRUE(db->Sync().ok());
    del("del_c");
    put("del_c2", "DEL_C2_MARKER_eeeeee");
    del("del_c2");
    for (int i = 12; i < 24; ++i) {
        put("fill_" + std::to_string(i), "filler_value_padding_" + std::to_string(i) + "_ffffff");
    }
    ASSERT_TRUE(db->Sync().ok());
    const Stats st = db->GetStats();
    ASSERT_TRUE(st.segment_count >= 5);
    db.reset();
    fx.files = SnapshotFiles(*vfs, root);
    return fx;
}

std::string ConcatDataFiles(const FileSnapshot& snap) {
    std::string out;
    for (const auto& [name, bytes] : snap) {
        if (name.size() >= 5 && name.substr(name.size() - 5) == ".data") {
            out.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        }
    }
    return out;
}

TEST(CompactionReclaimsOldValuesAndNeverResurrectsTombstones) {
    const CompactionFixture fx = BuildCompactionFixture("tomb_db");
    auto vfs = std::make_shared<FaultVfs>();
    SeedSnapshot(*vfs, fx.root, fx.files);
    auto db = OpenDb(vfs, fx.root, fx.opts);
    CheckModel(*db, fx.live, fx.all_keys);
    ASSERT_TRUE(db->Compact().ok());
    CheckModel(*db, fx.live, fx.all_keys);
    ASSERT_TRUE(db->Sync().ok());
    db.reset();

    // Deleted and overwritten old values must be gone from the remaining data.
    FileSnapshot after = SnapshotFiles(*vfs, fx.root);
    const std::string data_blob = ConcatDataFiles(after);
    ASSERT_TRUE(data_blob.find("DELETED_MARKER_A_OLD") == std::string::npos);
    ASSERT_TRUE(data_blob.find("DELETED_MARKER_A_NEW") == std::string::npos);
    ASSERT_TRUE(data_blob.find("DELETED_MARKER_B_OLD") == std::string::npos);
    ASSERT_TRUE(data_blob.find("DELETED_MARKER_C_OLD") == std::string::npos);
    ASSERT_TRUE(data_blob.find("DEL_RE_MARKER_1") == std::string::npos);
    ASSERT_TRUE(data_blob.find("DEL_RE_MARKER_2") == std::string::npos);
    ASSERT_TRUE(data_blob.find("DEL_C2_MARKER") == std::string::npos);
    ASSERT_TRUE(data_blob.find("old_live_a_marker") == std::string::npos);

    // Crash after a completed compaction, then reopen twice: no resurrection, idempotent.
    {
        auto crash_vfs = std::make_shared<FaultVfs>();
        SeedSnapshot(*crash_vfs, fx.root, after);
        auto crash_db = OpenDb(crash_vfs, fx.root, fx.opts);
        CheckModel(*crash_db, fx.live, fx.all_keys);
        FaultVfs::CrashConfig cfg;
        cfg.mode = FaultVfs::CrashMode::kDropUnsynced;
        cfg.seed = 424242;
        crash_vfs->SimulateCrash(cfg);
        crash_db.reset();
        ReopenCheck(crash_vfs, fx.root, fx.opts, fx.live, fx.all_keys);
        ReopenCheck(crash_vfs, fx.root, fx.opts, fx.live, fx.all_keys);
    }

    // Reopen twice: no tombstone resurrection, idempotent.
    ReopenCheck(vfs, fx.root, fx.opts, fx.live, fx.all_keys);
    ReopenCheck(vfs, fx.root, fx.opts, fx.live, fx.all_keys);
}

TEST(CompactionFailureInjectionAtEveryOperation) {
    const CompactionFixture fx = BuildCompactionFixture("fail_db");
    const std::array<FaultVfs::OpType, 6> ops = {
        FaultVfs::OpType::kOpenAppend, FaultVfs::OpType::kAppend,     FaultVfs::OpType::kSync,
        FaultVfs::OpType::kRenameAtomic, FaultVfs::OpType::kSyncDir,  FaultVfs::OpType::kRemoveFile,
    };

    // Dry run on a fresh copy to measure compaction operation counts.
    std::array<size_t, 6> delta{};
    {
        auto vfs = std::make_shared<FaultVfs>();
        SeedSnapshot(*vfs, fx.root, fx.files);
        auto db = OpenDb(vfs, fx.root, fx.opts);
        std::array<size_t, 6> before{};
        for (size_t i = 0; i < ops.size(); ++i) before[i] = vfs->CallCount(ops[i]);
        ASSERT_TRUE(db->Compact().ok());
        for (size_t i = 0; i < ops.size(); ++i) {
            delta[i] = vfs->CallCount(ops[i]) - before[i];
            ASSERT_TRUE(delta[i] > 0);
        }
        CheckModel(*db, fx.live, fx.all_keys);
    }

    for (size_t oi = 0; oi < ops.size(); ++oi) {
        for (size_t k = 1; k <= delta[oi]; ++k) {
            auto vfs = std::make_shared<FaultVfs>();
            SeedSnapshot(*vfs, fx.root, fx.files);
            auto db = OpenDb(vfs, fx.root, fx.opts);
            vfs->InjectIoError(ops[oi], k);
            Status st = db->Compact();
            ASSERT_TRUE(!st.ok());
            ASSERT_EQ(st.code(), StatusCode::kIoError);
            CheckModel(*db, fx.live, fx.all_keys);

            FaultVfs::CrashConfig cfg;
            cfg.mode = static_cast<FaultVfs::CrashMode>((k + oi) % 3);
            cfg.seed = static_cast<uint64_t>(oi) * 1009ULL + k * 131ULL + 7ULL;
            cfg.model_dir_durability = true;
            vfs->SimulateCrash(cfg);
            db.reset();
            ReopenCheck(vfs, fx.root, fx.opts, fx.live, fx.all_keys);
            ReopenCheck(vfs, fx.root, fx.opts, fx.live, fx.all_keys);
        }
    }
}

TEST(CompactionCrashBeforeEveryRenameSyncDirRemove) {
    const CompactionFixture fx = BuildCompactionFixture("gate_db");
    const std::array<FaultVfs::OpType, 3> ops = {
        FaultVfs::OpType::kRenameAtomic,
        FaultVfs::OpType::kSyncDir,
        FaultVfs::OpType::kRemoveFile,
    };

    std::array<size_t, 3> delta{};
    {
        auto vfs = std::make_shared<FaultVfs>();
        SeedSnapshot(*vfs, fx.root, fx.files);
        auto db = OpenDb(vfs, fx.root, fx.opts);
        std::array<size_t, 3> before{};
        for (size_t i = 0; i < ops.size(); ++i) before[i] = vfs->CallCount(ops[i]);
        ASSERT_TRUE(db->Compact().ok());
        for (size_t i = 0; i < ops.size(); ++i) {
            delta[i] = vfs->CallCount(ops[i]) - before[i];
            ASSERT_TRUE(delta[i] > 0);
        }
    }

    for (size_t oi = 0; oi < ops.size(); ++oi) {
        for (size_t k = 1; k <= delta[oi]; ++k) {
            auto vfs = std::make_shared<FaultVfs>();
            SeedSnapshot(*vfs, fx.root, fx.files);
            auto db = OpenDb(vfs, fx.root, fx.opts);
            bool triggered = false;
            FaultVfs::CrashConfig cfg;
            cfg.mode = static_cast<FaultVfs::CrashMode>((k + oi) % 3);
            cfg.seed = static_cast<uint64_t>(oi) * 7919ULL + k * 97ULL + 3ULL;
            cfg.model_dir_durability = true;
            vfs->SetGate(ops[oi], k, [&]() {
                vfs->SimulateCrash(cfg);
                triggered = true;
                throw AbortCrash{};
            });
            bool caught = false;
            try {
                Status st = db->Compact();
                (void)st;
            } catch (const AbortCrash&) {
                caught = true;
            }
            vfs->ClearGate();
            ASSERT_TRUE(triggered);
            ASSERT_TRUE(caught);
            // In-memory state must still be coherent immediately after the abort.
            CheckModel(*db, fx.live, fx.all_keys);
            db.reset();
            // Crash boundary was simulated inside the gate; reopen twice idempotently.
            ReopenCheck(vfs, fx.root, fx.opts, fx.live, fx.all_keys);
            ReopenCheck(vfs, fx.root, fx.opts, fx.live, fx.all_keys);
        }
    }
}

// ---------------------------------------------------------------------------
// Deterministic barrier: writer Put/Delete/Sync after snapshot while Compact
// is paused inside temp segment build.
// ---------------------------------------------------------------------------

void RunBarrierCase(const std::string& root, bool crash, FaultVfs::CrashMode mode, uint64_t seed) {
    auto vfs = std::make_shared<FaultVfs>();
    Options opts;
    auto db = OpenDb(vfs, root, opts);
    ASSERT_TRUE(db->Put("A", "old_A").ok());
    ASSERT_TRUE(db->Put("B", "old_B").ok());
    ASSERT_TRUE(db->Put("C", "old_C").ok());
    ASSERT_TRUE(db->Sync().ok());

    std::mutex m;
    std::condition_variable cv;
    bool entered = false;
    bool release = false;

    vfs->SetGate(FaultVfs::OpType::kAppend, 1, [&]() {
        {
            std::unique_lock<std::mutex> lk(m);
            entered = true;
            cv.notify_all();
            cv.wait(lk, [&]() { return release; });
        }
        if (crash) {
            FaultVfs::CrashConfig cfg;
            cfg.mode = mode;
            cfg.seed = seed;
            cfg.model_dir_durability = true;
            vfs->SimulateCrash(cfg);
            throw AbortCrash{};
        }
    });

    Status compact_status;
    bool compact_threw = false;
    bool compact_exception = false;
    std::thread comp([&]() {
        try {
            compact_status = db->Compact();
        } catch (const AbortCrash&) {
            compact_threw = true;
        } catch (...) {
            compact_exception = true;
        }
    });

    {
        std::unique_lock<std::mutex> lk(m);
        cv.wait(lk, [&]() { return entered; });
    }

    // Writer operations while the compaction is paused after taking its snapshot.
    ASSERT_TRUE(db->Put("A", "new_A_value").ok());
    ASSERT_TRUE(db->Delete("B").ok());
    ASSERT_TRUE(db->Sync().ok());
    auto ga = db->Get("A");
    ASSERT_TRUE(ga.ok() && ga.value().has_value());
    ASSERT_TRUE(*ga.value() == "new_A_value");
    auto gb = db->Get("B");
    ASSERT_TRUE(gb.ok() && !gb.value().has_value());
    auto gc = db->Get("C");
    ASSERT_TRUE(gc.ok() && gc.value().has_value());
    ASSERT_TRUE(*gc.value() == "old_C");

    // Second Compact must not publish in parallel; it must report kBusy.
    Status second = db->Compact();
    ASSERT_EQ(second.code(), StatusCode::kBusy);

    {
        std::unique_lock<std::mutex> lk(m);
        release = true;
        cv.notify_all();
    }
    comp.join();
    vfs->ClearGate();

    ASSERT_TRUE(!compact_exception);
    if (crash) {
        ASSERT_TRUE(compact_threw);
    } else {
        ASSERT_TRUE(!compact_threw);
        ASSERT_TRUE(compact_status.ok());
    }

    // Immediate in-process view must keep the concurrent new value and deletion.
    auto ia = db->Get("A");
    ASSERT_TRUE(ia.ok() && ia.value().has_value());
    ASSERT_TRUE(*ia.value() == "new_A_value");
    auto ib = db->Get("B");
    ASSERT_TRUE(ib.ok() && !ib.value().has_value());
    auto ic = db->Get("C");
    ASSERT_TRUE(ic.ok() && ic.value().has_value());
    ASSERT_TRUE(*ic.value() == "old_C");

    db.reset();
    EntryMap expected;
    expected["A"] = "new_A_value";
    expected["C"] = "old_C";
    const std::vector<std::string> keys = {"A", "B", "C"};
    ReopenCheck(vfs, root, opts, expected, keys);
    ReopenCheck(vfs, root, opts, expected, keys);
}

TEST(CompactSnapshotBarrierImmediateReopenCrash) {
    RunBarrierCase("barrier_ok", false, FaultVfs::CrashMode::kDropUnsynced, 1);
    RunBarrierCase("barrier_crash_drop", true, FaultVfs::CrashMode::kDropUnsynced, 11);
    RunBarrierCase("barrier_crash_prefix", true, FaultVfs::CrashMode::kTornWritePrefix, 12);
    RunBarrierCase("barrier_crash_garbled", true, FaultVfs::CrashMode::kTornWriteGarbledTail, 13);
}

// A snapshot is copied after its lock is released: file-id order need not be
// version order. Manufacture that state through public writes, not a disk fixture.
void MakeInvertedVersionOrder(DB& db, FaultVfs& vfs) {
    ASSERT_TRUE(db.Put("deleted", "stale-payload-1").ok());
    ASSERT_TRUE(db.Put("updated", "stale-payload-2").ok());
    ASSERT_TRUE(db.Sync().ok());
    bool ran = false;
    vfs.SetGate(FaultVfs::OpType::kAppend, 1, [&] {
        ASSERT_TRUE(db.Delete("deleted").ok());
        ASSERT_TRUE(db.Put("updated", "new").ok());
        ASSERT_TRUE(db.Sync().ok());
        ran = true;
    });
    ASSERT_TRUE(db.Compact().ok());
    ASSERT_TRUE(ran);
    ASSERT_TRUE(db.Put("sentinel", "outside snapshot").ok());
    ASSERT_TRUE(db.Sync().ok());
}

void CheckSecondCompactCrash(bool restart_before_second) {
    const std::string root = "second_compact";
    const auto setup = [&](const std::shared_ptr<FaultVfs>& vfs) {
        auto db = OpenDb(vfs, root, {});
        MakeInvertedVersionOrder(*db, *vfs);
        if (restart_before_second) {
            db.reset();
            db = OpenDb(vfs, root, {});
        }
        return db;
    };
    const std::array ops{FaultVfs::OpType::kRemoveFile, FaultVfs::OpType::kSyncDir};
    for (const auto op : ops) {
        size_t calls = 0;
        {
            auto vfs = std::make_shared<FaultVfs>();
            auto db = setup(vfs);
            const size_t before = vfs->CallCount(op);
            ASSERT_TRUE(db->Compact().ok());
            calls = vfs->CallCount(op) - before;
            ASSERT_TRUE(calls > 0);
        }
        for (size_t n = 1; n <= calls; ++n) {
            auto vfs = std::make_shared<FaultVfs>();
            auto db = setup(vfs);
            vfs->SetGate(op, n, [&] {
                vfs->SimulateCrash({});
                throw AbortCrash{};
            });
            bool crashed = false;
            try { (void)db->Compact(); } catch (const AbortCrash&) { crashed = true; }
            ASSERT_TRUE(crashed);
            db.reset();
            for (int reopen = 0; reopen < 2; ++reopen) {
                auto recovered = OpenDb(vfs, root, {});
                auto deleted = recovered->Get("deleted");
                ASSERT_TRUE(deleted.ok() && !deleted.value().has_value());
                CheckModel(*recovered, {{"updated", "new"}, {"sentinel", "outside snapshot"}},
                           {"deleted", "updated", "sentinel"});
            }
        }
    }
}

TEST(SecondCompactCrashPreservesSyncedDeleteAndConcurrentPut) {
    CheckSecondCompactCrash(false);
    CheckSecondCompactCrash(true);
}

TEST(FailedCleanupIsRetriedWithoutReopen) {
    const std::string root = "retry_compact";
    const auto op = FaultVfs::OpType::kRemoveFile;
    size_t removals = 0;
    {
        auto vfs = std::make_shared<FaultVfs>();
        auto db = OpenDb(vfs, root, {});
        MakeInvertedVersionOrder(*db, *vfs);
        const size_t before = vfs->CallCount(op);
        ASSERT_TRUE(db->Compact().ok());
        removals = vfs->CallCount(op) - before;
        ASSERT_TRUE(removals > 0);
    }
    for (size_t n = 1; n <= removals; ++n) {
        auto vfs = std::make_shared<FaultVfs>();
        auto db = OpenDb(vfs, root, {});
        MakeInvertedVersionOrder(*db, *vfs);
        vfs->InjectIoError(op, n);
        ASSERT_EQ(db->Compact().code(), StatusCode::kIoError);
        uint64_t bytes = 0, segments = 0;
        for (const auto& [name, content] : SnapshotFiles(*vfs, root)) {
            const auto kind = ParseFileName(name).kind;
            if (kind == FileKind::kData) ++segments;
            if (kind == FileKind::kData || kind == FileKind::kHint) bytes += content.size();
        }
        const auto stats = db->GetStats();
        ASSERT_EQ(stats.total_disk_bytes, bytes);
        ASSERT_EQ(stats.segment_count, segments);
        ASSERT_TRUE(db->Put("after-error", "saved").ok());
        ASSERT_TRUE(db->Sync().ok());
        ASSERT_TRUE(db->Compact().ok());
        ASSERT_TRUE(ConcatDataFiles(SnapshotFiles(*vfs, root)).find("stale-payload-1") == std::string::npos);
        db.reset();
        vfs->SimulateCrash({});
        ReopenCheck(vfs, root, {}, {{"updated", "new"}, {"sentinel", "outside snapshot"}, {"after-error", "saved"}},
                    {"deleted", "updated", "sentinel", "after-error"});
    }
}

// ---------------------------------------------------------------------------
// Concurrent readers + writer + periodic Compact
// ---------------------------------------------------------------------------

TEST(ConcurrentReadWriteCompactStress) {
    auto vfs = std::make_shared<FaultVfs>();
    const std::string root = "stress_db";
    Options opts;
    opts.max_segment_bytes = 2048;
    auto db = OpenDb(vfs, root, opts);

    const int kKeys = 32;
    std::vector<std::string> keys;
    for (int i = 0; i < kKeys; ++i) keys.push_back("sk" + std::to_string(i));
    for (const std::string& k : keys) {
        ASSERT_TRUE(db->Put(k, "v:" + k + ":" + std::to_string(0)).ok());
    }
    ASSERT_TRUE(db->Sync().ok());

    std::atomic<bool> writer_done{false};
    std::atomic<bool> failure{false};
    EntryMap final_model;

    auto make_value = [](const std::string& key, uint64_t seq) {
        return "v:" + key + ":" + std::to_string(seq);
    };
    auto value_ok = [](const std::string& key, const std::string& val) {
        const std::string prefix = "v:" + key + ":";
        if (val.compare(0, prefix.size(), prefix) != 0) return false;
        if (val.size() == prefix.size()) return false;
        for (size_t i = prefix.size(); i < val.size(); ++i) {
            if (val[i] < '0' || val[i] > '9') return false;
        }
        return true;
    };

    std::thread writer([&]() {
        std::mt19937_64 rng(0xABCDEF12345ULL);
        EntryMap model;
        for (const std::string& k : keys) model[k] = make_value(k, 0);
        for (int i = 0; i < 1200; ++i) {
            const std::string& key = keys[static_cast<size_t>(rng() % static_cast<uint64_t>(kKeys))];
            const uint64_t seq = static_cast<uint64_t>(i) + 1;
            const uint64_t action = rng() % 100;
            if (action < 70) {
                const std::string val = make_value(key, seq);
                if (!db->Put(key, val).ok()) {
                    failure.store(true);
                    break;
                }
                model[key] = val;
            } else if (action < 90) {
                if (!db->Delete(key).ok()) {
                    failure.store(true);
                    break;
                }
                model.erase(key);
            } else {
                if (!db->Sync().ok()) {
                    failure.store(true);
                    break;
                }
            }
            if (i % 50 == 49) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!db->Sync().ok()) failure.store(true);
        final_model = std::move(model);
        writer_done.store(true);
    });

    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&, t]() {
            std::mt19937_64 rng(uint64_t{0x1234} + static_cast<uint64_t>(t) * uint64_t{7919});
            while (!writer_done.load()) {
                const std::string& key = keys[static_cast<size_t>(rng() % static_cast<uint64_t>(kKeys))];
                auto res = db->Get(key);
                if (!res.ok()) {
                    failure.store(true);
                    return;
                }
                if (res.value().has_value() && !value_ok(key, *res.value())) {
                    failure.store(true);
                    return;
                }
            }
        });
    }

    int compactions = 0;
    while (!writer_done.load()) {
        Status st = db->Compact();
        if (!st.ok()) {
            failure.store(true);
            break;
        }
        ++compactions;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    writer.join();
    for (auto& th : readers) th.join();
    ASSERT_TRUE(!failure.load());
    ASSERT_TRUE(compactions > 0);

    // Final state must match writer model, survive reopen, and compact cleanly.
    CheckModel(*db, final_model, keys);
    ASSERT_TRUE(db->Sync().ok());
    db.reset();
    auto res = DB::Open(root, opts, vfs);
    ASSERT_TRUE(res.ok());
    std::unique_ptr<DB> reopened(std::move(res.value()));
    CheckModel(*reopened, final_model, keys);
    ASSERT_TRUE(reopened->Compact().ok());
    CheckModel(*reopened, final_model, keys);
}

} // namespace

int main() {
    return bitcask::test::RunAll();
}
