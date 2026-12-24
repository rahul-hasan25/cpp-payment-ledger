#include "storage/sqlite_ledger_repository.hpp"

#include <algorithm>
#include <utility>

namespace ledger::storage {

namespace {

constexpr const char* kSchemaSql = R"sql(
CREATE TABLE IF NOT EXISTS accounts (
    account_id     TEXT    PRIMARY KEY CHECK (length(account_id) BETWEEN 1 AND 32),
    balance_minor  INTEGER NOT NULL    CHECK (balance_minor >= 0),
    created_at_ms  INTEGER NOT NULL
) STRICT;

CREATE TABLE IF NOT EXISTS transactions (
    id             INTEGER PRIMARY KEY AUTOINCREMENT,
    prev_hash      TEXT    NOT NULL CHECK (prev_hash = 'GENESIS' OR length(prev_hash) = 64),
    curr_hash      TEXT    NOT NULL UNIQUE CHECK (length(curr_hash) = 64),
    tx_type        TEXT    NOT NULL CHECK (tx_type IN ('OPENING', 'TRANSFER')),
    from_account   TEXT    NULL     REFERENCES accounts(account_id),
    to_account     TEXT    NOT NULL REFERENCES accounts(account_id),
    amount_minor   INTEGER NOT NULL CHECK (amount_minor > 0),
    status         TEXT    NOT NULL CHECK (status IN ('CLEARED', 'FLAGGED')),
    flag_reason    TEXT    NULL,
    created_at_ms  INTEGER NOT NULL,
    CHECK (
        (tx_type = 'OPENING'  AND from_account IS NULL) OR
        (tx_type = 'TRANSFER' AND from_account IS NOT NULL AND from_account <> to_account)
    ),
    CHECK (
        (status = 'CLEARED' AND flag_reason IS NULL) OR
        (status = 'FLAGGED' AND flag_reason IS NOT NULL AND length(flag_reason) > 0)
    )
) STRICT;

CREATE INDEX IF NOT EXISTS idx_tx_from_id
    ON transactions (from_account, id DESC)
    WHERE from_account IS NOT NULL;

CREATE INDEX IF NOT EXISTS idx_tx_to_id
    ON transactions (to_account, id DESC);

CREATE INDEX IF NOT EXISTS idx_tx_velocity
    ON transactions (from_account, tx_type, created_at_ms)
    WHERE tx_type = 'TRANSFER';

CREATE INDEX IF NOT EXISTS idx_tx_flagged_id
    ON transactions (id DESC)
    WHERE status = 'FLAGGED';
)sql";

constexpr std::string_view kSqlInsertAccount =
    "INSERT INTO accounts (account_id, balance_minor, created_at_ms) VALUES (?1, ?2, ?3);";

constexpr std::string_view kSqlSelectAccount =
    "SELECT account_id, balance_minor, created_at_ms FROM accounts WHERE account_id = ?1;";

constexpr std::string_view kSqlAccountExists =
    "SELECT 1 FROM accounts WHERE account_id = ?1;";

constexpr std::string_view kSqlUpdateBalance =
    "UPDATE accounts SET balance_minor = ?1 WHERE account_id = ?2;";

constexpr std::string_view kSqlCountVelocity =
    "SELECT COUNT(*) FROM transactions "
    "WHERE from_account = ?1 AND tx_type = 'TRANSFER' AND created_at_ms >= ?2;";

constexpr std::string_view kSqlNextTxId =
    "SELECT seq FROM sqlite_sequence WHERE name = 'transactions';";

constexpr std::string_view kSqlLatestHash =
    "SELECT curr_hash FROM transactions ORDER BY id DESC LIMIT 1;";

constexpr std::string_view kSqlInsertTx =
    "INSERT INTO transactions "
    "(prev_hash, curr_hash, tx_type, from_account, to_account, amount_minor, status, flag_reason, created_at_ms) "
    "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9);";

constexpr std::string_view kSqlHistory =
    "SELECT id, prev_hash, curr_hash, tx_type, from_account, to_account, amount_minor, status, flag_reason, created_at_ms "
    "FROM ("
    "  SELECT id, prev_hash, curr_hash, tx_type, from_account, to_account, amount_minor, status, flag_reason, created_at_ms "
    "  FROM transactions WHERE from_account = ?1 "
    "  UNION "
    "  SELECT id, prev_hash, curr_hash, tx_type, from_account, to_account, amount_minor, status, flag_reason, created_at_ms "
    "  FROM transactions WHERE to_account = ?1"
    ") "
    "ORDER BY id DESC LIMIT ?2;";

constexpr std::string_view kSqlFlags =
    "SELECT id, prev_hash, curr_hash, tx_type, from_account, to_account, amount_minor, status, flag_reason, created_at_ms "
    "FROM transactions WHERE status = 'FLAGGED' ORDER BY id DESC LIMIT ?1;";

constexpr std::string_view kSqlAllOrdered =
    "SELECT id, prev_hash, curr_hash, tx_type, from_account, to_account, amount_minor, status, flag_reason, created_at_ms "
    "FROM transactions ORDER BY id ASC;";

bool is_in_memory_db_path(const std::string& path) noexcept {
    return path == ":memory:" || path.rfind("file::memory:", 0) == 0;
}

Result<Account> read_account_from_db(sqlite3* db, std::string_view account_id) {
    auto stmt_res = SqliteStmt::prepare(db, kSqlSelectAccount);
    if (!stmt_res) {
        return Result<Account>::failure(stmt_res.error());
    }
    SqliteStmt& stmt = stmt_res.value();
    if (const int rc = stmt.bind_text(1, account_id); rc != SQLITE_OK) {
        return Result<Account>::failure(make_sqlite_error(rc, db, "bind account_id"));
    }

    const int rc = stmt.step();
    if (rc == SQLITE_DONE) {
        return Result<Account>::failure(ErrorCode::AccountNotFound, "account not found");
    }
    if (rc != SQLITE_ROW) {
        return Result<Account>::failure(make_sqlite_error(rc, db, "step select account"));
    }

    Account account;
    account.account_id = stmt.column_text(0);
    account.balance_minor = stmt.column_int64(1);
    account.created_at_ms = stmt.column_int64(2);
    return Result<Account>::success(std::move(account));
}

Result<bool> account_exists_in_db(sqlite3* db, std::string_view account_id) {
    auto stmt_res = SqliteStmt::prepare(db, kSqlAccountExists);
    if (!stmt_res) {
        return Result<bool>::failure(stmt_res.error());
    }
    SqliteStmt& stmt = stmt_res.value();
    if (const int rc = stmt.bind_text(1, account_id); rc != SQLITE_OK) {
        return Result<bool>::failure(make_sqlite_error(rc, db, "bind account_id"));
    }
    const int rc = stmt.step();
    if (rc == SQLITE_ROW) {
        return Result<bool>::success(true);
    }
    if (rc == SQLITE_DONE) {
        return Result<bool>::success(false);
    }
    return Result<bool>::failure(make_sqlite_error(rc, db, "step account exists"));
}

Result<Transaction> decode_transaction(const SqliteStmt& stmt) {
    Transaction tx;
    tx.id = stmt.column_int64(0);
    tx.prev_hash = stmt.column_text(1);
    tx.curr_hash = stmt.column_text(2);

    const std::string type_text = stmt.column_text(3);
    const auto parsed_type = parse_tx_type(type_text);
    if (!parsed_type) {
        return Result<Transaction>::failure(ErrorCode::InternalError, "invalid tx_type in DB: " + type_text);
    }
    tx.type = *parsed_type;
    tx.from_account = stmt.column_optional_text(4);
    tx.to_account = stmt.column_text(5);
    tx.amount_minor = stmt.column_int64(6);

    const std::string status_text = stmt.column_text(7);
    const auto parsed_status = parse_tx_status(status_text);
    if (!parsed_status) {
        return Result<Transaction>::failure(ErrorCode::InternalError, "invalid tx status in DB: " + status_text);
    }
    tx.status = *parsed_status;
    tx.flag_reason = stmt.column_optional_text(8);
    tx.created_at_ms = stmt.column_int64(9);
    return Result<Transaction>::success(std::move(tx));
}

Result<std::vector<Transaction>> get_history_from_db(sqlite3* db, std::string_view account_id, int limit) {
    auto tx_res = SqliteTx::begin_deferred(db);
    if (!tx_res) {
        return Result<std::vector<Transaction>>::failure(tx_res.error());
    }

    auto exists_res = account_exists_in_db(db, account_id);
    if (!exists_res) {
        return Result<std::vector<Transaction>>::failure(exists_res.error());
    }
    if (!exists_res.value()) {
        return Result<std::vector<Transaction>>::failure(ErrorCode::AccountNotFound, "account not found");
    }

    auto stmt_res = SqliteStmt::prepare(db, kSqlHistory);
    if (!stmt_res) {
        return Result<std::vector<Transaction>>::failure(stmt_res.error());
    }
    SqliteStmt& stmt = stmt_res.value();
    if (const int rc = stmt.bind_text(1, account_id); rc != SQLITE_OK) {
        return Result<std::vector<Transaction>>::failure(make_sqlite_error(rc, db, "bind history account"));
    }
    if (const int rc = stmt.bind_int(2, limit); rc != SQLITE_OK) {
        return Result<std::vector<Transaction>>::failure(make_sqlite_error(rc, db, "bind history limit"));
    }

    std::vector<Transaction> rows;
    while (true) {
        const int rc = stmt.step();
        if (rc == SQLITE_DONE) {
            break;
        }
        if (rc != SQLITE_ROW) {
            return Result<std::vector<Transaction>>::failure(make_sqlite_error(rc, db, "step history"));
        }
        auto row_res = decode_transaction(stmt);
        if (!row_res) {
            return Result<std::vector<Transaction>>::failure(row_res.error());
        }
        rows.push_back(std::move(row_res.value()));
    }

    auto commit_res = tx_res.value().commit();
    if (!commit_res) {
        return Result<std::vector<Transaction>>::failure(commit_res.error());
    }
    return Result<std::vector<Transaction>>::success(std::move(rows));
}

Result<std::vector<Transaction>> get_flagged_from_db(sqlite3* db, int limit) {
    auto stmt_res = SqliteStmt::prepare(db, kSqlFlags);
    if (!stmt_res) {
        return Result<std::vector<Transaction>>::failure(stmt_res.error());
    }
    SqliteStmt& stmt = stmt_res.value();
    if (const int rc = stmt.bind_int(1, limit); rc != SQLITE_OK) {
        return Result<std::vector<Transaction>>::failure(make_sqlite_error(rc, db, "bind flags limit"));
    }

    std::vector<Transaction> rows;
    while (true) {
        const int rc = stmt.step();
        if (rc == SQLITE_DONE) {
            break;
        }
        if (rc != SQLITE_ROW) {
            return Result<std::vector<Transaction>>::failure(make_sqlite_error(rc, db, "step flags"));
        }
        auto row_res = decode_transaction(stmt);
        if (!row_res) {
            return Result<std::vector<Transaction>>::failure(row_res.error());
        }
        rows.push_back(std::move(row_res.value()));
    }
    return Result<std::vector<Transaction>>::success(std::move(rows));
}

Result<int64_t> for_each_ordered_from_db(
    sqlite3* db,
    const std::function<bool(const Transaction&)>& visitor
) {
    auto tx_res = SqliteTx::begin_deferred(db);
    if (!tx_res) {
        return Result<int64_t>::failure(tx_res.error());
    }

    auto stmt_res = SqliteStmt::prepare(db, kSqlAllOrdered);
    if (!stmt_res) {
        return Result<int64_t>::failure(stmt_res.error());
    }
    SqliteStmt& stmt = stmt_res.value();

    int64_t visited = 0;
    while (true) {
        const int rc = stmt.step();
        if (rc == SQLITE_DONE) {
            break;
        }
        if (rc != SQLITE_ROW) {
            return Result<int64_t>::failure(make_sqlite_error(rc, db, "step ordered scan"));
        }
        auto row_res = decode_transaction(stmt);
        if (!row_res) {
            return Result<int64_t>::failure(row_res.error());
        }
        ++visited;
        if (!visitor(row_res.value())) {
            break;
        }
    }

    auto commit_res = tx_res.value().commit();
    if (!commit_res) {
        return Result<int64_t>::failure(commit_res.error());
    }
    return Result<int64_t>::success(visited);
}

}  // namespace

