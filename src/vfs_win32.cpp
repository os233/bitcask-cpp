// Win32 VFS implementation for bitcask-cpp.
// All paths are UTF-8; converted to UTF-16 for the Win32 wide APIs.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <algorithm>
#include <climits>
#include <cstdint>
#include <cwchar>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "bitcask/vfs.hpp"

namespace bitcask {
namespace {

Status WinErrorStatus(const char* op, DWORD err) {
    if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
        return Status::NotFound(std::string(op) + ": path not found");
    }
    if (err == ERROR_LOCK_VIOLATION || err == ERROR_SHARING_VIOLATION) {
        return Status::Busy(std::string(op) + ": resource busy");
    }
    return Status::IoError(std::string(op) + ": win32 error " + std::to_string(static_cast<unsigned long>(err)));
}

Status LastErrorStatus(const char* op) {
    return WinErrorStatus(op, GetLastError());
}

bool Utf8ToWide(std::string_view input, std::wstring& out) {
    out.clear();
    if (input.empty()) return true;
    if (input.size() > static_cast<size_t>(INT_MAX)) return false;
    const int in_len = static_cast<int>(input.size());
    int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, input.data(), in_len, nullptr, 0);
    if (needed <= 0) return false;
    out.resize(static_cast<size_t>(needed));
    int written = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, input.data(), in_len, out.data(), needed);
    if (written <= 0) return false;
    out.resize(static_cast<size_t>(written));
    return true;
}

bool WideToUtf8(const wchar_t* input, int len, std::string& out) {
    out.clear();
    if (len <= 0) return true;
    int needed = WideCharToMultiByte(CP_UTF8, 0, input, len, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return false;
    out.resize(static_cast<size_t>(needed));
    int written = WideCharToMultiByte(CP_UTF8, 0, input, len, out.data(), needed, nullptr, nullptr);
    if (written <= 0) return false;
    out.resize(static_cast<size_t>(written));
    return true;
}

class WinReadableFile final : public ReadableFile {
public:
    explicit WinReadableFile(HANDLE handle) : handle_(handle) {}
    ~WinReadableFile() override {
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
    }

    WinReadableFile(const WinReadableFile&) = delete;
    WinReadableFile& operator=(const WinReadableFile&) = delete;

    Status PRead(uint64_t offset, std::span<uint8_t> dst, size_t* bytes_read) const override {
        if (bytes_read == nullptr) {
            return Status::InvalidArgument("bytes_read must not be null");
        }
        *bytes_read = 0;
        if (dst.empty()) return Status::Ok();

        size_t total = 0;
        while (total < dst.size()) {
            const uint64_t current_offset = offset + static_cast<uint64_t>(total);
            const size_t remaining = dst.size() - total;
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(remaining, 1u << 30));
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(current_offset & 0xFFFFFFFFULL);
            ov.OffsetHigh = static_cast<DWORD>((current_offset >> 32) & 0xFFFFFFFFULL);
            DWORD got = 0;
            const BOOL ok = ReadFile(handle_, dst.data() + total, chunk, &got, &ov);
            if (!ok) {
                const DWORD err = GetLastError();
                if (err == ERROR_HANDLE_EOF) {
                    break;
                }
                return WinErrorStatus("PRead", err);
            }
            if (got == 0) {
                break;
            }
            total += static_cast<size_t>(got);
        }
        *bytes_read = total;
        return Status::Ok();
    }

    Result<uint64_t> Size() const override {
        LARGE_INTEGER sz{};
        if (!GetFileSizeEx(handle_, &sz)) {
            return LastErrorStatus("Size");
        }
        return static_cast<uint64_t>(sz.QuadPart);
    }

private:
    HANDLE handle_;
};

class WinWritableFile final : public WritableFile {
public:
    WinWritableFile(HANDLE handle, uint64_t initial_size)
        : handle_(handle), pos_(initial_size) {}
    ~WinWritableFile() override {
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
    }

    WinWritableFile(const WinWritableFile&) = delete;
    WinWritableFile& operator=(const WinWritableFile&) = delete;

