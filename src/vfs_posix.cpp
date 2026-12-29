// POSIX VFS implementation for bitcask-cpp.
#ifndef _WIN32

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "bitcask/vfs.hpp"

namespace bitcask {
namespace {

Status ErrnoStatus(const char* op, int err) {
    const std::string msg = std::string(op) + ": " + std::strerror(err);
    if (err == ENOENT) return Status::NotFound(msg);
    if (err == EBUSY || err == EAGAIN || err == EWOULDBLOCK) return Status::Busy(msg);
    return Status::IoError(msg);
}

class PosixReadableFile final : public ReadableFile {
public:
    explicit PosixReadableFile(int fd) : fd_(fd) {}
    ~PosixReadableFile() override {
        if (fd_ >= 0) ::close(fd_);
    }

    PosixReadableFile(const PosixReadableFile&) = delete;
    PosixReadableFile& operator=(const PosixReadableFile&) = delete;

    Status PRead(uint64_t offset, std::span<uint8_t> dst, size_t* bytes_read) const override {
        if (bytes_read == nullptr) {
            return Status::InvalidArgument("bytes_read must not be null");
        }
        *bytes_read = 0;
        size_t total = 0;
        while (total < dst.size()) {
            const uint64_t current = offset + static_cast<uint64_t>(total);
            if (current > static_cast<uint64_t>(std::numeric_limits<off_t>::max())) {
                return Status::InvalidArgument("PRead offset overflow");
            }
            const ssize_t n = ::pread(fd_, dst.data() + total, dst.size() - total,
                                      static_cast<off_t>(current));
            if (n < 0) {
                if (errno == EINTR) continue;
                return ErrnoStatus("PRead", errno);
            }
            if (n == 0) break;
            total += static_cast<size_t>(n);
        }
        *bytes_read = total;
        return Status::Ok();
    }

    Result<uint64_t> Size() const override {
        struct stat st {};
        if (::fstat(fd_, &st) != 0) {
            return ErrnoStatus("Size", errno);
        }
        return static_cast<uint64_t>(st.st_size);
    }

private:
    int fd_;
};

class PosixWritableFile final : public WritableFile {
public:
    explicit PosixWritableFile(int fd) : fd_(fd) {}
    ~PosixWritableFile() override {
        if (fd_ >= 0) ::close(fd_);
    }

    PosixWritableFile(const PosixWritableFile&) = delete;
    PosixWritableFile& operator=(const PosixWritableFile&) = delete;

    Status Append(std::span<const uint8_t> data) override {
        if (fd_ < 0) return Status::InvalidArgument("file is closed");
        size_t total = 0;
        while (total < data.size()) {
            const ssize_t n = ::write(fd_, data.data() + total, data.size() - total);
            if (n < 0) {
                if (errno == EINTR) continue;
                return ErrnoStatus("Append", errno);
            }
            if (n == 0) return Status::IoError("Append: zero bytes written");
            total += static_cast<size_t>(n);
        }
        return Status::Ok();
    }

    Status Flush() override {
        if (fd_ < 0) return Status::InvalidArgument("file is closed");
        // No user-space write buffer: each Append goes straight to write(2).
        return Status::Ok();
    }

    Status Sync() override {
        if (fd_ < 0) return Status::InvalidArgument("file is closed");
        while (::fsync(fd_) != 0) {
            if (errno == EINTR) continue;
            return ErrnoStatus("Sync", errno);
        }
        return Status::Ok();
    }

    Status Truncate(uint64_t size) override {
        if (fd_ < 0) return Status::InvalidArgument("file is closed");
        if (size > static_cast<uint64_t>(std::numeric_limits<off_t>::max())) {
            return Status::InvalidArgument("Truncate size overflow");
        }
        while (::ftruncate(fd_, static_cast<off_t>(size)) != 0) {
            if (errno == EINTR) continue;
            return ErrnoStatus("Truncate", errno);
        }
        return Status::Ok();
    }

    Status Close() override {
        if (fd_ < 0) return Status::Ok();
        const int fd = fd_;
        fd_ = -1;
        // On Linux even EINTR can leave fd available for reuse by another thread.
        // Never retry close() on this numeric descriptor; propagate its error.
        if (::close(fd) != 0) return ErrnoStatus("Close", errno);
        return Status::Ok();
    }

private:
    int fd_;
};

class PosixFileLock final : public FileLock {
public:
    explicit PosixFileLock(int fd) : fd_(fd) {}
    ~PosixFileLock() override {
        if (fd_ >= 0) ::close(fd_);
    }

