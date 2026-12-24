#pragma once

#include "common/error.hpp"

#include <sqlite3.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace ledger::storage {

inline Error make_sqlite_error(int rc, sqlite3* db, std::string_view context) {
    const char* errmsg = (db != nullptr) ? sqlite3_errmsg(db) : sqlite3_errstr(rc);
    const std::string detail = std::string(context) + ": " + (errmsg != nullptr ? errmsg : "unknown sqlite error");
    if (rc == SQLITE_BUSY || rc == SQLITE_LOCKED) {
        return Error{ErrorCode::DbBusy, detail};
    }
    return Error{ErrorCode::InternalError, detail};
}

class SqliteDb {
public:
    SqliteDb() = default;
    explicit SqliteDb(sqlite3* db) noexcept : db_(db) {}

    ~SqliteDb() {
        close();
    }

    SqliteDb(const SqliteDb&) = delete;
    SqliteDb& operator=(const SqliteDb&) = delete;

    SqliteDb(SqliteDb&& other) noexcept : db_(std::exchange(other.db_, nullptr)) {}

    SqliteDb& operator=(SqliteDb&& other) noexcept {
        if (this != &other) {
            close();
            db_ = std::exchange(other.db_, nullptr);
        }
        return *this;
    }

    static Result<SqliteDb> open(const std::string& path, int flags, const char* vfs = nullptr) {
        sqlite3* raw = nullptr;
        const int rc = sqlite3_open_v2(path.c_str(), &raw, flags, vfs);
        SqliteDb handle(raw);
        if (rc != SQLITE_OK) {
            return Result<SqliteDb>::failure(make_sqlite_error(rc, handle.get(), "sqlite3_open_v2"));
        }
        return Result<SqliteDb>::success(std::move(handle));
    }

    void close() noexcept {
        if (db_ != nullptr) {
            sqlite3_close_v2(db_);
            db_ = nullptr;
        }
    }

    sqlite3* get() const noexcept {
        return db_;
    }

    explicit operator bool() const noexcept {
        return db_ != nullptr;
    }

    int extended_errcode() const noexcept {
        return (db_ != nullptr) ? sqlite3_extended_errcode(db_) : SQLITE_MISUSE;
    }

    int64_t last_insert_rowid() const noexcept {
        return (db_ != nullptr) ? static_cast<int64_t>(sqlite3_last_insert_rowid(db_)) : 0;
    }

    int changes() const noexcept {
        return (db_ != nullptr) ? sqlite3_changes(db_) : 0;
    }

    Result<void> exec(const char* sql) const {
        char* errmsg = nullptr;
        const int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &errmsg);
        if (rc != SQLITE_OK) {
            std::string detail = (errmsg != nullptr) ? errmsg : sqlite3_errstr(rc);
            if (errmsg != nullptr) {
                sqlite3_free(errmsg);
            }
            const ErrorCode code = (rc == SQLITE_BUSY || rc == SQLITE_LOCKED)
                                       ? ErrorCode::DbBusy
                                       : ErrorCode::InternalError;
            return Result<void>::failure(code, "sqlite3_exec: " + detail);
        }
        return Result<void>::success();
    }

private:
    sqlite3* db_ = nullptr;
};

class SqliteStmt {
public:
    SqliteStmt() = default;
    explicit SqliteStmt(sqlite3_stmt* stmt) noexcept : stmt_(stmt) {}

    ~SqliteStmt() {
        finalize();
    }

    SqliteStmt(const SqliteStmt&) = delete;
    SqliteStmt& operator=(const SqliteStmt&) = delete;

    SqliteStmt(SqliteStmt&& other) noexcept : stmt_(std::exchange(other.stmt_, nullptr)) {}

    SqliteStmt& operator=(SqliteStmt&& other) noexcept {
        if (this != &other) {
            finalize();
            stmt_ = std::exchange(other.stmt_, nullptr);
        }
        return *this;
    }

    static Result<SqliteStmt> prepare(sqlite3* db, std::string_view sql) {
        if (db == nullptr) {
            return Result<SqliteStmt>::failure(ErrorCode::InternalError, "prepare called on null db");
        }
        if (sql.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            return Result<SqliteStmt>::failure(ErrorCode::InternalError, "SQL statement too large");
        }
        sqlite3_stmt* raw = nullptr;
        const int rc = sqlite3_prepare_v2(db, sql.data(), static_cast<int>(sql.size()), &raw, nullptr);
        if (rc != SQLITE_OK) {
            return Result<SqliteStmt>::failure(make_sqlite_error(rc, db, "sqlite3_prepare_v2"));
        }
        return Result<SqliteStmt>::success(SqliteStmt(raw));
    }

    void finalize() noexcept {
        if (stmt_ != nullptr) {
            sqlite3_finalize(stmt_);
            stmt_ = nullptr;
        }
    }

    sqlite3_stmt* get() const noexcept {
        return stmt_;
    }