class SqliteLedgerRepository::ReadConnectionLease {
public:
    ReadConnectionLease(SqliteLedgerRepository& repo, bool in_memory)
        : repo_(repo), in_memory_(in_memory) {
        if (in_memory_) {
            in_memory_lock_ = std::unique_lock<std::mutex>(repo_.in_memory_mutex_);
            db_ = repo_.writer_db_.get();
        } else {
            SqliteDb* leased = repo_.acquire_reader();
            db_ = leased->get();
            pooled_ = leased;
        }
    }

    ~ReadConnectionLease() {
        if (!in_memory_ && pooled_ != nullptr) {
            repo_.release_reader(pooled_);
        }
    }

    ReadConnectionLease(const ReadConnectionLease&) = delete;
    ReadConnectionLease& operator=(const ReadConnectionLease&) = delete;

    sqlite3* get() const noexcept {
        return db_;
    }

private:
    SqliteLedgerRepository& repo_;
    bool in_memory_ = false;
    std::unique_lock<std::mutex> in_memory_lock_;
    SqliteDb* pooled_ = nullptr;
    sqlite3* db_ = nullptr;
};

class SqliteLedgerRepository::SqliteWriteSession final : public IWriteSession {
public:
    SqliteWriteSession(sqlite3* db, SqliteTx tx, std::unique_lock<std::mutex> in_memory_lock) noexcept
        : db_(db), tx_(std::move(tx)), in_memory_lock_(std::move(in_memory_lock)) {}

