#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "bitcask/vfs.hpp"

namespace bitcask::test {

// In-memory VFS with deterministic crash/fault injection for unit tests.
// All methods are thread-safe.
class FaultVfs final : public Vfs {
public:
    enum class OpType : size_t {
        kAppend = 0,
        kPRead,
        kSync,
        kRenameAtomic,
        kTruncate,
        kRemoveFile,
        kSyncDir,
        kOpenAppend,
        kCount,
    };

    enum class CrashMode {
        kDropUnsynced,
        kTornWritePrefix,
        kTornWriteGarbledTail,
    };

    struct CrashConfig {
        CrashMode mode = CrashMode::kDropUnsynced;
        uint64_t seed = 1;
        bool model_dir_durability = true;
    };

    static std::string NormalizePath(std::string path) {
        for (char& c : path) {
            if (c == '\\') c = '/';
        }
        std::string out;
        out.reserve(path.size());
        for (char c : path) {
            if (c == '/' && !out.empty() && out.back() == '/') continue;
            out.push_back(c);
        }
        while (out.size() > 1 && out.back() == '/') out.pop_back();
        return out;
    }

    static std::string BaseName(const std::string& path) {
        const size_t pos = path.find_last_of('/');
        if (pos == std::string::npos) return path;
        return path.substr(pos + 1);
    }

    static std::string ParentDir(const std::string& path) {
        const size_t pos = path.find_last_of('/');
        if (pos == std::string::npos) return std::string();
        if (pos == 0) return std::string("/");
        return path.substr(0, pos);
    }

    // ---- Test helpers -------------------------------------------------

    void SeedEmptyDir(const std::string& dir) {
        std::lock_guard<std::mutex> g(mu_);
        dirs_.insert(NormalizePath(dir));
    }

    // Installs a file directly into the namespace (durable by default).
    void SeedFile(const std::string& path, std::span<const uint8_t> bytes, bool durable = true) {
        std::lock_guard<std::mutex> g(mu_);
        const std::string p = NormalizePath(path);
        EnsureParentsLocked(p);
        auto obj = std::make_shared<FileObj>();
        obj->content.assign(bytes.begin(), bytes.end());
        obj->synced = obj->content;
        files_[p] = obj;
        if (durable) durable_entries_[p] = obj;
    }

    void SeedFile(const std::string& path, std::string_view bytes, bool durable = true) {
        SeedFile(path, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()),
                 durable);
    }

    bool GetFileContent(const std::string& path, std::vector<uint8_t>& out) const {
        std::lock_guard<std::mutex> g(mu_);
        const std::string p = NormalizePath(path);
        auto it = files_.find(p);
        if (it == files_.end()) return false;
        out = it->second->content;
        return true;
    }

    bool FileExists(const std::string& path) const {
        std::lock_guard<std::mutex> g(mu_);
        return files_.find(NormalizePath(path)) != files_.end();
    }

    // Seeds a directory + file in one call using '/' separated path.
    void SeedParentDirs(const std::string& path) {
        std::lock_guard<std::mutex> g(mu_);
        EnsureParentsLocked(NormalizePath(path));
    }

    // ---- Fault injection ---------------------------------------------

    void InjectIoError(OpType op, size_t fail_after_n_calls = 1, bool one_shot = true) {
        std::lock_guard<std::mutex> g(mu_);
        auto& rule = injections_[static_cast<size_t>(op)];
        rule.active = true;
        rule.persistent = !one_shot;
        rule.short_write = false;
        rule.short_bytes = 0;
        rule.calls_before_fail = fail_after_n_calls == 0 ? 0 : fail_after_n_calls - 1;
    }

    void InjectShortAppend(size_t fail_after_n_calls, size_t bytes_before_failure) {
        std::lock_guard<std::mutex> g(mu_);
        auto& rule = injections_[static_cast<size_t>(OpType::kAppend)];
        rule.active = true;
        rule.persistent = false;
        rule.short_write = true;
        rule.short_bytes = bytes_before_failure;
        rule.calls_before_fail = fail_after_n_calls == 0 ? 0 : fail_after_n_calls - 1;
    }

