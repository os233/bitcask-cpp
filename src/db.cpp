#include "bitcask/db.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "codec.hpp"
#include "segment.hpp"

namespace bitcask {
namespace {

struct KeyDirEntry {
    uint32_t file_id = 0;
    uint64_t record_offset = 0;
    uint32_t record_size = 0;
    uint64_t timestamp_ns = 0;
    bool tombstone = false;
};

struct PendingVersion {
    bool tombstone = false;
    uint64_t timestamp_ns = 0;
    uint32_t file_id = 0;
    uint64_t record_offset = 0;
    uint32_t record_size = 0;
};

struct ValidatedHintRecord {
    std::string key;
    uint64_t timestamp_ns = 0;
    uint64_t record_offset = 0;
    uint32_t record_size = 0;
    bool tombstone = false;
};

struct SnapshotEntry {
    std::string key;
    KeyDirEntry entry;
};

struct SnapshotSegment {
    uint32_t file_id = 0;
    uint64_t data_size = 0;
    uint64_t hint_size = 0;
    std::shared_ptr<ReadableFile> reader;
};

struct OutRecord {
    std::string key;
    uint32_t old_file_id = 0;
    uint64_t old_offset = 0;
    uint64_t new_offset = 0;
    uint32_t new_record_size = 0;
    uint64_t timestamp_ns = 0;
};

struct CompletedTemp {
    uint32_t temp_id = 0;
    std::string data_tmp;
    std::string hint_tmp;
    uint64_t data_size = 0;
    uint64_t hint_size = 0;
    std::vector<OutRecord> records;
    std::shared_ptr<ReadableFile> reader;
};

std::string JoinPath(const std::string& dir, const std::string& name) {
    if (dir.empty()) return name;
    const char last = dir.back();
    if (last == '/' || last == '\\') return dir + name;
    return dir + "/" + name;
}

bool IsOwnedTemp(const std::string& name, const ParsedFileName& parsed) {
    return parsed.file_id != 0 &&
           ((parsed.kind == FileKind::kDataTmp && name == DataTmpFileName(parsed.file_id)) ||
            (parsed.kind == FileKind::kHintTmp && name == HintTmpFileName(parsed.file_id)));
}

uint64_t NowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

// Validates a .hint file against its source .data file. The hint must describe
// every byte of the data segment contiguously from offset 0 to EOF, and every
// referenced record must decode with a valid CRC and matching key/timestamp/size.
Status ValidateHintSegment(const ReadableFile& data, uint64_t data_size, const ReadableFile& hint,
                           uint64_t hint_size, const CodecLimits& limits, uint32_t file_id,
                           std::vector<ValidatedHintRecord>& out) {
    (void)file_id;
    out.clear();
    std::vector<HintEntry> entries;
    Status hs = ReadHintEntries(hint, hint_size, limits, entries);
    if (!hs.ok()) {
        if (hs.code() == StatusCode::kIoError) return hs;
        return Status::Corruption("invalid hint file");
    }
    uint64_t expected = 0;
    out.reserve(entries.size());
    std::vector<uint8_t> buf;
    for (const HintEntry& entry : entries) {
        if (entry.record_offset != expected) {
            return Status::Corruption("hint offset coverage gap");
        }
        if (expected > data_size || static_cast<uint64_t>(entry.record_size) > data_size - expected) {
            return Status::Corruption("hint entry extends beyond data file");
        }
        if (entry.record_size > uint64_t{kDataHeaderSize} + entry.key.size() + limits.max_value_bytes) {
            return Status::Corruption("hint record size exceeds configured value limit");
        }
        // Hints are advisory. Validate the fixed data header (including the
        // caller's key/value limits) before allocating from any claimed size.
        std::array<uint8_t, kDataHeaderSize> header{};
        size_t got = 0;
        Status ps = PReadExact(data, entry.record_offset, header, &got);
        if (!ps.ok()) return ps;
        if (got != header.size()) return Status::Corruption("short record header validating hint");
        const auto hdr = DecodeDataHeader(header, limits);
        if (!hdr.ok() || hdr.value().total_size != entry.record_size ||
            hdr.value().timestamp_ns != entry.timestamp_ns || hdr.value().key_size != entry.key.size()) {
            return Status::Corruption("hint metadata mismatch with data header");
        }
        buf.resize(entry.record_size);
        std::copy(header.begin(), header.end(), buf.begin());
        auto payload = std::span<uint8_t>(buf).subspan(header.size());
        ps = PReadExact(data, entry.record_offset + header.size(), payload, &got);
        if (!ps.ok()) return ps;
        if (got != payload.size()) {
            return Status::Corruption("short read validating hint record");
        }
        auto decoded = DecodeDataRecord(buf, limits);
        if (!decoded.ok()) {
            return Status::Corruption("hint points to corrupt data record");
        }
        const DecodedDataRecord& rec = decoded.value();
        if (rec.record_size != entry.record_size || rec.timestamp_ns != entry.timestamp_ns ||
            rec.key != std::string_view(entry.key)) {
            return Status::Corruption("hint metadata mismatch with data record");
        }
        ValidatedHintRecord vr;
        vr.key = entry.key;
        vr.timestamp_ns = rec.timestamp_ns;
        vr.record_offset = entry.record_offset;
        vr.record_size = entry.record_size;
        vr.tombstone = rec.is_tombstone;
        out.push_back(std::move(vr));
        expected += entry.record_size;
    }
    if (expected != data_size) {
        return Status::Corruption("hint does not cover complete data file");
    }
    return Status::Ok();
}

} // namespace

struct DB::Impl {
    struct ImmutableSegment {
        uint32_t file_id = 0;
        uint64_t data_size = 0;
        uint64_t hint_size = 0;
        std::shared_ptr<ReadableFile> reader;
        bool data_linked = true;  // Physical entry, independent of whether cleanup was synced.
    };