    ~SqliteWriteSession() override = default;

    Result<void> insert_account(
        std::string_view account_id,
        int64_t balance_minor,
        int64_t created_at_ms
    ) override {
        auto stmt_res = SqliteStmt::prepare(db_, kSqlInsertAccount);
        if (!stmt_res) {
            return Result<void>::failure(stmt_res.error());
        }
        SqliteStmt& stmt = stmt_res.value();
        if (const int rc = stmt.bind_text(1, account_id); rc != SQLITE_OK) {
            return Result<void>::failure(make_sqlite_error(rc, db_, "bind insert account_id"));
        }
        if (const int rc = stmt.bind_int64(2, balance_minor); rc != SQLITE_OK) {
            return Result<void>::failure(make_sqlite_error(rc, db_, "bind insert balance_minor"));
        }
        if (const int rc = stmt.bind_int64(3, created_at_ms); rc != SQLITE_OK) {
            return Result<void>::failure(make_sqlite_error(rc, db_, "bind insert created_at_ms"));
        }

        const int rc = stmt.step();
        if (rc != SQLITE_DONE) {
            const int ext = sqlite3_extended_errcode(db_);
            if (ext == SQLITE_CONSTRAINT_PRIMARYKEY || ext == SQLITE_CONSTRAINT_UNIQUE) {
                return Result<void>::failure(ErrorCode::AccountExists, "account already exists");
            }
            return Result<void>::failure(make_sqlite_error(rc, db_, "step insert account"));
        }
        return Result<void>::success();
    }