    void ClearInjections() {
        std::lock_guard<std::mutex> g(mu_);
        injections_ = {};
    }

    // Test gate: invokes `callback` (outside the VFS mutex) when the Nth call to
    // `op` (1-based, 0 = next) arrives. The callback typically blocks the calling
    // thread on a condition variable for deterministic concurrency tests.
    void SetGate(OpType op, size_t call_number, std::function<void()> callback) {
        std::lock_guard<std::mutex> g(gate_mu_);
        gate_.active = true;
        gate_.op = op;
        gate_.remaining = call_number == 0 ? 0 : call_number - 1;
        gate_.callback = std::move(callback);
    }

    void ClearGate() {
        std::lock_guard<std::mutex> g(gate_mu_);
        gate_.active = false;
        gate_.callback = nullptr;
    }

    size_t CallCount(OpType op) const {
        std::lock_guard<std::mutex> g(mu_);
        return call_counts_[static_cast<size_t>(op)];
    }

    void ResetCallCounts() {
        std::lock_guard<std::mutex> g(mu_);
        call_counts_.fill(0);
    }

    // ---- Raw file manipulation (applied to the durable image) ---------

    Status TruncateRawFile(const std::string& path, uint64_t new_size) {
        std::lock_guard<std::mutex> g(mu_);
        const std::string p = NormalizePath(path);
        auto obj = FindPhysicalLocked(p);
        if (!obj) return Status::NotFound("TruncateRawFile: file not found");
        if (new_size > static_cast<uint64_t>(SIZE_MAX)) {
            return Status::InvalidArgument("TruncateRawFile: size too large");
        }
        std::vector<uint8_t> data = obj->content;
        data.resize(static_cast<size_t>(new_size), 0);
        obj->content = data;
        obj->synced = std::move(data);
        obj->chunk_lens.clear();
        return Status::Ok();
    }

    Status FlipBitRawFile(const std::string& path, uint64_t offset, int bit) {
        if (bit < 0 || bit > 7) return Status::InvalidArgument("FlipBitRawFile: bit out of range");
        std::lock_guard<std::mutex> g(mu_);
        const std::string p = NormalizePath(path);
        auto obj = FindPhysicalLocked(p);
        if (!obj) return Status::NotFound("FlipBitRawFile: file not found");
        if (offset >= obj->synced.size()) {
            return Status::InvalidArgument("FlipBitRawFile: offset out of range");
        }
        const uint8_t mask = static_cast<uint8_t>(1u << static_cast<unsigned>(bit));
        obj->synced[static_cast<size_t>(offset)] ^= mask;
        if (offset < obj->content.size()) {
            obj->content[static_cast<size_t>(offset)] ^= mask;
        }
        return Status::Ok();
    }

    // ---- Crash simulation ---------------------------------------------

    void SimulateCrash(const CrashConfig& cfg) {
        std::lock_guard<std::mutex> g(mu_);
        std::mt19937_64 rng(cfg.seed);
        std::map<std::string, std::shared_ptr<FileObj>> next_files;
        const auto& source = cfg.model_dir_durability ? durable_entries_ : files_;
        for (const auto& [name, obj] : source) {
            std::vector<uint8_t> bytes = CrashBytesLocked(*obj, cfg, rng);
            auto fresh = std::make_shared<FileObj>();
            fresh->content = bytes;
            fresh->synced = std::move(bytes);
            next_files[name] = std::move(fresh);
        }
        files_ = next_files;
        durable_entries_ = next_files; // After crash, recovered state is the durable baseline.
        locks_.clear();
        // Old handles hold shared_ptrs to detached FileObj instances and can no longer
        // affect the recovered image. Directory set persists (directories are durable).
    }

    // ---- Vfs implementation ------------------------------------------