    Impl(Options opts, std::shared_ptr<Vfs> vfs, std::string dir)
        : opts_(opts), vfs_(std::move(vfs)), dir_(std::move(dir)) {}

    ~Impl() {
        if (active_writer_) {
            (void)active_writer_->Close();
            active_writer_.reset();
        }
        active_reader_.reset();
        immutables_.clear();
        lock_.reset();
    }

    Status Init() {
        if (opts_.max_key_bytes == 0) {
            return Status::InvalidArgument("max_key_bytes must be positive");
        }
        if (opts_.create_if_missing) {
            Status st = vfs_->CreateDirIfMissing(dir_);
            if (!st.ok()) return st;
        } else {
            auto listing = vfs_->ListDir(dir_);
            if (!listing.ok()) {
                return Status::NotFound("database directory does not exist: " + dir_);
            }
        }

        auto lock_res = vfs_->LockFile(JoinPath(dir_, "LOCK"));
        if (!lock_res.ok()) return lock_res.status();
        lock_ = std::move(lock_res.value());

        auto listing = vfs_->ListDir(dir_);
        if (!listing.ok()) return listing.status();

        std::map<uint32_t, std::string> data_files;
        std::map<uint32_t, std::string> hint_files;
        std::vector<std::string> tmp_files;
        for (const std::string& name : listing.value()) {
            const ParsedFileName parsed = ParseFileName(name);
            if (parsed.kind == FileKind::kData) {
                if (parsed.file_id == 0 || name != DataFileName(parsed.file_id)) {
                    return Status::Corruption("noncanonical data segment name: " + name);
                }
                if (!data_files.emplace(parsed.file_id, name).second) {
                    return Status::Corruption("duplicate data segment id");
                }
            } else if (parsed.kind == FileKind::kHint) {
                if (parsed.file_id == 0 || name != HintFileName(parsed.file_id)) {
                    return Status::Corruption("noncanonical hint segment name: " + name);
                }
                if (!hint_files.emplace(parsed.file_id, name).second) {
                    return Status::Corruption("duplicate hint segment id");
                }
            } else if (IsOwnedTemp(name, parsed)) {
                tmp_files.push_back(name);
            }
        }

        // Remove leftover temp files and orphan hints from interrupted compactions.
        bool dir_dirty = false;
        for (const std::string& name : tmp_files) {
            Status st = vfs_->RemoveFile(JoinPath(dir_, name));
            if (st.ok()) dir_dirty = true;
        }
        for (auto it = hint_files.begin(); it != hint_files.end();) {
            if (data_files.find(it->first) == data_files.end()) {
                Status st = vfs_->RemoveFile(JoinPath(dir_, it->second));
                if (st.ok()) dir_dirty = true;
                it = hint_files.erase(it);
            } else {
                ++it;
            }
        }
        if (dir_dirty) {
            Status st = vfs_->SyncDir(dir_);
            if (!st.ok()) return st;
        }

        if (data_files.empty()) {
            if (!opts_.create_if_missing) {
                return Status::NotFound("no data segments in database directory");
            }
            active_file_id_ = 1;
            next_file_id_ = 2;
            const std::string path = JoinPath(dir_, DataFileName(active_file_id_));
            auto writer = vfs_->OpenAppend(path);
            if (!writer.ok()) return writer.status();
            auto reader = vfs_->OpenReadable(path);
            if (!reader.ok()) {
                (void)writer.value()->Close();
                return reader.status();
            }
            active_writer_ = std::move(writer.value());
            active_reader_ = std::shared_ptr<ReadableFile>(std::move(reader.value()));
            Status sync_st = vfs_->SyncDir(dir_);
            if (!sync_st.ok()) return sync_st;
            active_size_ = 0;
            last_ts_ = 0;
            return Status::Ok();
        }

        active_file_id_ = data_files.rbegin()->first;
        if (active_file_id_ == std::numeric_limits<uint32_t>::max()) {
            return Status::InvalidArgument("file id space exhausted");
        }
        next_file_id_ = active_file_id_ + 1;

        // A hint for the active segment is stale (the active segment is always
        // scanned from its .data file and future writes append to it).
        auto active_hint_it = hint_files.find(active_file_id_);
        if (active_hint_it != hint_files.end()) {
            Status st = vfs_->RemoveFile(JoinPath(dir_, active_hint_it->second));
            if (!st.ok()) return st;
            st = vfs_->SyncDir(dir_);
            if (!st.ok()) return st;
            hint_files.erase(active_hint_it);
        }

        const std::string active_path = JoinPath(dir_, data_files.at(active_file_id_));
        auto reader_res = vfs_->OpenReadable(active_path);
        if (!reader_res.ok()) return reader_res.status();
        active_reader_ = std::shared_ptr<ReadableFile>(std::move(reader_res.value()));
        auto writer_res = vfs_->OpenAppend(active_path);
        if (!writer_res.ok()) return writer_res.status();
        active_writer_ = std::move(writer_res.value());

        const CodecLimits limits = CodecLimits::FromOptions(opts_);
        std::unordered_map<std::string, PendingVersion> pending;
        last_ts_ = 0;

        auto apply_record = [&](std::string_view key, uint64_t ts, uint32_t fid, uint64_t off,
                                uint32_t rsize, bool tombstone) {
            if (ts > last_ts_) last_ts_ = ts;
            std::string key_str(key);
            auto it = pending.find(key_str);
            if (it == pending.end()) {
                PendingVersion pv;
                pv.tombstone = tombstone;
                pv.timestamp_ns = ts;
                pv.file_id = fid;
                pv.record_offset = off;
                pv.record_size = rsize;
                pending.emplace(std::move(key_str), pv);
                return;
            }
            PendingVersion& cur = it->second;
            bool take = false;
            if (ts > cur.timestamp_ns) {
                take = true;
            } else if (ts == cur.timestamp_ns) {
                if (fid > cur.file_id) {
                    take = true;
                } else if (fid == cur.file_id && off >= cur.record_offset) {
                    take = true;
                }
            }
            if (take) {
                cur.tombstone = tombstone;
                cur.timestamp_ns = ts;
                cur.file_id = fid;
                cur.record_offset = off;
                cur.record_size = rsize;
            }
        };

        // ---- Recover active segment (incomplete trailing record allowed) ----
        auto active_size_res = active_reader_->Size();
        if (!active_size_res.ok()) return active_size_res.status();
        const uint64_t active_file_size = active_size_res.value();
        ScanOutcome active_outcome;
        Status st = ScanDataFile(
            *active_reader_, active_file_size, limits, /*allow_incomplete_tail=*/true,
            [&](uint64_t offset, const DecodedDataRecord& rec) -> Status {
                apply_record(rec.key, rec.timestamp_ns, active_file_id_, offset,
                             static_cast<uint32_t>(rec.record_size), rec.is_tombstone);
                return Status::Ok();
            },
            active_outcome);
        if (!st.ok()) return st;
        if (active_outcome.valid_end < active_file_size) {
            st = active_writer_->Truncate(active_outcome.valid_end);
            if (!st.ok()) return st;
            st = active_writer_->Sync();
            if (!st.ok()) return st;
            active_size_ = active_outcome.valid_end;
        } else {
            active_size_ = active_file_size;
        }

        // ---- Recover immutable segments (strict validation) ----
        for (const auto& [id, name] : data_files) {
            if (id >= active_file_id_) break;
            const std::string data_path = JoinPath(dir_, name);
            auto rd = vfs_->OpenReadable(data_path);
            if (!rd.ok()) return rd.status();
            std::shared_ptr<ReadableFile> seg_reader(std::move(rd.value()));
            auto sz = seg_reader->Size();
            if (!sz.ok()) return sz.status();
            const uint64_t data_size = sz.value();

            bool hint_loaded = false;
            uint64_t hint_size_used = 0;
            auto hit = hint_files.find(id);
            if (hit != hint_files.end()) {
                auto hrd = vfs_->OpenReadable(JoinPath(dir_, hit->second));
                if (hrd.ok()) {
                    std::shared_ptr<ReadableFile> hint_reader(std::move(hrd.value()));
                    auto hsz = hint_reader->Size();
                    if (hsz.ok()) {
                        std::vector<ValidatedHintRecord> validated;
                        Status vs = ValidateHintSegment(*seg_reader, data_size, *hint_reader,
                                                        hsz.value(), limits, id, validated);
                        if (vs.ok()) {
                            for (const ValidatedHintRecord& vr : validated) {
                                apply_record(vr.key, vr.timestamp_ns, id, vr.record_offset,
                                             vr.record_size, vr.tombstone);
                            }
                            hint_loaded = true;
                            hint_size_used = hsz.value();
                        } else if (vs.code() == StatusCode::kIoError) {
                            return vs;
                        }
                    }
                }
                if (!hint_loaded) {
                    // Discard the unusable hint and fall back to a strict full scan.
                    Status rm = vfs_->RemoveFile(JoinPath(dir_, hit->second));
                    if (rm.ok()) {
                        Status sd = vfs_->SyncDir(dir_);
                        if (!sd.ok()) return sd;
                    }
                    Status sst = ScanDataFile(
                        *seg_reader, data_size, limits, /*allow_incomplete_tail=*/false,
                        [&](uint64_t offset, const DecodedDataRecord& rec) -> Status {
                            apply_record(rec.key, rec.timestamp_ns, id, offset,
                                         static_cast<uint32_t>(rec.record_size), rec.is_tombstone);
                            return Status::Ok();
                        },
                        active_outcome);
                    if (!sst.ok()) {
                        if (sst.code() == StatusCode::kTruncated) {
                            return Status::Corruption("immutable segment truncated");
                        }
                        return sst;
                    }
                }
            } else {
                Status sst = ScanDataFile(
                    *seg_reader, data_size, limits, /*allow_incomplete_tail=*/false,
                    [&](uint64_t offset, const DecodedDataRecord& rec) -> Status {
                        apply_record(rec.key, rec.timestamp_ns, id, offset,
                                     static_cast<uint32_t>(rec.record_size), rec.is_tombstone);
                        return Status::Ok();
                    },
                    active_outcome);
                if (!sst.ok()) {
                    if (sst.code() == StatusCode::kTruncated) {
                        return Status::Corruption("immutable segment truncated");
                    }
                    return sst;
                }
            }

            ImmutableSegment seg;
            seg.file_id = id;
            seg.data_size = data_size;
            seg.hint_size = hint_size_used;
            seg.reader = std::move(seg_reader);
            immutables_[id] = std::move(seg);
        }

        keydir_.reserve(pending.size());
        for (const auto& [key, pv] : pending) {
            keydir_.emplace(key, KeyDirEntry{pv.file_id, pv.record_offset, pv.record_size,
                                             pv.timestamp_ns, pv.tombstone});
        }
        return Status::Ok();
    }

