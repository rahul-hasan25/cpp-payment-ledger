#pragma once

#include "common/error.hpp"
#include "common/types.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ledger::storage {

class IWriteSession {
public:
    virtual ~IWriteSession() = default;

    virtual Result<void> insert_account(
        std::string_view account_id,
        int64_t balance_minor,
        int64_t created_at_ms
    ) = 0;

    virtual Result<Account> get_account(std::string_view account_id) = 0;

    virtual Result<void> update_account_balance(
        std::string_view account_id,
        int64_t new_balance_minor
    ) = 0;

    virtual Result<int64_t> count_recent_outgoing_transfers(
        std::string_view from_account,
        int64_t since_epoch_ms
    ) = 0;

    virtual Result<int64_t> next_transaction_id() = 0;

    virtual Result<std::string> latest_transaction_hash() = 0;

    virtual Result<Transaction> insert_transaction(const NewTransaction& tx) = 0;

    virtual Result<void> commit() = 0;

    virtual void rollback() noexcept = 0;
};

class ILedgerRepository {
public:
    virtual ~ILedgerRepository() = default;

    // Starts a BEGIN IMMEDIATE write transaction. Uncommitted sessions auto-rollback on destruction.
    // Callers must serialize concurrent write sessions for file-backed DBs via writer_mutex_.
    // In ":memory:" single-connection fallback mode, do not invoke read methods while a session is open.
    virtual Result<std::unique_ptr<IWriteSession>> begin_write_session() = 0;

    virtual Result<Account> get_account(std::string_view account_id) = 0;

    virtual Result<std::vector<Transaction>> get_history(
        std::string_view account_id,
        int limit
    ) = 0;

    virtual Result<std::vector<Transaction>> get_flagged_transactions(int limit) = 0;

    // Streams all committed transactions ordered by ascending id inside a consistent read snapshot.
    // Stops early if visitor returns false. Returns the number of rows visited.
    virtual Result<int64_t> for_each_transaction_ordered(
        const std::function<bool(const Transaction&)>& visitor
    ) = 0;
};

}  // namespace ledger::storage