    Status CreateDirIfMissing(const std::string& dir) override {
        std::lock_guard<std::mutex> g(mu_);
        dirs_.insert(NormalizePath(dir));
        return Status::Ok();
    }

    Result<std::vector<std::string>> ListDir(const std::string& dir) override {
        std::lock_guard<std::mutex> g(mu_);
        const std::string d = NormalizePath(dir);
        if (dirs_.find(d) == dirs_.end()) {
            return Status::NotFound("ListDir: directory not found");
        }
        std::vector<std::string> out;
        for (const auto& [name, obj] : files_) {
            (void)obj;
            if (ParentDir(name) == d) {
                out.push_back(BaseName(name));
            }
        }
        std::sort(out.begin(), out.end());
        return out;
    }

    Result<std::unique_ptr<ReadableFile>> OpenReadable(const std::string& path) override {
        std::lock_guard<std::mutex> g(mu_);
        const std::string p = NormalizePath(path);
        auto it = files_.find(p);
        if (it == files_.end()) return Status::NotFound("OpenReadable: file not found");
        std::shared_ptr<FileObj> obj = it->second;
        return std::unique_ptr<ReadableFile>(new FaultReadable(this, std::move(obj)));
    }

    Result<std::unique_ptr<WritableFile>> OpenAppend(const std::string& path) override {
        CheckGate(OpType::kOpenAppend);
        std::lock_guard<std::mutex> g(mu_);
        if (ShouldFailLocked(OpType::kOpenAppend)) {
            return Status::IoError("injected OpenAppend error");
        }
        const std::string p = NormalizePath(path);
        const std::string parent = ParentDir(p);
        if (!parent.empty() && dirs_.find(parent) == dirs_.end()) {
            return Status::NotFound("OpenAppend: parent directory not found");
        }
        std::shared_ptr<FileObj> obj;
        auto it = files_.find(p);
        if (it != files_.end()) {
            obj = it->second;
        } else {
            obj = std::make_shared<FileObj>();
            files_[p] = obj;
        }
        return std::unique_ptr<WritableFile>(new FaultWritable(this, p, std::move(obj)));
    }

    Status RenameAtomic(const std::string& from, const std::string& to) override {
        CheckGate(OpType::kRenameAtomic);
        std::lock_guard<std::mutex> g(mu_);
        if (ShouldFailLocked(OpType::kRenameAtomic)) {
            return Status::IoError("injected RenameAtomic error");
        }
        const std::string f = NormalizePath(from);
        const std::string t = NormalizePath(to);
        auto it = files_.find(f);
        if (it == files_.end()) return Status::NotFound("RenameAtomic: source not found");
        if (f == t) return Status::Ok();
        const std::string parent = ParentDir(t);
        if (!parent.empty() && dirs_.find(parent) == dirs_.end()) {
            return Status::NotFound("RenameAtomic: target directory not found");
        }
        std::shared_ptr<FileObj> obj = it->second;
        files_.erase(it);
        files_[t] = std::move(obj);
        return Status::Ok();
    }

    Status RemoveFile(const std::string& path) override {
        CheckGate(OpType::kRemoveFile);
        std::lock_guard<std::mutex> g(mu_);
        if (ShouldFailLocked(OpType::kRemoveFile)) {
            return Status::IoError("injected RemoveFile error");
        }
        const std::string p = NormalizePath(path);
        auto it = files_.find(p);
        if (it == files_.end()) return Status::Ok(); // Idempotent.
        files_.erase(it);
        return Status::Ok();
    }

    Status SyncDir(const std::string& dir) override {
        CheckGate(OpType::kSyncDir);
        std::lock_guard<std::mutex> g(mu_);
        if (ShouldFailLocked(OpType::kSyncDir)) {
            return Status::IoError("injected SyncDir error");
        }
        const std::string d = NormalizePath(dir);
        if (dirs_.find(d) == dirs_.end()) {
            return Status::NotFound("SyncDir: directory not found");
        }
        // Directory entry table becomes durable: drop old durable bindings in this
        // directory and snapshot the current logical entries.
        for (auto it = durable_entries_.begin(); it != durable_entries_.end();) {
            if (ParentDir(it->first) == d) {
                it = durable_entries_.erase(it);
            } else {
                ++it;
            }
        }
        for (const auto& [name, obj] : files_) {
            if (ParentDir(name) == d) {
                durable_entries_[name] = obj;
            }
        }
        return Status::Ok();
    }