    PosixFileLock(const PosixFileLock&) = delete;
    PosixFileLock& operator=(const PosixFileLock&) = delete;

private:
    int fd_;
};

class PosixVfs final : public Vfs {
public:
    Status CreateDirIfMissing(const std::string& dir) override {
        if (::mkdir(dir.c_str(), 0755) == 0) return Status::Ok();
        const int err = errno;
        if (err == EEXIST) {
            struct stat st {};
            if (::stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) return Status::Ok();
            return Status::IoError("CreateDirIfMissing: path exists and is not a directory");
        }
        return ErrnoStatus("CreateDirIfMissing", err);
    }

    Result<std::vector<std::string>> ListDir(const std::string& dir) override {
        DIR* d = ::opendir(dir.c_str());
        if (d == nullptr) return ErrnoStatus("ListDir", errno);
        std::vector<std::string> entries;
        while (true) {
            errno = 0;
            struct dirent* ent = ::readdir(d);
            if (ent == nullptr) {
                if (errno != 0) {
                    const int err = errno;
                    ::closedir(d);
                    return ErrnoStatus("ListDir(readdir)", err);
                }
                break;
            }
            const std::string name(ent->d_name);
            if (name == "." || name == "..") continue;
            entries.push_back(name);
        }
        ::closedir(d);
        std::sort(entries.begin(), entries.end());
        return entries;
    }

    Result<std::unique_ptr<ReadableFile>> OpenReadable(const std::string& path) override {
        int flags = O_RDONLY;
#ifdef O_CLOEXEC
        flags |= O_CLOEXEC;
#endif
        const int fd = ::open(path.c_str(), flags);
        if (fd < 0) return ErrnoStatus("OpenReadable", errno);
        return std::unique_ptr<ReadableFile>(new PosixReadableFile(fd));
    }

    Result<std::unique_ptr<WritableFile>> OpenAppend(const std::string& path) override {
        int flags = O_WRONLY | O_CREAT | O_APPEND;
#ifdef O_CLOEXEC
        flags |= O_CLOEXEC;
#endif
        const int fd = ::open(path.c_str(), flags, 0644);
        if (fd < 0) return ErrnoStatus("OpenAppend", errno);
        return std::unique_ptr<WritableFile>(new PosixWritableFile(fd));
    }

    Status RenameAtomic(const std::string& from, const std::string& to) override {
        if (::rename(from.c_str(), to.c_str()) != 0) {
            return ErrnoStatus("RenameAtomic", errno);
        }
        return Status::Ok();
    }

    Status RemoveFile(const std::string& path) override {
        if (::unlink(path.c_str()) != 0) {
            if (errno == ENOENT) return Status::Ok(); // Idempotent removal.
            return ErrnoStatus("RemoveFile", errno);
        }
        return Status::Ok();
    }

    Status SyncDir(const std::string& dir) override {
        int flags = O_RDONLY;
#ifdef O_DIRECTORY
        flags |= O_DIRECTORY;
#endif
#ifdef O_CLOEXEC
        flags |= O_CLOEXEC;
#endif
        const int fd = ::open(dir.c_str(), flags);
        if (fd < 0) return ErrnoStatus("SyncDir(open)", errno);
        Status result = Status::Ok();
        while (::fsync(fd) != 0) {
            if (errno == EINTR) continue;
            result = ErrnoStatus("SyncDir(fsync)", errno);
            break;
        }
        if (::close(fd) != 0) {
            if (result.ok()) result = ErrnoStatus("SyncDir(close)", errno);
        }
        return result;
    }

    Result<std::unique_ptr<FileLock>> LockFile(const std::string& path) override {
        int flags = O_RDWR | O_CREAT;
#ifdef O_CLOEXEC
        flags |= O_CLOEXEC;
#endif
        const int fd = ::open(path.c_str(), flags, 0644);
        if (fd < 0) return ErrnoStatus("LockFile(open)", errno);
        while (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
            const int err = errno;
            if (err == EINTR) continue;
            ::close(fd);
            if (err == EWOULDBLOCK || err == EAGAIN) {
                return Status::Busy("LockFile: already locked");
            }
            return ErrnoStatus("LockFile(flock)", err);
        }
        return std::unique_ptr<FileLock>(new PosixFileLock(fd));
    }
};

} // namespace

std::shared_ptr<Vfs> DefaultVfs() {
    return std::make_shared<PosixVfs>();
}

} // namespace bitcask

#endif // !_WIN32
