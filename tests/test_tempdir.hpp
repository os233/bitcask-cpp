#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <string>
#include <system_error>

namespace bitcask::test {

// RAII unique temporary directory. Only removes the directory it created.
class TempDir {
public:
    explicit TempDir(const std::string& prefix = "bitcask_test") {
        static std::atomic<uint64_t> counter{0};
        const uint64_t stamp = static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        std::error_code ec;
        for (int attempt = 0; attempt < 100; ++attempt) {
            const uint64_t seq = counter.fetch_add(1);
            const std::string name = prefix + "_" + std::to_string(stamp) + "_" + std::to_string(seq);
            std::filesystem::path candidate = std::filesystem::temp_directory_path(ec) / name;
            if (ec) break;
            if (std::filesystem::create_directory(candidate, ec)) {
                path_ = std::move(candidate);
                break;
            }
            ec.clear();
        }
        if (path_.empty()) {
            path_ = std::filesystem::temp_directory_path(ec) / (prefix + "_fallback");
            std::filesystem::create_directories(path_, ec);
        }
        path_str_ = PathToUtf8(path_);
    }

    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    const std::string& path() const { return path_str_; }
    const std::filesystem::path& fs_path() const { return path_; }

    std::string Child(const std::string& name) const {
        return path_str_ + "/" + name;
    }

    static std::string PathToUtf8(const std::filesystem::path& p) {
#if defined(_WIN32)
        const std::u8string u8 = p.u8string();
        return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
#else
        return p.string();
#endif
    }

private:
    std::filesystem::path path_;
    std::string path_str_;
};

} // namespace bitcask::test
