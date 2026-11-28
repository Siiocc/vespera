#pragma once
// Vespera - Result<T> / Result<void>: a lightweight C++20 replacement for
// std::expected (C++23). Core interfaces never throw across module borders;
// they report failures through Result instead.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace vespera {

enum class ErrorCode : uint32_t {
    Ok = 0,
    InvalidArgument,
    AccessDenied,
    NotFound,
    OutOfBounds,
    NullPointerDereference,
    HookInstallFailed,
    HookAlreadyActive,
    NetNotInitialized,
    NetSendFailed,
    NetPeerNotFound,
    ScriptLoadFailed,
    ScriptRuntimeError,
    Timeout,
    InternalError
};

[[nodiscard]] constexpr std::string_view to_string(ErrorCode code) noexcept {
    switch (code) {
    case ErrorCode::Ok: return "Ok";
    case ErrorCode::InvalidArgument: return "InvalidArgument";
    case ErrorCode::AccessDenied: return "AccessDenied";
    case ErrorCode::NotFound: return "NotFound";
    case ErrorCode::OutOfBounds: return "OutOfBounds";
    case ErrorCode::NullPointerDereference: return "NullPointerDereference";
    case ErrorCode::HookInstallFailed: return "HookInstallFailed";
    case ErrorCode::HookAlreadyActive: return "HookAlreadyActive";
    case ErrorCode::NetNotInitialized: return "NetNotInitialized";
    case ErrorCode::NetSendFailed: return "NetSendFailed";
    case ErrorCode::NetPeerNotFound: return "NetPeerNotFound";
    case ErrorCode::ScriptLoadFailed: return "ScriptLoadFailed";
    case ErrorCode::ScriptRuntimeError: return "ScriptRuntimeError";
    case ErrorCode::Timeout: return "Timeout";
    case ErrorCode::InternalError: return "InternalError";
    }
    return "Unknown";
}

struct Error {
    ErrorCode code{ErrorCode::InternalError};
    std::string message;
};

template <typename T>
class [[nodiscard]] Result {
    static_assert(!std::is_same_v<std::remove_cvref_t<T>, Error>, "Result<Error> is not allowed");
    static_assert(!std::is_reference_v<T>, "Result<T&> is not supported; use a pointer");

public:
    using value_type = T;

    Result(T value) : storage_(std::in_place_index<0>, std::move(value)) {}
    Result(Error err) : storage_(std::in_place_index<1>, std::move(err)) {}

    [[nodiscard]] bool has_value() const noexcept { return storage_.index() == 0; }
    [[nodiscard]] explicit operator bool() const noexcept { return has_value(); }

    // Precondition: has_value(). Accessing the wrong alternative is a programming error.
    [[nodiscard]] T& value() & { return std::get<0>(storage_); }
    [[nodiscard]] const T& value() const& { return std::get<0>(storage_); }
    [[nodiscard]] T&& value() && { return std::get<0>(std::move(storage_)); }

    // Precondition: !has_value().
    [[nodiscard]] const Error& error() const& { return std::get<1>(storage_); }
    [[nodiscard]] Error&& error() && { return std::get<1>(std::move(storage_)); }

    [[nodiscard]] T* operator->() noexcept { return std::get_if<0>(&storage_); }
    [[nodiscard]] const T* operator->() const noexcept { return std::get_if<0>(&storage_); }
    [[nodiscard]] T& operator*() & { return value(); }
    [[nodiscard]] const T& operator*() const& { return value(); }

    template <typename U>
    [[nodiscard]] T value_or(U&& fallback) const& {
        return has_value() ? std::get<0>(storage_) : static_cast<T>(std::forward<U>(fallback));
    }

    [[nodiscard]] ErrorCode code() const noexcept {
        const Error* e = std::get_if<1>(&storage_);
        return e ? e->code : ErrorCode::Ok;
    }

private:
    std::variant<T, Error> storage_;
};

template <>
class [[nodiscard]] Result<void> {
public:
    using value_type = void;

    // Success holds no Error object at all, so the success path never
    // constructs a std::string (keeps hot paths allocation-free, including
    // under MSVC debug iterator instrumentation).
    Result() noexcept = default;
    Result(Error err) : error_(std::move(err)) {}

    [[nodiscard]] bool has_value() const noexcept { return !error_.has_value(); }
    [[nodiscard]] explicit operator bool() const noexcept { return has_value(); }
    // Precondition: !has_value().
    [[nodiscard]] const Error& error() const& { return *error_; }
    [[nodiscard]] Error&& error() && { return std::move(*error_); }
    [[nodiscard]] ErrorCode code() const noexcept { return error_ ? error_->code : ErrorCode::Ok; }

private:
    std::optional<Error> error_;
};

[[nodiscard]] inline Error make_error(ErrorCode code, std::string msg) {
    return Error{code, std::move(msg)};
}

// Convenience for success of Result<void>.
[[nodiscard]] inline Result<void> ok() noexcept { return Result<void>{}; }

} // namespace vespera