    uint64_t NextTimestampLocked() const {
        uint64_t ts = NowNs();
        if (ts <= last_ts_) ts = last_ts_ + 1;
        return ts;
    }

    bool TryRollbackAppendLocked(uint64_t old_size) {
        Status t = active_writer_->Truncate(old_size);
        if (t.ok()) {
            auto sz = active_reader_->Size();
            if (sz.ok() && sz.value() == old_size) {
                active_size_ = old_size;
                return true;
            }
        }
        unwritable_ = true;
        fatal_reason_ = "failed to roll back partial append";
        return false;
    }

    Status AppendRecordLocked(std::span<const uint8_t> bytes) {
        if (unwritable_) {
            return Status::IoError("database segment is in unwritable error state: " + fatal_reason_);
        }
        const uint64_t old_size = active_size_;
        Status st = active_writer_->Append(bytes);
        if (!st.ok()) {
            (void)TryRollbackAppendLocked(old_size);
            return st;
        }
        active_size_ = old_size + static_cast<uint64_t>(bytes.size());
        if (opts_.sync_on_write) {
            st = active_writer_->Sync();
            if (!st.ok()) {
                (void)TryRollbackAppendLocked(old_size);
                return st;
            }
        }
        return Status::Ok();
    }

    bool WouldExceedSegment(uint64_t incoming) const {
        if (active_size_ == 0) return false;
        if (opts_.max_segment_bytes == 0) return true;
        if (incoming > opts_.max_segment_bytes) return true;
        return active_size_ > opts_.max_segment_bytes - incoming;
    }

