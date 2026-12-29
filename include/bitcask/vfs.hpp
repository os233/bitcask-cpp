#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "bitcask/status.hpp"

namespace bitcask {

class ReadableFile {
public:
    virtual ~ReadableFile() = default;
    // Thread-safe positional read (POSIX pread / Win32 OVERLAPPED ReadFile).
    virtual Status PRead(uint64_t offset, std::span<uint8_t> dst, size_t* bytes_read) const = 0;
    virtual Result<uint64_t> Size() const = 0;
};

class WritableFile {
public:
    virtual ~WritableFile() = default;
    virtual Status Append(std::span<const uint8_t> data) = 0;
    virtual Status Flush() = 0;
    virtual Status Sync() = 0;
    virtual Status Truncate(uint64_t size) = 0;
    virtual Status Close() = 0;
};

class FileLock {
public:
    virtual ~FileLock() = default;
};

class Vfs {
public:
    virtual ~Vfs() = default;
    virtual Status CreateDirIfMissing(const std::string& dir) = 0;
    virtual Result<std::vector<std::string>> ListDir(const std::string& dir) = 0;
    virtual Result<std::unique_ptr<ReadableFile>> OpenReadable(const std::string& path) = 0;
    virtual Result<std::unique_ptr<WritableFile>> OpenAppend(const std::string& path) = 0;
    virtual Status RenameAtomic(const std::string& from, const std::string& to) = 0;
    virtual Status RemoveFile(const std::string& path) = 0;
    virtual Status SyncDir(const std::string& dir) = 0;
    virtual Result<std::unique_ptr<FileLock>> LockFile(const std::string& path) = 0;
};

std::shared_ptr<Vfs> DefaultVfs();

} // namespace bitcask
