#include "protocol/parser.hpp"
#include "engine/ledger_engine.hpp"

#include <charconv>
#include <cstdint>
#include <string>
#include <system_error>
#include <vector>

namespace ledger::protocol {

namespace {

bool is_horizontal_space(char ch) noexcept {
    return ch == ' ' || ch == '\t';
}

bool contains_invalid_bytes(std::string_view line) noexcept {
    for (char ch : line) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (u > 0x7Fu || u == 0x7Fu) {
            return true;
        }
        if (u < 0x20u && ch != '\t') {
            return true;
        }
    }
    return false;
}

std::vector<std::string_view> split_tokens(std::string_view line) {
    std::vector<std::string_view> tokens;
    std::size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && is_horizontal_space(line[i])) {
            ++i;
        }
        if (i >= line.size()) {
            break;
        }
        const std::size_t start = i;
        while (i < line.size() && !is_horizontal_space(line[i])) {
            ++i;
        }
        tokens.push_back(line.substr(start, i - start));
    }
    return tokens;
}

std::string to_ascii_upper(std::string_view token) {
    std::string out;
    out.reserve(token.size());
    for (char ch : token) {
        if (ch >= 'a' && ch <= 'z') {
            out.push_back(static_cast<char>(ch - ('a' - 'A')));
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

Result<int64_t> parse_strict_unsigned_int64(std::string_view token, ErrorCode err_code, const char* label) {
    if (token.empty()) {
        return Result<int64_t>::failure(err_code, std::string(label) + " must be a decimal integer");
    }
    for (char ch : token) {
        if (ch < '0' || ch > '9') {
            return Result<int64_t>::failure(
                err_code,
                std::string(label) + " must contain ASCII digits only"
            );
        }
    }

    int64_t value = 0;
    const char* begin = token.data();
    const char* end = token.data() + token.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec == std::errc::result_out_of_range) {
        return Result<int64_t>::failure(err_code, std::string(label) + " exceeds int64 range");
    }
    if (ec != std::errc{} || ptr != end) {
        return Result<int64_t>::failure(err_code, std::string(label) + " is invalid");
    }
    return Result<int64_t>::success(value);
}

Result<int> parse_limit(std::string_view token) {
    auto parsed = parse_strict_unsigned_int64(token, ErrorCode::InvalidLimit, "limit");
    if (!parsed) {
        return Result<int>::failure(parsed.error());
    }
    if (parsed.value() < 1 || parsed.value() > kMaxQueryLimit) {
        return Result<int>::failure(ErrorCode::InvalidLimit, "limit must be between 1 and 500");
    }
    return Result<int>::success(static_cast<int>(parsed.value()));
}

Result<void> validate_account(std::string_view account_id) {
    if (!LedgerEngine::is_valid_account_id(account_id)) {
        return Result<void>::failure(
            ErrorCode::InvalidAccountId,
            "account_id must match ^[A-Za-z0-9_-]{1,32}$"
        );
    }
    return Result<void>::success();
}

}  // namespace

Result<Command> parse_command(std::string_view line) {
    if (contains_invalid_bytes(line)) {
        return Result<Command>::failure(
            ErrorCode::InvalidRequest,
            "request contains non-ASCII or control characters"
        );
    }

    const std::vector<std::string_view> tokens = split_tokens(line);
    if (tokens.empty()) {
        return Result<Command>::failure(ErrorCode::EmptyCommand, "empty command");
    }

    const std::string verb = to_ascii_upper(tokens[0]);

    if (verb == "PING") {
        if (tokens.size() != 1) {
            return Result<Command>::failure(ErrorCode::InvalidSyntax, "usage: PING");
        }
        return Result<Command>::success(PingCommand{});
    }

    if (verb == "CREATE_ACC") {
        if (tokens.size() != 2 && tokens.size() != 3) {
            return Result<Command>::failure(
                ErrorCode::InvalidSyntax,
                "usage: CREATE_ACC <account_id> [initial_balance_minor]"
            );
        }
        if (auto v = validate_account(tokens[1]); !v) {
            return Result<Command>::failure(v.error());
        }
        int64_t initial_balance = 0;
        if (tokens.size() == 3) {
            auto amt = parse_strict_unsigned_int64(tokens[2], ErrorCode::InvalidAmount, "initial_balance");
            if (!amt) {
                return Result<Command>::failure(amt.error());
            }
            initial_balance = amt.value();
        }
        return Result<Command>::success(CreateAccountCommand{std::string(tokens[1]), initial_balance});
    }

    if (verb == "BALANCE") {
        if (tokens.size() != 2) {
            return Result<Command>::failure(ErrorCode::InvalidSyntax, "usage: BALANCE <account_id>");
        }
        if (auto v = validate_account(tokens[1]); !v) {
            return Result<Command>::failure(v.error());
        }
        return Result<Command>::success(BalanceCommand{std::string(tokens[1])});
    }

    if (verb == "TRANSFER") {
        if (tokens.size() != 4) {
            return Result<Command>::failure(
                ErrorCode::InvalidSyntax,
                "usage: TRANSFER <from_account> <to_account> <amount_minor>"
            );
        }
        if (auto v = validate_account(tokens[1]); !v) {
            return Result<Command>::failure(v.error());
        }
        if (auto v = validate_account(tokens[2]); !v) {
            return Result<Command>::failure(v.error());
        }
        if (tokens[1] == tokens[2]) {
            return Result<Command>::failure(
                ErrorCode::SelfTransfer,
                "source and destination accounts must differ"
            );
        }
        auto amt = parse_strict_unsigned_int64(tokens[3], ErrorCode::InvalidAmount, "amount");
        if (!amt) {
            return Result<Command>::failure(amt.error());
        }
        if (amt.value() <= 0) {
            return Result<Command>::failure(ErrorCode::InvalidAmount, "amount must be positive");
        }
        return Result<Command>::success(
            TransferCommand{std::string(tokens[1]), std::string(tokens[2]), amt.value()}
        );
    }

    if (verb == "HISTORY") {
        if (tokens.size() != 2 && tokens.size() != 3) {
            return Result<Command>::failure(
                ErrorCode::InvalidSyntax,
                "usage: HISTORY <account_id> [limit]"
            );
        }
        if (auto v = validate_account(tokens[1]); !v) {
            return Result<Command>::failure(v.error());
        }
        int limit = kDefaultQueryLimit;
        if (tokens.size() == 3) {
            auto parsed_limit = parse_limit(tokens[2]);
            if (!parsed_limit) {
                return Result<Command>::failure(parsed_limit.error());
            }
            limit = parsed_limit.value();
        }
        return Result<Command>::success(HistoryCommand{std::string(tokens[1]), limit});
    }

    if (verb == "VERIFY_LEDGER") {
        if (tokens.size() != 1) {
            return Result<Command>::failure(ErrorCode::InvalidSyntax, "usage: VERIFY_LEDGER");
        }
        return Result<Command>::success(VerifyLedgerCommand{});
    }

    if (verb == "FLAGS") {
        if (tokens.size() != 1 && tokens.size() != 2) {
            return Result<Command>::failure(ErrorCode::InvalidSyntax, "usage: FLAGS [limit]");
        }
        int limit = kDefaultQueryLimit;
        if (tokens.size() == 2) {
            auto parsed_limit = parse_limit(tokens[1]);
            if (!parsed_limit) {
                return Result<Command>::failure(parsed_limit.error());
            }
            limit = parsed_limit.value();
        }
        return Result<Command>::success(FlagsCommand{limit});
    }

    if (verb == "QUIT") {
        if (tokens.size() != 1) {
            return Result<Command>::failure(ErrorCode::InvalidSyntax, "usage: QUIT");
        }
        return Result<Command>::success(QuitCommand{});
    }

    return Result<Command>::failure(ErrorCode::UnknownCommand, "unknown command");
}

}  // namespace ledger::protocol
