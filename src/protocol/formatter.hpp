#pragma once

#include "common/error.hpp"
#include "common/types.hpp"
#include "engine/ledger_engine.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace ledger::protocol {

std::string format_ping();
std::string format_quit();
std::string format_create_account(const CreateAccountResult& result);
std::string format_balance(const Account& account);
std::string format_transfer(const TransferResult& result);
std::string format_tx_line(const Transaction& tx);
std::string format_history(std::string_view account_id, const std::vector<Transaction>& rows);
std::string format_flags(const std::vector<Transaction>& rows);
std::string format_verify_ledger(const VerifyResult& result);
std::string format_error(const Error& error);

}  // namespace ledger::protocol