    Result<Account> get_account(std::string_view account_id) override {
        return read_account_from_db(db_, account_id);
    }

    Result<void> update_account_balance(std::string_view account_id, int64_t new_balance_minor) override {
        auto stmt_res = SqliteStmt::prepare(db_, kSqlUpdateBalance);
        if (!stmt_res) {
            return Result<void>::failure(stmt_res.error());
        }
        SqliteStmt& stmt = stmt_res.value();
        if (const int rc = stmt.bind_int64(1, new_balance_minor); rc != SQLITE_OK) {
            return Result<void>::failure(make_sqlite_error(rc, db_, "bind update balance"));
        }
        if (const int rc = stmt.bind_text(2, account_id); rc != SQLITE_OK) {
            return Result<void>::failure(make_sqlite_error(rc, db_, "bind update account_id"));
        }
        const int rc = stmt.step();
        if (rc != SQLITE_DONE) {
            return Result<void>::failure(make_sqlite_error(rc, db_, "step update balance"));
        }
        if (sqlite3_changes(db_) != 1) {
            return Result<void>::failure(ErrorCode::AccountNotFound, "account not found for balance update");
        }
        return Result<void>::success();
    }

    Result<int64_t> count_recent_outgoing_transfers(
        std::string_view from_account,
        int64_t since_epoch_ms
    ) override {
        auto stmt_res = SqliteStmt::prepare(db_, kSqlCountVelocity);
        if (!stmt_res) {
            return Result<int64_t>::failure(stmt_res.error());
        }
        SqliteStmt& stmt = stmt_res.value();
        if (const int rc = stmt.bind_text(1, from_account); rc != SQLITE_OK) {
            return Result<int64_t>::failure(make_sqlite_error(rc, db_, "bind velocity from_account"));
        }
        if (const int rc = stmt.bind_int64(2, since_epoch_ms); rc != SQLITE_OK) {
            return Result<int64_t>::failure(make_sqlite_error(rc, db_, "bind velocity since_epoch_ms"));
        }
        const int rc = stmt.step();
        if (rc != SQLITE_ROW) {
            return Result<int64_t>::failure(make_sqlite_error(rc, db_, "step count velocity"));
        }
        return Result<int64_t>::success(stmt.column_int64(0));
    }