    Status MaybeRotateLocked(uint64_t incoming) {
        if (!WouldExceedSegment(incoming)) return Status::Ok();
        return RotateActiveLocked();
    }

    Status RotateActiveLocked() {
        const uint32_t old_id = active_file_id_;
        if (next_file_id_ == 0 || next_file_id_ == std::numeric_limits<uint32_t>::max()) {
            return Status::InvalidArgument("file id space exhausted");
        }
        const uint32_t new_id = next_file_id_;
        const std::string old_path = JoinPath(dir_, DataFileName(old_id));
        const std::string new_path = JoinPath(dir_, DataFileName(new_id));

        Status st = active_writer_->Flush();
        if (!st.ok()) return st;
        st = active_writer_->Sync();
        if (!st.ok()) return st;
        st = active_writer_->Close();
        if (!st.ok()) {
            // Try to keep the old writer alive on close failure.
            auto restore = vfs_->OpenAppend(old_path);
            if (restore.ok()) {
                active_writer_ = std::move(restore.value());
            } else {
                active_writer_.reset();
                unwritable_ = true;
                fatal_reason_ = "failed to close active segment during rotation";
            }
            return st;
        }
        active_writer_.reset();

        auto new_writer = vfs_->OpenAppend(new_path);
        if (!new_writer.ok()) {
            auto restore = vfs_->OpenAppend(old_path);
            if (restore.ok()) {
                active_writer_ = std::move(restore.value());
            } else {
                unwritable_ = true;
                fatal_reason_ = "failed to reopen active segment after rotation failure";
            }
            return new_writer.status();
        }
        auto new_reader = vfs_->OpenReadable(new_path);
        if (!new_reader.ok()) {
            (void)new_writer.value()->Close();
            (void)vfs_->RemoveFile(new_path);
            auto restore = vfs_->OpenAppend(old_path);
            if (restore.ok()) {
                active_writer_ = std::move(restore.value());
            } else {
                unwritable_ = true;
                fatal_reason_ = "failed to restore active segment after rotation failure";
            }
            return new_reader.status();
        }
        st = vfs_->SyncDir(dir_);
        if (!st.ok()) {
            (void)new_writer.value()->Close();
            (void)vfs_->RemoveFile(new_path);
            (void)vfs_->SyncDir(dir_);
            auto restore = vfs_->OpenAppend(old_path);
            if (restore.ok()) {
                active_writer_ = std::move(restore.value());
            } else {
                unwritable_ = true;
                fatal_reason_ = "failed to restore active segment after directory sync failure";
            }
            return st;
        }

        if (active_size_ > 0) {
            ImmutableSegment frozen;
            frozen.file_id = old_id;
            frozen.data_size = active_size_;
            frozen.hint_size = 0;
            frozen.reader = active_reader_;
            immutables_[old_id] = std::move(frozen);
        } else {
            active_reader_.reset();
            (void)vfs_->RemoveFile(old_path);
            (void)vfs_->SyncDir(dir_);
        }

        active_file_id_ = new_id;
        active_size_ = 0;
        active_writer_ = std::move(new_writer.value());
        active_reader_ = std::shared_ptr<ReadableFile>(std::move(new_reader.value()));
        next_file_id_ = new_id + 1;
        return Status::Ok();
    }

    Result<std::optional<std::string>> GetLocked(const std::string& key) const {
        if (key.empty() || key.size() > opts_.max_key_bytes) {
            return Status::InvalidArgument("invalid key");
        }
        auto it = keydir_.find(key);
        if (it == keydir_.end() || it->second.tombstone) {
            return std::optional<std::string>{};
        }
        const KeyDirEntry& entry = it->second;
        std::shared_ptr<ReadableFile> reader;
        if (entry.file_id == active_file_id_) {
            reader = active_reader_;
        } else {
            auto sit = immutables_.find(entry.file_id);
            if (sit == immutables_.end()) {
                return Status::Corruption("keydir points to unknown segment");
            }
            reader = sit->second.reader;
        }
        if (!reader) return Status::Corruption("missing segment reader");
        if (entry.record_size < kDataHeaderSize + key.size()) {
            return Status::Corruption("keydir record size too small");
        }
        std::vector<uint8_t> buf(entry.record_size);
        size_t got = 0;
        Status st = reader->PRead(entry.record_offset, buf, &got);
        if (!st.ok()) return st;
        if (got != entry.record_size) {
            return Status::Corruption("short read for record");
        }
        if (opts_.verify_checksums_on_read) {
            const CodecLimits limits = CodecLimits::FromOptions(opts_);
            auto decoded = DecodeDataRecord(buf, limits);
            if (!decoded.ok()) {
                return Status::Corruption(std::string("record decode failed: ") +
                                          std::string(decoded.status().message()));
            }
            const DecodedDataRecord& rec = decoded.value();
            if (rec.is_tombstone) return Status::Corruption("keydir points to tombstone");
            if (static_cast<uint32_t>(rec.record_size) != entry.record_size) {
                return Status::Corruption("record size mismatch");
            }
            if (rec.timestamp_ns != entry.timestamp_ns) {
                return Status::Corruption("record timestamp mismatch");
            }
            if (rec.key != std::string_view(key)) {
                return Status::Corruption("record key mismatch");
            }
            return std::optional<std::string>(std::string(rec.value));
        }
        const size_t value_offset = kDataHeaderSize + key.size();
        const size_t value_size = entry.record_size - value_offset;
        return std::optional<std::string>(
            std::string(reinterpret_cast<const char*>(buf.data() + value_offset), value_size));
    }