    int reset() const noexcept {
        if (stmt_ == nullptr) {
            return SQLITE_MISUSE;
        }
        const int rc_clear = sqlite3_clear_bindings(stmt_);
        const int rc_reset = sqlite3_reset(stmt_);
        return (rc_reset != SQLITE_OK) ? rc_reset : rc_clear;
    }

    int bind_int64(int index, int64_t value) const noexcept {
        return sqlite3_bind_int64(stmt_, index, static_cast<sqlite3_int64>(value));
    }

    int bind_int(int index, int value) const noexcept {
        return sqlite3_bind_int(stmt_, index, value);
    }

    int bind_null(int index) const noexcept {
        return sqlite3_bind_null(stmt_, index);
    }

    int bind_text(int index, std::string_view value) const noexcept {
        if (value.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            return SQLITE_TOOBIG;
        }
        const char* ptr = value.empty() ? "" : value.data();
        return sqlite3_bind_text(stmt_, index, ptr, static_cast<int>(value.size()), SQLITE_TRANSIENT);
    }

    int step() const noexcept {
        return sqlite3_step(stmt_);
    }

    bool is_null(int col) const noexcept {
        return sqlite3_column_type(stmt_, col) == SQLITE_NULL;
    }

    int64_t column_int64(int col) const noexcept {
        return static_cast<int64_t>(sqlite3_column_int64(stmt_, col));
    }

    std::string column_text(int col) const {
        const unsigned char* raw = sqlite3_column_text(stmt_, col);
        const int len = sqlite3_column_bytes(stmt_, col);
        if (raw == nullptr || len <= 0) {
            return {};
        }
        return std::string(reinterpret_cast<const char*>(raw), static_cast<std::size_t>(len));
    }

    std::optional<std::string> column_optional_text(int col) const {
        if (is_null(col)) {
            return std::nullopt;
        }
        return column_text(col);
    }

private:
    sqlite3_stmt* stmt_ = nullptr;
};

class SqliteTx {
public:
    SqliteTx() = default;

    ~SqliteTx() {
        rollback();
    }

    SqliteTx(const SqliteTx&) = delete;
    SqliteTx& operator=(const SqliteTx&) = delete;

    SqliteTx(SqliteTx&& other) noexcept
        : db_(std::exchange(other.db_, nullptr)),
          active_(std::exchange(other.active_, false)) {}

    SqliteTx& operator=(SqliteTx&& other) noexcept {
        if (this != &other) {
            rollback();
            db_ = std::exchange(other.db_, nullptr);
            active_ = std::exchange(other.active_, false);
        }
        return *this;
    }

    static Result<SqliteTx> begin_immediate(sqlite3* db) {
        return begin(db, "BEGIN IMMEDIATE TRANSACTION;");
    }

    static Result<SqliteTx> begin_deferred(sqlite3* db) {
        return begin(db, "BEGIN TRANSACTION;");
    }

    Result<void> commit() {
        if (!active_ || db_ == nullptr) {
            return Result<void>::failure(ErrorCode::InternalError, "commit called without active transaction");
        }
        char* errmsg = nullptr;
        const int rc = sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, &errmsg);
        if (rc != SQLITE_OK) {
            std::string detail = (errmsg != nullptr) ? errmsg : sqlite3_errstr(rc);
            if (errmsg != nullptr) {
                sqlite3_free(errmsg);
            }
            if (sqlite3_get_autocommit(db_) != 0) {
                active_ = false;
            }
            const ErrorCode code = (rc == SQLITE_BUSY || rc == SQLITE_LOCKED)
                                       ? ErrorCode::DbBusy
                                       : ErrorCode::InternalError;
            return Result<void>::failure(code, "COMMIT failed: " + detail);
        }
        active_ = false;
        return Result<void>::success();
    }

    void rollback() noexcept {
        if (active_ && db_ != nullptr) {
            if (sqlite3_get_autocommit(db_) == 0) {
                char* errmsg = nullptr;
                sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, &errmsg);
                if (errmsg != nullptr) {
                    sqlite3_free(errmsg);
                }
            }
            active_ = false;
        }
    }

    bool is_active() const noexcept {
        return active_;
    }

private:
    SqliteTx(sqlite3* db, bool active) noexcept : db_(db), active_(active) {}

    static Result<SqliteTx> begin(sqlite3* db, const char* sql) {
        if (db == nullptr) {
            return Result<SqliteTx>::failure(ErrorCode::InternalError, "transaction started on null db");
        }
        char* errmsg = nullptr;
        const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &errmsg);
        if (rc != SQLITE_OK) {
            std::string detail = (errmsg != nullptr) ? errmsg : sqlite3_errstr(rc);
            if (errmsg != nullptr) {
                sqlite3_free(errmsg);
            }
            const ErrorCode code = (rc == SQLITE_BUSY || rc == SQLITE_LOCKED)
                                       ? ErrorCode::DbBusy
                                       : ErrorCode::InternalError;
            return Result<SqliteTx>::failure(code, std::string(sql) + " failed: " + detail);
        }
        return Result<SqliteTx>::success(SqliteTx(db, true));
    }

    sqlite3* db_ = nullptr;
    bool active_ = false;
};

}  // namespace ledger::storage