    Result<std::unique_ptr<FileLock>> LockFile(const std::string& path) override {
        std::lock_guard<std::mutex> g(mu_);
        const std::string p = NormalizePath(path);
        if (locks_.find(p) != locks_.end()) {
            return Status::Busy("LockFile: already locked");
        }
        const std::string parent = ParentDir(p);
        if (!parent.empty() && dirs_.find(parent) == dirs_.end()) {
            return Status::NotFound("LockFile: directory not found");
        }
        if (files_.find(p) == files_.end()) {
            files_[p] = std::make_shared<FileObj>();
        }
        locks_.insert(p);
        return std::unique_ptr<FileLock>(new FaultLock(this, p));
    }

private:
    struct FileObj {
        std::vector<uint8_t> content;
        std::vector<uint8_t> synced;
        std::vector<size_t> chunk_lens; // Append chunk sizes since last successful Sync.
    };

    struct Injection {
        bool active = false;
        bool persistent = false;
        bool short_write = false;
        size_t short_bytes = 0;
        size_t calls_before_fail = 0;
    };

    class FaultReadable final : public ReadableFile {
    public:
        FaultReadable(FaultVfs* parent, std::shared_ptr<FileObj> obj)
            : parent_(parent), obj_(std::move(obj)) {}

        Status PRead(uint64_t offset, std::span<uint8_t> dst, size_t* bytes_read) const override {
            if (bytes_read == nullptr) {
                return Status::InvalidArgument("bytes_read must not be null");
            }
            *bytes_read = 0;
            std::lock_guard<std::mutex> g(parent_->mu_);
            if (parent_->ShouldFailLocked(OpType::kPRead)) {
                return Status::IoError("injected PRead error");
            }
            if (offset >= obj_->content.size()) return Status::Ok();
            const size_t avail = obj_->content.size() - static_cast<size_t>(offset);
            const size_t n = std::min(dst.size(), avail);
            if (n > 0) {
                std::memcpy(dst.data(), obj_->content.data() + static_cast<size_t>(offset), n);
            }
            *bytes_read = n;
            return Status::Ok();
        }

        Result<uint64_t> Size() const override {
            std::lock_guard<std::mutex> g(parent_->mu_);
            return static_cast<uint64_t>(obj_->content.size());
        }

    private:
        FaultVfs* parent_;
        std::shared_ptr<FileObj> obj_;
    };

    class FaultWritable final : public WritableFile {
    public:
        FaultWritable(FaultVfs* parent, std::string path, std::shared_ptr<FileObj> obj)
            : parent_(parent), path_(std::move(path)), obj_(std::move(obj)) {}

        Status Append(std::span<const uint8_t> data) override {
            parent_->CheckGate(OpType::kAppend);
            std::lock_guard<std::mutex> g(parent_->mu_);
            if (closed_) return Status::InvalidArgument("Append: file is closed");
            if (parent_->ShouldFailLocked(OpType::kAppend)) {
                const auto& rule = parent_->injections_[static_cast<size_t>(OpType::kAppend)];
                size_t to_write = 0;
                if (rule.short_write) {
                    to_write = std::min(rule.short_bytes, data.size());
                }
                if (to_write > 0) {
                    AppendBytesLocked(data.subspan(0, to_write));
                }
                return Status::IoError("injected Append error");
            }
            AppendBytesLocked(data);
            return Status::Ok();
        }

        Status Flush() override {
            std::lock_guard<std::mutex> g(parent_->mu_);
            if (closed_) return Status::InvalidArgument("Flush: file is closed");
            return Status::Ok();
        }

