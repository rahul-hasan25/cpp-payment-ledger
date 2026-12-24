#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace ledger {

enum class ErrorCode {
    EmptyCommand,
    UnknownCommand,
    InvalidSyntax,
    InvalidRequest,
    LineTooLong,
    InvalidAccountId,
    InvalidAmount,
    InvalidLimit,
    SelfTransfer,
    AccountExists,
    AccountNotFound,
    InsufficientFunds,
    AmountOverflow,
    ServerBusy,
    DbBusy,
    InternalError,
};

inline constexpr std::string_view to_string(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::EmptyCommand:
            return "EMPTY_COMMAND";
        case ErrorCode::UnknownCommand:
            return "UNKNOWN_COMMAND";
        case ErrorCode::InvalidSyntax:
            return "INVALID_SYNTAX";
        case ErrorCode::InvalidRequest:
            return "INVALID_REQUEST";
        case ErrorCode::LineTooLong:
            return "LINE_TOO_LONG";
        case ErrorCode::InvalidAccountId:
            return "INVALID_ACCOUNT_ID";
        case ErrorCode::InvalidAmount:
            return "INVALID_AMOUNT";
        case ErrorCode::InvalidLimit:
            return "INVALID_LIMIT";
        case ErrorCode::SelfTransfer:
            return "SELF_TRANSFER";
        case ErrorCode::AccountExists:
            return "ACCOUNT_EXISTS";
        case ErrorCode::AccountNotFound:
            return "ACCOUNT_NOT_FOUND";
        case ErrorCode::InsufficientFunds:
            return "INSUFFICIENT_FUNDS";
        case ErrorCode::AmountOverflow:
            return "AMOUNT_OVERFLOW";
        case ErrorCode::ServerBusy:
            return "SERVER_BUSY";
        case ErrorCode::DbBusy:
            return "DB_BUSY";
        case ErrorCode::InternalError:
            return "INTERNAL_ERROR";
    }
    return "INTERNAL_ERROR";
}

struct Error {
    ErrorCode code = ErrorCode::InternalError;
    std::string message;
};

template <typename T>
class Result {
public:
    static Result success(T value) {
        return Result(std::move(value));
    }

    static Result failure(ErrorCode code, std::string message) {
        return Result(Error{code, std::move(message)});
    }

    static Result failure(Error error) {
        return Result(std::move(error));
    }

    bool ok() const noexcept {
        return std::holds_alternative<T>(state_);
    }

    explicit operator bool() const noexcept {
        return ok();
    }

    T& value() & {
        return std::get<T>(state_);
    }

    const T& value() const& {
        return std::get<T>(state_);
    }

    T&& value() && {
        return std::get<T>(std::move(state_));
    }

    const Error& error() const& {
        return std::get<Error>(state_);
    }

    Error&& error() && {
        return std::get<Error>(std::move(state_));
    }

private:
    explicit Result(T value) : state_(std::move(value)) {}
    explicit Result(Error error) : state_(std::move(error)) {}

    std::variant<T, Error> state_;
};

template <>
class Result<void> {
public:
    static Result success() {
        return Result(std::monostate{});
    }

    static Result failure(ErrorCode code, std::string message) {
        return Result(Error{code, std::move(message)});
    }

    static Result failure(Error error) {
        return Result(std::move(error));
    }

    bool ok() const noexcept {
        return std::holds_alternative<std::monostate>(state_);
    }

    explicit operator bool() const noexcept {
        return ok();
    }

    const Error& error() const& {
        return std::get<Error>(state_);
    }

    Error&& error() && {
        return std::get<Error>(std::move(state_));
    }

private:
    explicit Result(std::monostate) : state_(std::monostate{}) {}
    explicit Result(Error error) : state_(std::move(error)) {}

    std::variant<std::monostate, Error> state_;
};

}  // namespace ledger