    Status Append(std::span<const uint8_t> data) override {
        if (handle_ == INVALID_HANDLE_VALUE) {
            return Status::InvalidArgument("file is closed");
        }
        size_t total = 0;
        while (total < data.size()) {
            const uint64_t current_offset = pos_ + static_cast<uint64_t>(total);
            const size_t remaining = data.size() - total;
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(remaining, 1u << 30));
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(current_offset & 0xFFFFFFFFULL);
            ov.OffsetHigh = static_cast<DWORD>((current_offset >> 32) & 0xFFFFFFFFULL);
            DWORD wrote = 0;
            const BOOL ok = WriteFile(handle_, data.data() + total, chunk, &wrote, &ov);
            total += static_cast<size_t>(wrote);
            if (!ok) {
                pos_ += static_cast<uint64_t>(total);
                return LastErrorStatus("Append");
            }
            if (wrote == 0) {
                pos_ += static_cast<uint64_t>(total);
                return Status::IoError("Append: zero bytes written");
            }
        }
        pos_ += static_cast<uint64_t>(total);
        return Status::Ok();
    }

    Status Flush() override {
        if (handle_ == INVALID_HANDLE_VALUE) {
            return Status::InvalidArgument("file is closed");
        }
        // Writes go directly through WriteFile; there is no user-space buffer to flush.
        return Status::Ok();
    }

    Status Sync() override {
        if (handle_ == INVALID_HANDLE_VALUE) {
            return Status::InvalidArgument("file is closed");
        }
        if (!FlushFileBuffers(handle_)) {
            return LastErrorStatus("Sync");
        }
        return Status::Ok();
    }

    Status Truncate(uint64_t size) override {
        if (handle_ == INVALID_HANDLE_VALUE) {
            return Status::InvalidArgument("file is closed");
        }
        LARGE_INTEGER li{};
        li.QuadPart = static_cast<LONGLONG>(size);
        if (!SetFilePointerEx(handle_, li, nullptr, FILE_BEGIN)) {
            return LastErrorStatus("Truncate(seek)");
        }
        if (!SetEndOfFile(handle_)) {
            return LastErrorStatus("Truncate");
        }
        pos_ = size;
        return Status::Ok();
    }

    Status Close() override {
        if (handle_ == INVALID_HANDLE_VALUE) return Status::Ok();
        const BOOL ok = CloseHandle(handle_);
        handle_ = INVALID_HANDLE_VALUE;
        if (!ok) return LastErrorStatus("Close");
        return Status::Ok();
    }

private:
    HANDLE handle_;
    uint64_t pos_;
};

class WinFileLock final : public FileLock {
public:
    explicit WinFileLock(HANDLE handle) : handle_(handle) {}
    ~WinFileLock() override {
        if (handle_ != INVALID_HANDLE_VALUE) {
            OVERLAPPED ov{};
            UnlockFileEx(handle_, 0, 1, 0, &ov);
            CloseHandle(handle_);
        }
    }

    WinFileLock(const WinFileLock&) = delete;
    WinFileLock& operator=(const WinFileLock&) = delete;

private:
    HANDLE handle_;
};

class WinVfs final : public Vfs {
public:
    Status CreateDirIfMissing(const std::string& dir) override {
        std::wstring wide;
        if (!Utf8ToWide(dir, wide)) return Status::InvalidArgument("invalid utf-8 path");
        const DWORD attrs = GetFileAttributesW(wide.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES) {
            if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) return Status::Ok();
            return Status::IoError("CreateDirIfMissing: path exists and is not a directory");
        }
        if (CreateDirectoryW(wide.c_str(), nullptr)) return Status::Ok();
        const DWORD err = GetLastError();
        if (err == ERROR_ALREADY_EXISTS) {
            const DWORD attrs2 = GetFileAttributesW(wide.c_str());
            if (attrs2 != INVALID_FILE_ATTRIBUTES && (attrs2 & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                return Status::Ok();
            }
        }
        return WinErrorStatus("CreateDirIfMissing", err);
    }

