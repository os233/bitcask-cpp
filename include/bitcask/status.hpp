#pragma once

#include <cassert>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace bitcask {

enum class StatusCode : uint8_t {
    kOk = 0,
    kNotFound,
    kInvalidArgument,
    kCorruption,
    kTruncated,
    kIoError,
    kBusy,
    kNotSupported,
};

class [[nodiscard]] Status {
public:
    Status() = default;
    Status(StatusCode code, std::string message)
        : code_(code), message_(std::move(message)) {}

    static Status Ok() { return Status(); }
    static Status NotFound(std::string msg) { return Status(StatusCode::kNotFound, std::move(msg)); }
    static Status InvalidArgument(std::string msg) { return Status(StatusCode::kInvalidArgument, std::move(msg)); }
    static Status Corruption(std::string msg) { return Status(StatusCode::kCorruption, std::move(msg)); }
    static Status Truncated(std::string msg) { return Status(StatusCode::kTruncated, std::move(msg)); }
    static Status IoError(std::string msg) { return Status(StatusCode::kIoError, std::move(msg)); }
    static Status Busy(std::string msg) { return Status(StatusCode::kBusy, std::move(msg)); }
    static Status NotSupported(std::string msg) { return Status(StatusCode::kNotSupported, std::move(msg)); }

    [[nodiscard]] bool ok() const noexcept { return code_ == StatusCode::kOk; }
    [[nodiscard]] StatusCode code() const noexcept { return code_; }
    [[nodiscard]] std::string_view message() const noexcept { return message_; }

    [[nodiscard]] std::string ToString() const {
        if (ok()) return "OK";
        return std::string(CodeName(code_)) + ": " + message_;
    }

private:
    static std::string_view CodeName(StatusCode code) noexcept {
        switch (code) {
            case StatusCode::kOk: return "OK";
            case StatusCode::kNotFound: return "NotFound";
            case StatusCode::kInvalidArgument: return "InvalidArgument";
            case StatusCode::kCorruption: return "Corruption";
            case StatusCode::kTruncated: return "Truncated";
            case StatusCode::kIoError: return "IoError";
            case StatusCode::kBusy: return "Busy";
            case StatusCode::kNotSupported: return "NotSupported";
        }
        return "Unknown";
    }

    StatusCode code_ = StatusCode::kOk;
    std::string message_;
};

template <typename T>
class [[nodiscard]] Result {
public:
    Result(T value) : status_(Status::Ok()), value_(std::move(value)) {}

    Result(Status status) : status_(std::move(status)) {
        assert(!status_.ok() && "Result error constructor requires non-OK Status");
        if (status_.ok()) {
            status_ = Status::InvalidArgument("Result constructed with OK status without value");
        }
    }

    [[nodiscard]] bool ok() const noexcept { return status_.ok(); }
    [[nodiscard]] const Status& status() const noexcept { return status_; }

    T& value() & {
        assert(ok());
        return *value_;
    }
    const T& value() const& {
        assert(ok());
        return *value_;
    }
    T&& value() && {
        assert(ok());
        return std::move(*value_);
    }

private:
    Status status_;
    std::optional<T> value_;
};

} // namespace bitcask