        Status Sync() override {
            parent_->CheckGate(OpType::kSync);
            std::lock_guard<std::mutex> g(parent_->mu_);
            if (closed_) return Status::InvalidArgument("Sync: file is closed");
            if (parent_->ShouldFailLocked(OpType::kSync)) {
                return Status::IoError("injected Sync error");
            }
            obj_->synced = obj_->content;
            obj_->chunk_lens.clear();
            return Status::Ok();
        }

        Status Truncate(uint64_t size) override {
            std::lock_guard<std::mutex> g(parent_->mu_);
            if (closed_) return Status::InvalidArgument("Truncate: file is closed");
            if (parent_->ShouldFailLocked(OpType::kTruncate)) {
                return Status::IoError("injected Truncate error");
            }
            if (size > static_cast<uint64_t>(SIZE_MAX)) {
                return Status::InvalidArgument("Truncate: size too large");
            }
            TruncateLocked(*obj_, static_cast<size_t>(size));
            return Status::Ok();
        }

        Status Close() override {
            std::lock_guard<std::mutex> g(parent_->mu_);
            closed_ = true;
            return Status::Ok();
        }

    private:
        void AppendBytesLocked(std::span<const uint8_t> data) {
            obj_->content.insert(obj_->content.end(), data.begin(), data.end());
            if (!data.empty()) {
                obj_->chunk_lens.push_back(data.size());
            }
        }

        FaultVfs* parent_;
        std::string path_;
        std::shared_ptr<FileObj> obj_;
        bool closed_ = false;
    };

    class FaultLock final : public FileLock {
    public:
        FaultLock(FaultVfs* parent, std::string path) : parent_(parent), path_(std::move(path)) {}
        ~FaultLock() override {
            if (parent_ != nullptr) {
                std::lock_guard<std::mutex> g(parent_->mu_);
                parent_->locks_.erase(path_);
            }
        }
        FaultLock(const FaultLock&) = delete;
        FaultLock& operator=(const FaultLock&) = delete;

    private:
        FaultVfs* parent_;
        std::string path_;
    };

    static void TruncateLocked(FileObj& obj, size_t new_size) {
        const size_t synced_size = obj.synced.size();
        if (new_size <= synced_size) {
            obj.content.resize(new_size);
            obj.synced.resize(new_size);
            obj.chunk_lens.clear();
            return;
        }
        obj.content.resize(new_size, 0);
        // Trim chunk list so that sum(chunk_lens) == content.size() - synced.size().
        const size_t unsynced_len = new_size - synced_size;
        size_t acc = 0;
        std::vector<size_t> rebuilt;
        for (size_t len : obj.chunk_lens) {
            if (acc >= unsynced_len) break;
            const size_t take = std::min(len, unsynced_len - acc);
            if (take > 0) rebuilt.push_back(take);
            acc += take;
        }
        if (acc < unsynced_len) {
            rebuilt.push_back(unsynced_len - acc);
        }
        obj.chunk_lens = std::move(rebuilt);
    }

    void EnsureParentsLocked(const std::string& path) {
        std::string p = ParentDir(path);
        while (!p.empty() && p != "/") {
            dirs_.insert(p);
            const std::string next = ParentDir(p);
            if (next == p) break;
            p = next;
        }
        if (p == "/") dirs_.insert(p);
    }

    std::shared_ptr<FileObj> FindPhysicalLocked(const std::string& p) const {
        auto it = files_.find(p);
        if (it != files_.end()) return it->second;
        auto dit = durable_entries_.find(p);
        if (dit != durable_entries_.end()) return dit->second;
        return nullptr;
    }

    void CheckGate(OpType op) {
        std::function<void()> cb;
        {
            std::lock_guard<std::mutex> g(gate_mu_);
            if (!gate_.active || gate_.op != op) return;
            if (gate_.remaining > 0) {
                --gate_.remaining;
                return;
            }
            gate_.active = false;
            cb = std::move(gate_.callback);
            gate_.callback = nullptr;
        }
        if (cb) cb();
    }