    Status CompactImpl();

    Options opts_;
    std::shared_ptr<Vfs> vfs_;
    std::string dir_;
    mutable std::shared_mutex mu_;
    std::mutex compact_mu_;
    std::unique_ptr<FileLock> lock_;
    // Includes the newest tombstone, so compaction can preserve its version.
    // Tombstones are not user-visible keys or live bytes.
    std::unordered_map<std::string, KeyDirEntry> keydir_;
    std::map<uint32_t, ImmutableSegment> immutables_;

    uint32_t active_file_id_ = 0;
    uint64_t active_size_ = 0;
    uint32_t next_file_id_ = 1;
    std::unique_ptr<WritableFile> active_writer_;
    std::shared_ptr<ReadableFile> active_reader_;
    uint64_t last_ts_ = 0;
    bool unwritable_ = false;
    std::string fatal_reason_;
};

Status DB::Impl::CompactImpl() {
    std::unique_lock<std::mutex> compact_guard(compact_mu_, std::try_to_lock);
    if (!compact_guard.owns_lock()) {
        return Status::Busy("compaction already in progress");
    }

    std::unique_lock<std::shared_mutex> lk(mu_);
    if (unwritable_) {
        return Status::IoError("database segment is in unwritable error state: " + fatal_reason_);
    }
    if (immutables_.empty() && active_size_ > 0) {
        Status st = RotateActiveLocked();
        if (!st.ok()) return st;
    }
    if (immutables_.empty()) {
        return Status::Ok();
    }

    std::vector<uint32_t> compact_ids;
    std::map<uint32_t, SnapshotSegment> snapshot_segments;
    for (const auto& [id, seg] : immutables_) {
        compact_ids.push_back(id);
        if (!seg.reader) continue; // Logically retired; retry its physical cleanup below.
        SnapshotSegment ss;
        ss.file_id = id;
        ss.data_size = seg.data_size;
        ss.hint_size = seg.hint_size;
        ss.reader = seg.reader;
        snapshot_segments.emplace(id, std::move(ss));
    }
    // Copy each latest selected version, including deletions. A stale snapshot
    // copied by an earlier compact can have a higher file id than its tombstone.
    std::vector<SnapshotEntry> entries;
    entries.reserve(keydir_.size());
    for (const auto& [key, entry] : keydir_) {
        if (snapshot_segments.find(entry.file_id) != snapshot_segments.end()) {
            entries.push_back(SnapshotEntry{key, entry});
        }
    }
    std::sort(entries.begin(), entries.end(),
              [](const SnapshotEntry& a, const SnapshotEntry& b) { return a.key < b.key; });

    lk.unlock();

    const CodecLimits limits = CodecLimits::FromOptions(opts_);
    std::vector<CompletedTemp> completed;
    uint32_t next_temp_id = 1;
    {
        auto tmp_listing = vfs_->ListDir(dir_);
        if (tmp_listing.ok()) {
            for (const std::string& nm : tmp_listing.value()) {
                const ParsedFileName pf = ParseFileName(nm);
                if (IsOwnedTemp(nm, pf)) {
                    if (pf.file_id >= next_temp_id &&
                        pf.file_id < std::numeric_limits<uint32_t>::max()) {
                        next_temp_id = pf.file_id + 1;
                    }
                }
            }
        }
    }

    bool seg_open = false;
    uint32_t cur_temp_id = 0;
    std::string cur_data_tmp;
    std::string cur_hint_tmp;
    std::unique_ptr<WritableFile> cur_data_w;
    std::unique_ptr<WritableFile> cur_hint_w;
    uint64_t cur_data_size = 0;
    uint64_t cur_hint_size = 0;
    std::vector<OutRecord> cur_records;

    auto cleanup_temps = [&]() {
        if (seg_open) {
            if (cur_data_w) (void)cur_data_w->Close();
            if (cur_hint_w) (void)cur_hint_w->Close();
            cur_data_w.reset();
            cur_hint_w.reset();
            seg_open = false;
        }
        if (!cur_data_tmp.empty()) {
            (void)vfs_->RemoveFile(cur_data_tmp);
            cur_data_tmp.clear();
        }
        if (!cur_hint_tmp.empty()) {
            (void)vfs_->RemoveFile(cur_hint_tmp);
            cur_hint_tmp.clear();
        }
        for (CompletedTemp& c : completed) {
            c.reader.reset();
        }
        for (const CompletedTemp& c : completed) {
            (void)vfs_->RemoveFile(c.data_tmp);
            (void)vfs_->RemoveFile(c.hint_tmp);
        }
        completed.clear();
        (void)vfs_->SyncDir(dir_);
    };

    auto start_segment = [&]() -> Status {
        const uint32_t tid = next_temp_id++;
        const std::string dp = JoinPath(dir_, DataTmpFileName(tid));
        const std::string hp = JoinPath(dir_, HintTmpFileName(tid));
        // Stale temp files are cleaned during DB::Open; temp ids are unique per
        // compaction invocation.
        auto dw = vfs_->OpenAppend(dp);
        if (!dw.ok()) return dw.status();
        auto hw = vfs_->OpenAppend(hp);
        if (!hw.ok()) {
            (void)dw.value()->Close();
            (void)vfs_->RemoveFile(dp);
            return hw.status();
        }
        Status st = vfs_->SyncDir(dir_);
        if (!st.ok()) {
            (void)dw.value()->Close();
            (void)hw.value()->Close();
            (void)vfs_->RemoveFile(dp);
            (void)vfs_->RemoveFile(hp);
            (void)vfs_->SyncDir(dir_);
            return st;
        }
        cur_temp_id = tid;
        cur_data_tmp = dp;
        cur_hint_tmp = hp;
        cur_data_w = std::move(dw.value());
        cur_hint_w = std::move(hw.value());
        cur_data_size = 0;
        cur_hint_size = 0;
        cur_records.clear();
        seg_open = true;
        return Status::Ok();
    };

    auto finish_segment = [&]() -> Status {
        if (!seg_open) return Status::Ok();
        Status st = cur_data_w->Sync();
        if (!st.ok()) return st;
        st = cur_hint_w->Sync();
        if (!st.ok()) return st;
        st = cur_data_w->Close();
        if (!st.ok()) return st;
        st = cur_hint_w->Close();
        if (!st.ok()) return st;
        cur_data_w.reset();
        cur_hint_w.reset();
        seg_open = false;
        auto rd = vfs_->OpenReadable(cur_data_tmp);
        if (!rd.ok()) return rd.status();
        CompletedTemp out;
        out.temp_id = cur_temp_id;
        out.data_tmp = cur_data_tmp;
        out.hint_tmp = cur_hint_tmp;
        out.data_size = cur_data_size;
        out.hint_size = cur_hint_size;
        out.records = std::move(cur_records);
        out.reader = std::shared_ptr<ReadableFile>(std::move(rd.value()));
        completed.push_back(std::move(out));
        cur_records.clear();
        cur_data_tmp.clear();
        cur_hint_tmp.clear();
        cur_data_size = 0;
        cur_hint_size = 0;
        return Status::Ok();
    };

    // ---- Build compacted output segments outside the main lock ----
    for (const SnapshotEntry& se : entries) {
        if (seg_open && cur_data_size > 0 && opts_.max_segment_bytes != 0) {
            uint64_t rec_size = se.entry.record_size;
            if (rec_size > opts_.max_segment_bytes ||
                cur_data_size > opts_.max_segment_bytes - rec_size) {
                Status st = finish_segment();
                if (!st.ok()) {
                    cleanup_temps();
                    return st;
                }
            }
        }
        if (!seg_open) {
            Status st = start_segment();
            if (!st.ok()) {
                cleanup_temps();
                return st;
            }
        }
        auto sit = snapshot_segments.find(se.entry.file_id);
        if (sit == snapshot_segments.end()) {
            cleanup_temps();
            return Status::Corruption("compaction snapshot segment missing");
        }
        std::vector<uint8_t> rec_buf(se.entry.record_size);
        size_t got = 0;
        Status st = PReadExact(*sit->second.reader, se.entry.record_offset, rec_buf, &got);
        if (!st.ok()) {
            cleanup_temps();
            return st;
        }
        if (got != se.entry.record_size) {
            cleanup_temps();
            return Status::Corruption("short read during compaction");
        }
        auto decoded = DecodeDataRecord(rec_buf, limits);
        if (!decoded.ok()) {
            cleanup_temps();
            return Status::Corruption("corrupt source record during compaction");
        }
        const DecodedDataRecord& rec = decoded.value();
        if (rec.is_tombstone != se.entry.tombstone || rec.key != std::string_view(se.key) ||
            rec.timestamp_ns != se.entry.timestamp_ns ||
            rec.record_size != se.entry.record_size) {
            cleanup_temps();
            return Status::Corruption("source record metadata mismatch during compaction");
        }

        const uint64_t new_off = cur_data_size;
        st = cur_data_w->Append(rec_buf);
        if (!st.ok()) {
            cleanup_temps();
            return st;
        }
        cur_data_size += static_cast<uint64_t>(rec_buf.size());

        std::vector<uint8_t> hint_buf;
        HintRecordInput hin;
        hin.timestamp_ns = se.entry.timestamp_ns;
        hin.record_offset = new_off;
        hin.record_size = se.entry.record_size;
        hin.key = se.key;
        st = EncodeHintRecord(hin, limits, hint_buf);
        if (!st.ok()) {
            cleanup_temps();
            return st;
        }
        st = cur_hint_w->Append(hint_buf);
        if (!st.ok()) {
            cleanup_temps();
            return st;
        }
        cur_hint_size += static_cast<uint64_t>(hint_buf.size());

        OutRecord orec;
        orec.key = se.key;
        orec.old_file_id = se.entry.file_id;
        orec.old_offset = se.entry.record_offset;
        orec.new_offset = new_off;
        orec.new_record_size = se.entry.record_size;
        orec.timestamp_ns = se.entry.timestamp_ns;
        cur_records.push_back(std::move(orec));
    }
    if (seg_open) {
        Status st = finish_segment();
        if (!st.ok()) {
            cleanup_temps();
            return st;
        }
    }

    // ---- Publish under the main write lock ----
    lk.lock();
    if (unwritable_) {
        cleanup_temps();
        return Status::IoError("database segment is in unwritable error state: " + fatal_reason_);
    }
    // Ensure the current active segment is clean and durable before it can become
    // an immutable segment (needed if we switch to a new active below).
    Status st = active_writer_->Flush();
    if (st.ok()) st = active_writer_->Sync();
    if (!st.ok()) {
        cleanup_temps();
        return st;
    }

    const bool need_outputs = !completed.empty();
    const uint32_t num_outputs = static_cast<uint32_t>(completed.size());
    uint64_t needed_ids = static_cast<uint64_t>(num_outputs) + (need_outputs ? 1ULL : 0ULL);
    if (static_cast<uint64_t>(next_file_id_) + needed_ids >
        static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())) {
        cleanup_temps();
        return Status::InvalidArgument("file id space exhausted during compaction");
    }
    std::vector<uint32_t> final_ids(completed.size(), 0);
    for (size_t i = 0; i < completed.size(); ++i) {
        final_ids[i] = next_file_id_++;
    }
    uint32_t new_active_id = 0;
    if (need_outputs) {
        new_active_id = next_file_id_++;
    }

