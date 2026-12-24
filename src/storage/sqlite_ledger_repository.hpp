#pragma once

#include "common/error.hpp"
#include "storage/ledger_repository.hpp"
#include "storage/sqlite_raii.hpp"

#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <queue>
#include <string>

namespace ledger::storage {

class SqliteLedgerRepository final : public ILedgerRepository {
public:
    static Result<std::unique_ptr<SqliteLedgerRepository>> open(
        const std::string& db_path,
        std::size_t read_pool_size = 4
    );

    ~SqliteLedgerRepository() override = default;

    SqliteLedgerRepository(const SqliteLedgerRepository&) = delete;
    SqliteLedgerRepository& operator=(const SqliteLedgerRepository&) = delete;
    SqliteLedgerRepository(SqliteLedgerRepository&&) = delete;
    SqliteLedgerRepository& operator=(SqliteLedgerRepository&&) = delete;

    Result<std::unique_ptr<IWriteSession>> begin_write_session() override;
    Result<Account> get_account(std::string_view account_id) override;
    Result<std::vector<Transaction>> get_history(std::string_view account_id, int limit) override;
    Result<std::vector<Transaction>> get_flagged_transactions(int limit) override;
    Result<int64_t> for_each_transaction_ordered(
        const std::function<bool(const Transaction&)>& visitor
    ) override;

    bool is_in_memory() const noexcept {
        return in_memory_;
    }

private:
    class ReadConnectionLease;
    class SqliteWriteSession;

    SqliteLedgerRepository(std::string db_path, bool in_memory) noexcept;

    Result<void> initialize(std::size_t read_pool_size);
    Result<void> configure_writer_pragmas();
    Result<void> configure_reader_pragmas(SqliteDb& db) const;
    Result<void> bootstrap_schema();

    SqliteDb* acquire_reader();
    void release_reader(SqliteDb* db);

    std::string db_path_;
    bool in_memory_ = false;

    // Declaration order guarantees read_pool_ connections close before writer_db_ closes (clean WAL checkpoint).
    SqliteDb writer_db_;

    std::mutex in_memory_mutex_;

    std::mutex read_pool_mutex_;
    std::condition_variable read_pool_cv_;
    std::vector<SqliteDb> read_connections_;
    std::queue<SqliteDb*> available_readers_;
};

}  // namespace ledger::storage