    Result<int64_t> next_transaction_id() override {
        auto stmt_res = SqliteStmt::prepare(db_, kSqlNextTxId);
        if (!stmt_res) {
            return Result<int64_t>::failure(stmt_res.error());
        }
        SqliteStmt& stmt = stmt_res.value();
        const int rc = stmt.step();
        if (rc == SQLITE_DONE) {
            return Result<int64_t>::success(1);
        }
        if (rc != SQLITE_ROW) {
            return Result<int64_t>::failure(make_sqlite_error(rc, db_, "step next_transaction_id"));
        }
        return Result<int64_t>::success(stmt.column_int64(0) + 1);
    }

    Result<std::string> latest_transaction_hash() override {
        auto stmt_res = SqliteStmt::prepare(db_, kSqlLatestHash);
        if (!stmt_res) {
            return Result<std::string>::failure(stmt_res.error());
        }
        SqliteStmt& stmt = stmt_res.value();
        const int rc = stmt.step();
        if (rc == SQLITE_DONE) {
            return Result<std::string>::success(std::string(kGenesisHash));
        }
        if (rc != SQLITE_ROW) {
            return Result<std::string>::failure(make_sqlite_error(rc, db_, "step latest_transaction_hash"));
        }
        return Result<std::string>::success(stmt.column_text(0));
    }

    Result<Transaction> insert_transaction(const NewTransaction& tx) override {
        auto stmt_res = SqliteStmt::prepare(db_, kSqlInsertTx);
        if (!stmt_res) {
            return Result<Transaction>::failure(stmt_res.error());
        }
        SqliteStmt& stmt = stmt_res.value();
        if (const int rc = stmt.bind_text(1, tx.prev_hash); rc != SQLITE_OK) {
            return Result<Transaction>::failure(make_sqlite_error(rc, db_, "bind prev_hash"));
        }
        if (const int rc = stmt.bind_text(2, tx.curr_hash); rc != SQLITE_OK) {
            return Result<Transaction>::failure(make_sqlite_error(rc, db_, "bind curr_hash"));
        }
        if (const int rc = stmt.bind_text(3, to_string(tx.type)); rc != SQLITE_OK) {
            return Result<Transaction>::failure(make_sqlite_error(rc, db_, "bind tx_type"));
        }
        if (tx.from_account.has_value()) {
            if (const int rc = stmt.bind_text(4, *tx.from_account); rc != SQLITE_OK) {
                return Result<Transaction>::failure(make_sqlite_error(rc, db_, "bind from_account"));
            }
        } else {
            if (const int rc = stmt.bind_null(4); rc != SQLITE_OK) {
                return Result<Transaction>::failure(make_sqlite_error(rc, db_, "bind null from_account"));
            }
        }
        if (const int rc = stmt.bind_text(5, tx.to_account); rc != SQLITE_OK) {
            return Result<Transaction>::failure(make_sqlite_error(rc, db_, "bind to_account"));
        }
        if (const int rc = stmt.bind_int64(6, tx.amount_minor); rc != SQLITE_OK) {
            return Result<Transaction>::failure(make_sqlite_error(rc, db_, "bind amount_minor"));
        }
        if (const int rc = stmt.bind_text(7, to_string(tx.status)); rc != SQLITE_OK) {
            return Result<Transaction>::failure(make_sqlite_error(rc, db_, "bind status"));
        }
        if (tx.flag_reason.has_value()) {
            if (const int rc = stmt.bind_text(8, *tx.flag_reason); rc != SQLITE_OK) {
                return Result<Transaction>::failure(make_sqlite_error(rc, db_, "bind flag_reason"));
            }
        } else {
            if (const int rc = stmt.bind_null(8); rc != SQLITE_OK) {
                return Result<Transaction>::failure(make_sqlite_error(rc, db_, "bind null flag_reason"));
            }
        }
        if (const int rc = stmt.bind_int64(9, tx.created_at_ms); rc != SQLITE_OK) {
            return Result<Transaction>::failure(make_sqlite_error(rc, db_, "bind created_at_ms"));
        }

        const int rc = stmt.step();
        if (rc != SQLITE_DONE) {
            return Result<Transaction>::failure(make_sqlite_error(rc, db_, "step insert transaction"));
        }

        const int64_t inserted_id = static_cast<int64_t>(sqlite3_last_insert_rowid(db_));
        if (tx.expected_id > 0 && inserted_id != tx.expected_id) {
            return Result<Transaction>::failure(
                ErrorCode::InternalError,
                "transaction id mismatch against pre-hashed expected_id"
            );
        }

        Transaction stored;
        stored.id = inserted_id;
        stored.prev_hash = tx.prev_hash;
        stored.curr_hash = tx.curr_hash;
        stored.type = tx.type;
        stored.from_account = tx.from_account;
        stored.to_account = tx.to_account;
        stored.amount_minor = tx.amount_minor;
        stored.status = tx.status;
        stored.flag_reason = tx.flag_reason;
        stored.created_at_ms = tx.created_at_ms;
        return Result<Transaction>::success(std::move(stored));
    }

