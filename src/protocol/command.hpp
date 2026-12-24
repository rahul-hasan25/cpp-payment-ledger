#pragma once

#include "common/types.hpp"

#include <cstdint>
#include <string>
#include <variant>

namespace ledger::protocol {

struct PingCommand {};

struct CreateAccountCommand {
    std::string account_id;
    int64_t initial_balance_minor = 0;
};

struct BalanceCommand {
    std::string account_id;
};

struct TransferCommand {
    std::string from_account;
    std::string to_account;
    int64_t amount_minor = 0;
};

struct HistoryCommand {
    std::string account_id;
    int limit = kDefaultQueryLimit;
};

struct VerifyLedgerCommand {};

struct FlagsCommand {
    int limit = kDefaultQueryLimit;
};

struct QuitCommand {};

using Command = std::variant<
    PingCommand,
    CreateAccountCommand,
    BalanceCommand,
    TransferCommand,
    HistoryCommand,
    VerifyLedgerCommand,
    FlagsCommand,
    QuitCommand
>;

struct DispatchResult {
    std::string wire_response;
    bool close_connection = false;
};

}  // namespace ledger::protocol