    bool ShouldFailLocked(OpType op) {
        ++call_counts_[static_cast<size_t>(op)];
        auto& rule = injections_[static_cast<size_t>(op)];
        if (!rule.active) return false;
        if (rule.calls_before_fail > 0) {
            --rule.calls_before_fail;
            return false;
        }
        if (!rule.persistent) {
            rule.active = false;
        }
        return true;
    }

    static std::vector<uint8_t> CrashBytesLocked(const FileObj& obj, const CrashConfig& cfg,
                                                 std::mt19937_64& rng) {
        const size_t synced_size = obj.synced.size();
        if (obj.content.size() < synced_size) {
            return obj.synced;
        }
        const size_t tail_total = obj.content.size() - synced_size;
        if (cfg.mode == CrashMode::kDropUnsynced || tail_total == 0) {
            return obj.synced;
        }
        if (cfg.mode == CrashMode::kTornWritePrefix) {
            size_t keep = 0;
            if (tail_total >= 2) {
                keep = 1 + static_cast<size_t>(rng() % static_cast<uint64_t>(tail_total - 1));
            }
            std::vector<uint8_t> out = obj.synced;
            out.insert(out.end(), obj.content.begin() + static_cast<std::ptrdiff_t>(synced_size),
                       obj.content.begin() + static_cast<std::ptrdiff_t>(synced_size + keep));
            return out;
        }
        // kTornWriteGarbledTail: keep full chunks then a partial chunk whose last
        // 1-4 bytes are XOR-garbled. The partial chunk is strictly shorter than the
        // original Append chunk so recovery sees an incomplete torn tail.
        std::vector<size_t> chunks = obj.chunk_lens;
        size_t sum = 0;
        for (size_t len : chunks) sum += len;
        if (chunks.empty() || sum != tail_total) {
            chunks.clear();
            chunks.push_back(tail_total);
        }
        size_t chosen = 0;
        if (chunks.size() > 1) {
            chosen = static_cast<size_t>(rng() % chunks.size());
        }
        // Prefer a chunk of length >= 2 to allow a strict partial prefix.
        if (chunks[chosen] < 2) {
            for (size_t i = 0; i < chunks.size(); ++i) {
                if (chunks[i] >= 2) {
                    chosen = i;
                    break;
                }
            }
        }
        size_t prefix_chunks = 0;
        for (size_t i = 0; i < chosen; ++i) prefix_chunks += chunks[i];
        size_t partial = 0;
        if (chunks[chosen] >= 2) {
            partial = 1 + static_cast<size_t>(rng() % (chunks[chosen] - 1));
        }
        std::vector<uint8_t> out = obj.synced;
        const size_t keep = prefix_chunks + partial;
        out.insert(out.end(), obj.content.begin() + static_cast<std::ptrdiff_t>(synced_size),
                   obj.content.begin() + static_cast<std::ptrdiff_t>(synced_size + keep));
        if (partial > 0) {
            size_t garble = 1 + static_cast<size_t>(rng() % 4);
            if (garble > partial) garble = partial;
            for (size_t i = 0; i < garble; ++i) {
                const size_t idx = out.size() - 1 - i;
                const uint8_t mask = static_cast<uint8_t>(1u + (rng() % 255u));
                out[idx] ^= mask;
            }
        }
        return out;
    }

    struct GateState {
        bool active = false;
        OpType op = OpType::kAppend;
        size_t remaining = 0;
        std::function<void()> callback;
    };

    mutable std::mutex mu_;
    std::mutex gate_mu_;
    GateState gate_;
    std::map<std::string, std::shared_ptr<FileObj>> files_;
    std::map<std::string, std::shared_ptr<FileObj>> durable_entries_;
    std::set<std::string> dirs_;
    std::set<std::string> locks_;
    std::array<Injection, static_cast<size_t>(OpType::kCount)> injections_{};
    std::array<size_t, static_cast<size_t>(OpType::kCount)> call_counts_{};
};

} // namespace bitcask::test