    Result<void> commit() override {
        return tx_.commit();
    }

    void rollback() noexcept override {
        tx_.rollback();
    }

private:
    sqlite3* db_ = nullptr;
    SqliteTx tx_;
    std::unique_lock<std::mutex> in_memory_lock_;
};

SqliteLedgerRepository::SqliteLedgerRepository(std::string db_path, bool in_memory) noexcept
    : db_path_(std::move(db_path)), in_memory_(in_memory) {}

Result<std::unique_ptr<SqliteLedgerRepository>> SqliteLedgerRepository::open(
    const std::string& db_path,
    std::size_t read_pool_size
) {
    if (sqlite3_libversion_number() < 3037000) {
        return Result<std::unique_ptr<SqliteLedgerRepository>>::failure(
            ErrorCode::InternalError,
            "SQLite >= 3.37.0 required for STRICT tables"
        );
    }

    const bool in_memory = is_in_memory_db_path(db_path);
    std::unique_ptr<SqliteLedgerRepository> repo(new SqliteLedgerRepository(db_path, in_memory));
    auto init_res = repo->initialize(read_pool_size);
    if (!init_res) {
        return Result<std::unique_ptr<SqliteLedgerRepository>>::failure(init_res.error());
    }
    return Result<std::unique_ptr<SqliteLedgerRepository>>::success(std::move(repo));
}

Result<void> SqliteLedgerRepository::initialize(std::size_t read_pool_size) {
    const int writer_flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_URI | SQLITE_OPEN_FULLMUTEX;
    auto writer_res = SqliteDb::open(db_path_, writer_flags);
    if (!writer_res) {
        return Result<void>::failure(writer_res.error());
    }
    writer_db_ = std::move(writer_res.value());

    if (auto res = configure_writer_pragmas(); !res) {
        return res;
    }
    if (auto res = bootstrap_schema(); !res) {
        return res;
    }

    // File-backed databases open a dedicated query_only WAL read pool after schema & WAL bootstrap.
    // In-memory databases are private per connection, so they intentionally stay single-connection.
    if (!in_memory_) {
        const std::size_t pool_count = std::max<std::size_t>(1, read_pool_size);
        read_connections_.reserve(pool_count);
        const int reader_flags = SQLITE_OPEN_READONLY | SQLITE_OPEN_URI | SQLITE_OPEN_FULLMUTEX;
        for (std::size_t i = 0; i < pool_count; ++i) {
            auto reader_res = SqliteDb::open(db_path_, reader_flags);
            if (!reader_res) {
                return Result<void>::failure(reader_res.error());
            }
            if (auto pragma_res = configure_reader_pragmas(reader_res.value()); !pragma_res) {
                return pragma_res;
            }
            read_connections_.push_back(std::move(reader_res.value()));
        }
        for (SqliteDb& conn : read_connections_) {
            available_readers_.push(&conn);
        }
    }

    return Result<void>::success();
}

