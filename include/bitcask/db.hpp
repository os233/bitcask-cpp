#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "bitcask/options.hpp"
#include "bitcask/status.hpp"
#include "bitcask/vfs.hpp"

namespace bitcask {

struct Stats {
    uint64_t live_keys = 0;
    uint64_t live_bytes = 0;
    uint64_t total_disk_bytes = 0;
    uint64_t segment_count = 0;
};

class DB {
public:
    static Result<std::unique_ptr<DB>> Open(const std::string& dir,
                                            Options opts = {},
                                            std::shared_ptr<Vfs> vfs = DefaultVfs());
    ~DB();

    DB(const DB&) = delete;
    DB& operator=(const DB&) = delete;

    Status Put(std::string_view key, std::string_view value);
    Result<std::optional<std::string>> Get(std::string_view key) const;
    Status Delete(std::string_view key);
    Status Sync();
    Status Compact();
    Stats GetStats() const;

private:
    struct Impl;
    explicit DB(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace bitcask