    std::vector<std::string> final_data_paths(completed.size());
    std::vector<std::string> final_hint_paths(completed.size());
    for (size_t i = 0; i < completed.size(); ++i) {
        final_data_paths[i] = JoinPath(dir_, DataFileName(final_ids[i]));
        final_hint_paths[i] = JoinPath(dir_, HintFileName(final_ids[i]));
    }

    std::vector<bool> renamed_data(completed.size(), false);
    std::vector<bool> renamed_hint(completed.size(), false);
    Status pub_st = Status::Ok();
    for (size_t i = 0; i < completed.size() && pub_st.ok(); ++i) {
        pub_st = vfs_->RenameAtomic(completed[i].data_tmp, final_data_paths[i]);
        if (!pub_st.ok()) break;
        renamed_data[i] = true;
        pub_st = vfs_->RenameAtomic(completed[i].hint_tmp, final_hint_paths[i]);
        if (!pub_st.ok()) break;
        renamed_hint[i] = true;
    }
    if (pub_st.ok()) {
        pub_st = vfs_->SyncDir(dir_);
    }
    if (!pub_st.ok()) {
        // Roll back the logical namespace; old segments remain authoritative.
        for (CompletedTemp& c : completed) c.reader.reset();
        for (size_t i = 0; i < completed.size(); ++i) {
            if (renamed_data[i]) (void)vfs_->RemoveFile(final_data_paths[i]);
            (void)vfs_->RemoveFile(completed[i].data_tmp);
            if (renamed_hint[i]) (void)vfs_->RemoveFile(final_hint_paths[i]);
            (void)vfs_->RemoveFile(completed[i].hint_tmp);
        }
        (void)vfs_->SyncDir(dir_);
        completed.clear();
        return pub_st;
    }