Result<void> SqliteLedgerRepository::configure_writer_pragmas() {
    if (!in_memory_) {
        if (auto res = writer_db_.exec("PRAGMA journal_mode = WAL;"); !res) {
            return res;
        }
    }
    if (auto res = writer_db_.exec("PRAGMA synchronous = FULL;"); !res) {
        return res;
    }
    if (auto res = writer_db_.exec("PRAGMA foreign_keys = ON;"); !res) {
        return res;
    }
    if (auto res = writer_db_.exec("PRAGMA busy_timeout = 5000;"); !res) {
        return res;
    }
    return writer_db_.exec("PRAGMA trusted_schema = OFF;");
}

Result<void> SqliteLedgerRepository::configure_reader_pragmas(SqliteDb& db) const {
    if (auto res = db.exec("PRAGMA foreign_keys = ON;"); !res) {
        return res;
    }
    if (auto res = db.exec("PRAGMA busy_timeout = 5000;"); !res) {
        return res;
    }
    if (auto res = db.exec("PRAGMA query_only = ON;"); !res) {
        return res;
    }
    return db.exec("PRAGMA trusted_schema = OFF;");
}

Result<void> SqliteLedgerRepository::bootstrap_schema() {
    return writer_db_.exec(kSchemaSql);
}

SqliteDb* SqliteLedgerRepository::acquire_reader() {
    std::unique_lock<std::mutex> lock(read_pool_mutex_);
    read_pool_cv_.wait(lock, [this]() { return !available_readers_.empty(); });
    SqliteDb* db = available_readers_.front();
    available_readers_.pop();
    return db;
}

void SqliteLedgerRepository::release_reader(SqliteDb* db) {
    {
        std::lock_guard<std::mutex> lock(read_pool_mutex_);
        available_readers_.push(db);
    }
    read_pool_cv_.notify_one();
}

Result<std::unique_ptr<IWriteSession>> SqliteLedgerRepository::begin_write_session() {
    std::unique_lock<std::mutex> mem_lock;
    if (in_memory_) {
        mem_lock = std::unique_lock<std::mutex>(in_memory_mutex_);
    }

    auto tx_res = SqliteTx::begin_immediate(writer_db_.get());
    if (!tx_res) {
        return Result<std::unique_ptr<IWriteSession>>::failure(tx_res.error());
    }

    auto session = std::make_unique<SqliteWriteSession>(
        writer_db_.get(),
        std::move(tx_res.value()),
        std::move(mem_lock)
    );
    return Result<std::unique_ptr<IWriteSession>>::success(std::move(session));
}

Result<Account> SqliteLedgerRepository::get_account(std::string_view account_id) {
    ReadConnectionLease lease(*this, in_memory_);
    return read_account_from_db(lease.get(), account_id);
}

Result<std::vector<Transaction>> SqliteLedgerRepository::get_history(std::string_view account_id, int limit) {
    if (limit < 1 || limit > kMaxQueryLimit) {
        return Result<std::vector<Transaction>>::failure(ErrorCode::InvalidLimit, "limit out of range");
    }
    ReadConnectionLease lease(*this, in_memory_);
    return get_history_from_db(lease.get(), account_id, limit);
}

Result<std::vector<Transaction>> SqliteLedgerRepository::get_flagged_transactions(int limit) {
    if (limit < 1 || limit > kMaxQueryLimit) {
        return Result<std::vector<Transaction>>::failure(ErrorCode::InvalidLimit, "limit out of range");
    }
    ReadConnectionLease lease(*this, in_memory_);
    return get_flagged_from_db(lease.get(), limit);
}

Result<int64_t> SqliteLedgerRepository::for_each_transaction_ordered(
    const std::function<bool(const Transaction&)>& visitor
) {
    ReadConnectionLease lease(*this, in_memory_);
    return for_each_ordered_from_db(lease.get(), visitor);
}

}  // namespace ledger::storage