    Result<std::vector<std::string>> ListDir(const std::string& dir) override {
        std::wstring wide_dir;
        if (!Utf8ToWide(dir, wide_dir)) return Status::InvalidArgument("invalid utf-8 path");
        while (wide_dir.size() > 3 && (wide_dir.back() == L'\\' || wide_dir.back() == L'/')) {
            wide_dir.pop_back();
        }
        std::wstring pattern = wide_dir;
        if (!pattern.empty() && pattern.back() != L'\\' && pattern.back() != L'/') {
            pattern.push_back(L'\\');
        }
        pattern.push_back(L'*');

        WIN32_FIND_DATAW data{};
        HANDLE find = FindFirstFileW(pattern.c_str(), &data);
        if (find == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            if (err == ERROR_FILE_NOT_FOUND) {
                // Empty directory.
                return std::vector<std::string>{};
            }
            return WinErrorStatus("ListDir", err);
        }
        std::vector<std::string> entries;
        do {
            const std::wstring name(data.cFileName);
            if (name == L"." || name == L"..") continue;
            const int len = static_cast<int>(wcslen(data.cFileName));
            std::string utf8;
            if (!WideToUtf8(data.cFileName, len, utf8)) {
                FindClose(find);
                return Status::IoError("ListDir: failed to convert name to utf-8");
            }
            entries.push_back(std::move(utf8));
        } while (FindNextFileW(find, &data) != FALSE);
        const DWORD last = GetLastError();
        FindClose(find);
        if (last != ERROR_NO_MORE_FILES) {
            return WinErrorStatus("ListDir", last);
        }
        std::sort(entries.begin(), entries.end());
        return entries;
    }

    Result<std::unique_ptr<ReadableFile>> OpenReadable(const std::string& path) override {
        std::wstring wide;
        if (!Utf8ToWide(path, wide)) return Status::InvalidArgument("invalid utf-8 path");
        HANDLE h = CreateFileW(wide.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            return LastErrorStatus("OpenReadable");
        }
        return std::unique_ptr<ReadableFile>(new WinReadableFile(h));
    }

    Result<std::unique_ptr<WritableFile>> OpenAppend(const std::string& path) override {
        std::wstring wide;
        if (!Utf8ToWide(path, wide)) return Status::InvalidArgument("invalid utf-8 path");
        HANDLE h = CreateFileW(wide.c_str(), GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            return LastErrorStatus("OpenAppend");
        }
        LARGE_INTEGER sz{};
        if (!GetFileSizeEx(h, &sz)) {
            const Status st = LastErrorStatus("OpenAppend(size)");
            CloseHandle(h);
            return st;
        }
        return std::unique_ptr<WritableFile>(
            new WinWritableFile(h, static_cast<uint64_t>(sz.QuadPart)));
    }

    Status RenameAtomic(const std::string& from, const std::string& to) override {
        std::wstring wfrom;
        std::wstring wto;
        if (!Utf8ToWide(from, wfrom) || !Utf8ToWide(to, wto)) {
            return Status::InvalidArgument("invalid utf-8 path");
        }
        if (!MoveFileExW(wfrom.c_str(), wto.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            return LastErrorStatus("RenameAtomic");
        }
        return Status::Ok();
    }

    Status RemoveFile(const std::string& path) override {
        std::wstring wide;
        if (!Utf8ToWide(path, wide)) return Status::InvalidArgument("invalid utf-8 path");
        if (!DeleteFileW(wide.c_str())) {
            const DWORD err = GetLastError();
            if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
                return Status::Ok(); // Idempotent removal.
            }
            return WinErrorStatus("RemoveFile", err);
        }
        return Status::Ok();
    }

    Status SyncDir(const std::string& /*dir*/) override {
        // Windows provides no portable handle-based directory fsync. MoveFileEx with
        // MOVEFILE_WRITE_THROUGH is used for rename; this is documented in README.
        return Status::Ok();
    }

    Result<std::unique_ptr<FileLock>> LockFile(const std::string& path) override {
        std::wstring wide;
        if (!Utf8ToWide(path, wide)) return Status::InvalidArgument("invalid utf-8 path");
        HANDLE h = CreateFileW(wide.c_str(), GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            return LastErrorStatus("LockFile(open)");
        }
        OVERLAPPED ov{};
        if (!LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov)) {
            const DWORD err = GetLastError();
            CloseHandle(h);
            if (err == ERROR_LOCK_VIOLATION || err == ERROR_SHARING_VIOLATION) {
                return Status::Busy("LockFile: already locked");
            }
            return WinErrorStatus("LockFile", err);
        }
        return std::unique_ptr<FileLock>(new WinFileLock(h));
    }
};

} // namespace

std::shared_ptr<Vfs> DefaultVfs() {
    return std::make_shared<WinVfs>();
}

} // namespace bitcask

#endif // _WIN32