    // Publish is durable. Switch to a new active segment if we published outputs
    // with IDs above the previous active segment.
    bool new_active_ok = !need_outputs;
    std::unique_ptr<WritableFile> new_active_writer;
    std::shared_ptr<ReadableFile> new_active_reader;
    if (need_outputs) {
        const std::string new_active_path = JoinPath(dir_, DataFileName(new_active_id));
        auto nw = vfs_->OpenAppend(new_active_path);
        if (nw.ok()) {
            auto nr = vfs_->OpenReadable(new_active_path);
            if (nr.ok()) {
                Status sd = vfs_->SyncDir(dir_);
                if (sd.ok()) {
                    new_active_writer = std::move(nw.value());
                    new_active_reader = std::shared_ptr<ReadableFile>(std::move(nr.value()));
                    new_active_ok = true;
                } else {
                    (void)nw.value()->Close();
                    (void)vfs_->RemoveFile(new_active_path);
                    (void)vfs_->SyncDir(dir_);
                }
            } else {
                (void)nw.value()->Close();
                (void)vfs_->RemoveFile(new_active_path);
                (void)vfs_->SyncDir(dir_);
            }
        }
    }

    Status final_err = Status::Ok();
    if (need_outputs && !new_active_ok) {
        unwritable_ = true;
        fatal_reason_ = "failed to create new active segment after compaction publish";
        final_err = Status::IoError(fatal_reason_);
    }

    if (new_active_ok) {
        if (need_outputs) {
            (void)active_writer_->Close();
            active_writer_.reset();
            const uint32_t old_active_id = active_file_id_;
            if (active_size_ > 0) {
                ImmutableSegment frozen;
                frozen.file_id = old_active_id;
                frozen.data_size = active_size_;
                frozen.hint_size = 0;
                frozen.reader = active_reader_;
                immutables_[old_active_id] = std::move(frozen);
            } else {
                active_reader_.reset();
                ImmutableSegment retired;
                retired.file_id = old_active_id;
                immutables_[old_active_id] = std::move(retired);
                compact_ids.push_back(old_active_id);
            }
            active_file_id_ = new_active_id;
            active_size_ = 0;
            active_reader_ = std::move(new_active_reader);
            active_writer_ = std::move(new_active_writer);
        }
    }

    // Update KeyDir only for entries that still point at the compacted snapshot
    // source records; concurrent writes/deletes are never overwritten.
    for (size_t i = 0; i < completed.size(); ++i) {
        const uint32_t new_fid = final_ids[i];
        for (const OutRecord& rec : completed[i].records) {
            auto kit = keydir_.find(rec.key);
            if (kit == keydir_.end()) continue;
            KeyDirEntry& ke = kit->second;
            if (ke.file_id == rec.old_file_id && ke.record_offset == rec.old_offset &&
                ke.timestamp_ns == rec.timestamp_ns) {
                ke.file_id = new_fid;
                ke.record_offset = rec.new_offset;
                ke.record_size = rec.new_record_size;
            }
        }
        ImmutableSegment os;
        os.file_id = new_fid;
        os.data_size = completed[i].data_size;
        os.hint_size = completed[i].hint_size;
        os.reader = completed[i].reader;
        immutables_[new_fid] = std::move(os);
    }

    // Release obsolete handles before unlink (including on Windows), but retain
    // their IDs until unlink + directory sync succeed so a retry can finish.
    snapshot_segments.clear();
    for (const uint32_t id : compact_ids) {
        immutables_.at(id).reader.reset();
    }
    completed.clear();

    // The replacement versions are durable now. Cleanup order is not used to
    // determine which version wins; a crash may leave any of the inputs behind.
    for (const uint32_t id : compact_ids) {
        const std::string dp = JoinPath(dir_, DataFileName(id));
        const std::string hp = JoinPath(dir_, HintFileName(id));
        auto& retired = immutables_.at(id);
        Status chosen = vfs_->RemoveFile(dp);
        if (chosen.ok()) {
            retired.data_linked = false;
            retired.data_size = 0;
            chosen = vfs_->RemoveFile(hp);
        }
        if (chosen.ok()) {
            retired.hint_size = 0;
            chosen = vfs_->SyncDir(dir_);
        }
        if (!chosen.ok()) {
            if (final_err.ok()) final_err = chosen;
            break; // Keep remaining old data+hint files intact.
        }
        immutables_.erase(id);
    }
    return final_err;
}

DB::DB(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
DB::~DB() = default;

Result<std::unique_ptr<DB>> DB::Open(const std::string& dir, Options opts, std::shared_ptr<Vfs> vfs) {
    if (!vfs) return Status::InvalidArgument("vfs must not be null");
    auto impl = std::make_unique<Impl>(opts, std::move(vfs), dir);
    Status st = impl->Init();
    if (!st.ok()) return st;
    return std::unique_ptr<DB>(new DB(std::move(impl)));
}

Status DB::Put(std::string_view key, std::string_view value) {
    Impl& d = *impl_;
    if (key.empty() || key.size() > d.opts_.max_key_bytes) {
        return Status::InvalidArgument("invalid key size");
    }
    if (value.size() > d.opts_.max_value_bytes) {
        return Status::InvalidArgument("value exceeds max_value_bytes");
    }
    std::unique_lock<std::shared_mutex> lk(d.mu_);
    if (d.unwritable_) {
        return Status::IoError("database segment is in unwritable error state: " + d.fatal_reason_);
    }
    const uint64_t ts = d.NextTimestampLocked();
    std::vector<uint8_t> encoded;
    const CodecLimits limits = CodecLimits::FromOptions(d.opts_);
    Status st = EncodeDataRecord(DataRecordInput{key, value, ts, false}, limits, encoded);
    if (!st.ok()) return st;
    st = d.MaybeRotateLocked(static_cast<uint64_t>(encoded.size()));
    if (!st.ok()) return st;
    const uint64_t offset = d.active_size_;
    st = d.AppendRecordLocked(encoded);
    if (!st.ok()) return st;
    KeyDirEntry entry;
    entry.file_id = d.active_file_id_;
    entry.record_offset = offset;
    entry.record_size = static_cast<uint32_t>(encoded.size());
    entry.timestamp_ns = ts;
    d.keydir_[std::string(key)] = entry;
    d.last_ts_ = ts;
    return Status::Ok();
}

Result<std::optional<std::string>> DB::Get(std::string_view key) const {
    Impl& d = *impl_;
    if (key.empty() || key.size() > d.opts_.max_key_bytes) {
        return Status::InvalidArgument("invalid key size");
    }
    std::shared_lock<std::shared_mutex> lk(d.mu_);
    return d.GetLocked(std::string(key));
}

Status DB::Delete(std::string_view key) {
    Impl& d = *impl_;
    if (key.empty() || key.size() > d.opts_.max_key_bytes) {
        return Status::InvalidArgument("invalid key size");
    }
    std::unique_lock<std::shared_mutex> lk(d.mu_);
    if (d.unwritable_) {
        return Status::IoError("database segment is in unwritable error state: " + d.fatal_reason_);
    }
    std::string key_str(key);
    auto current = d.keydir_.find(key_str);
    if (current == d.keydir_.end() || current->second.tombstone) {
        return Status::Ok(); // Deleting an absent key is a no-op.
    }
    const uint64_t ts = d.NextTimestampLocked();
    std::vector<uint8_t> encoded;
    const CodecLimits limits = CodecLimits::FromOptions(d.opts_);
    Status st = EncodeDataRecord(DataRecordInput{key, std::string_view{}, ts, true}, limits, encoded);
    if (!st.ok()) return st;
    st = d.MaybeRotateLocked(static_cast<uint64_t>(encoded.size()));
    if (!st.ok()) return st;
    const uint64_t offset = d.active_size_;
    st = d.AppendRecordLocked(encoded);
    if (!st.ok()) return st;
    current->second = KeyDirEntry{d.active_file_id_, offset, static_cast<uint32_t>(encoded.size()), ts, true};
    d.last_ts_ = ts;
    return Status::Ok();
}

Status DB::Sync() {
    Impl& d = *impl_;
    std::unique_lock<std::shared_mutex> lk(d.mu_);
    if (d.unwritable_) {
        return Status::IoError("database segment is in unwritable error state: " + d.fatal_reason_);
    }
    if (!d.active_writer_) return Status::Ok();
    return d.active_writer_->Sync();
}

Status DB::Compact() {
    return impl_->CompactImpl();
}

Stats DB::GetStats() const {
    Impl& d = *impl_;
    std::shared_lock<std::shared_mutex> lk(d.mu_);
    Stats stats;
    uint64_t live = 0;
    for (const auto& [key, entry] : d.keydir_) {
        (void)key;
        if (entry.tombstone) continue;
        ++stats.live_keys;
        live += entry.record_size;
    }
    stats.live_bytes = live;
    uint64_t disk = d.active_size_;
    uint64_t seg_count = 1;
    for (const auto& [id, seg] : d.immutables_) {
        (void)id;
        disk += seg.data_size + seg.hint_size;
        if (seg.data_linked) ++seg_count;
    }
    stats.total_disk_bytes = disk;
    stats.segment_count = seg_count;
    return stats;
}

} // namespace bitcask
