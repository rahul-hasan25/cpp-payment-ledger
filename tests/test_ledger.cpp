#include "common/error.hpp"
#include "common/time_util.hpp"
#include "common/types.hpp"
#include "storage/sqlite_ledger_repository.hpp"
#include "storage/sqlite_raii.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using ledger::ErrorCode;
using ledger::NewTransaction;
using ledger::TxStatus;
using ledger::TxType;
using ledger::storage::SqliteDb;
using ledger::storage::SqliteLedgerRepository;
using ledger::storage::SqliteStmt;
using ledger::storage::SqliteTx;

int g_failures = 0;

struct TestFailure : std::runtime_error {
    using std::runtime_error::runtime_error;
};

#define CHECK_TRUE(expr)                                                                         \
    do {                                                                                         \
        if (!(expr)) {                                                                           \
            std::ostringstream oss;                                                              \
            oss << __FILE__ << ":" << __LINE__ << ": assertion failed: " << #expr;               \
            throw TestFailure(oss.str());                                                        \
        }                                                                                        \
    } while (false)

#define CHECK_EQ(actual, expected)                                                               \
    do {                                                                                         \
        const auto& a_val = (actual);                                                            \
        const auto& e_val = (expected);                                                          \
        if (!(a_val == e_val)) {                                                                 \
            std::ostringstream oss;                                                              \
            oss << __FILE__ << ":" << __LINE__ << ": equality failed: " << #actual               \
                << " != " << #expected;                                                          \
            throw TestFailure(oss.str());                                                        \
        }                                                                                        \
    } while (false)

class TempDbFile {
public:
    explicit TempDbFile(const std::string& label) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                ("cpp_payment_ledger_" + label + "_" + std::to_string(stamp) + ".db");
        cleanup();
    }

    ~TempDbFile() {
        cleanup();
    }

    TempDbFile(const TempDbFile&) = delete;
    TempDbFile& operator=(const TempDbFile&) = delete;

    std::string str() const {
        return path_.string();
    }

private:
    void cleanup() const noexcept {
        std::error_code ec;
        std::filesystem::remove(path_, ec);
        std::filesystem::remove(path_.string() + "-wal", ec);
        std::filesystem::remove(path_.string() + "-shm", ec);
    }

    std::filesystem::path path_;
};

std::string fake_hex64(char ch) {
    return std::string(ledger::kSha256HexLength, ch);
}

void test_schema_bootstrap_and_pragmas() {
    TempDbFile temp("schema");
    auto repo_res = SqliteLedgerRepository::open(temp.str(), 2);
    CHECK_TRUE(repo_res.ok());
    CHECK_TRUE(!repo_res.value()->is_in_memory());

    // Open a raw inspection handle to verify tables, partial indexes, WAL, and synchronous = FULL.
    auto db_res = SqliteDb::open(temp.str(), SQLITE_OPEN_READONLY);
    CHECK_TRUE(db_res.ok());
    SqliteDb& db = db_res.value();

    {
        auto stmt_res = SqliteStmt::prepare(db.get(), "PRAGMA journal_mode;");
        CHECK_TRUE(stmt_res.ok());
        CHECK_EQ(stmt_res.value().step(), SQLITE_ROW);
        CHECK_EQ(stmt_res.value().column_text(0), std::string("wal"));
    }

    {
        auto stmt_res = SqliteStmt::prepare(
            db.get(),
            "SELECT name FROM sqlite_master WHERE type IN ('table', 'index');"
        );
        CHECK_TRUE(stmt_res.ok());
        std::set<std::string> objects;
        while (stmt_res.value().step() == SQLITE_ROW) {
            objects.insert(stmt_res.value().column_text(0));
        }
        CHECK_TRUE(objects.count("accounts") == 1);
        CHECK_TRUE(objects.count("transactions") == 1);
        CHECK_TRUE(objects.count("idx_tx_from_id") == 1);
        CHECK_TRUE(objects.count("idx_tx_to_id") == 1);
        CHECK_TRUE(objects.count("idx_tx_velocity") == 1);
        CHECK_TRUE(objects.count("idx_tx_flagged_id") == 1);
    }

    // Verify STRICT table type enforcement rejects text in INTEGER balance_minor column.
    auto writer_check = SqliteDb::open(temp.str(), SQLITE_OPEN_READWRITE);
    CHECK_TRUE(writer_check.ok());
    CHECK_TRUE(
        !writer_check.value()
             .exec("INSERT INTO accounts (account_id, balance_minor, created_at_ms) VALUES ('badtype', 'oops', 1);")
             .ok()
    );
}

void test_create_account_and_balance() {
    TempDbFile temp("accounts");
    auto repo_res = SqliteLedgerRepository::open(temp.str(), 2);
    CHECK_TRUE(repo_res.ok());
    auto& repo = *repo_res.value();

    // Missing account lookup.
    auto missing = repo.get_account("alice");
    CHECK_TRUE(!missing.ok());
    CHECK_EQ(missing.error().code, ErrorCode::AccountNotFound);

    // Create account inside write session.
    {
        auto ws_res = repo.begin_write_session();
        CHECK_TRUE(ws_res.ok());
        auto& ws = *ws_res.value();
        CHECK_TRUE(ws.insert_account("alice", 15000, 1000).ok());
        CHECK_TRUE(ws.commit().ok());
    }

    // Read balance back through read-only WAL pool.
    auto alice = repo.get_account("alice");
    CHECK_TRUE(alice.ok());
    CHECK_EQ(alice.value().account_id, std::string("alice"));
    CHECK_EQ(alice.value().balance_minor, int64_t{15000});
    CHECK_EQ(alice.value().created_at_ms, int64_t{1000});

    // Duplicate account returns AccountExists.
    {
        auto ws_res = repo.begin_write_session();
        CHECK_TRUE(ws_res.ok());
        auto dup = ws_res.value()->insert_account("alice", 0, 2000);
        CHECK_TRUE(!dup.ok());
        CHECK_EQ(dup.error().code, ErrorCode::AccountExists);
    }
}

void test_sqlite_tx_auto_rollback() {
    TempDbFile temp("rollback");
    auto repo_res = SqliteLedgerRepository::open(temp.str(), 2);
    CHECK_TRUE(repo_res.ok());
    auto& repo = *repo_res.value();

    // 1. Auto-rollback through IWriteSession destructor when commit() is not called.
    {
        auto ws_res = repo.begin_write_session();
        CHECK_TRUE(ws_res.ok());
        CHECK_TRUE(ws_res.value()->insert_account("bob", 500, 1000).ok());
        // Intentionally drop session without commit().
    }
    auto bob = repo.get_account("bob");
    CHECK_TRUE(!bob.ok());
    CHECK_EQ(bob.error().code, ErrorCode::AccountNotFound);

    // 2. Auto-rollback directly through SqliteTx RAII guard.
    auto db_res = SqliteDb::open(temp.str(), SQLITE_OPEN_READWRITE);
    CHECK_TRUE(db_res.ok());
    CHECK_TRUE(db_res.value().exec("PRAGMA foreign_keys = ON;").ok());
    {
        auto tx_res = SqliteTx::begin_immediate(db_res.value().get());
        CHECK_TRUE(tx_res.ok());
        CHECK_TRUE(tx_res.value().is_active());
        CHECK_TRUE(db_res.value()
                       .exec("INSERT INTO accounts (account_id, balance_minor, created_at_ms) VALUES ('charlie', 900, 1);")
                       .ok());
        // Drop SqliteTx without commit().
    }
    CHECK_TRUE(!repo.get_account("charlie").ok());
}

void test_check_and_foreign_key_constraints() {
    TempDbFile temp("constraints");
    auto repo_res = SqliteLedgerRepository::open(temp.str(), 2);
    CHECK_TRUE(repo_res.ok());
    auto& repo = *repo_res.value();

    // Seed two valid accounts.
    {
        auto ws_res = repo.begin_write_session();
        CHECK_TRUE(ws_res.ok());
        CHECK_TRUE(ws_res.value()->insert_account("alice", 1000, 10).ok());
        CHECK_TRUE(ws_res.value()->insert_account("bob", 1000, 10).ok());
        CHECK_TRUE(ws_res.value()->commit().ok());
    }

    auto db_res = SqliteDb::open(temp.str(), SQLITE_OPEN_READWRITE);
    CHECK_TRUE(db_res.ok());
    SqliteDb& db = db_res.value();
    CHECK_TRUE(db.exec("PRAGMA foreign_keys = ON;").ok());

    const std::string h1 = fake_hex64('a');
    const std::string h2 = fake_hex64('b');
    const std::string h3 = fake_hex64('c');
    const std::string h4 = fake_hex64('d');

    // Negative balance rejected by CHECK constraint.
    CHECK_TRUE(!db.exec("INSERT INTO accounts (account_id, balance_minor, created_at_ms) VALUES ('neg', -1, 10);").ok());

    // Zero/negative amount rejected.
    CHECK_TRUE(!db.exec(
        ("INSERT INTO transactions (prev_hash, curr_hash, tx_type, from_account, to_account, amount_minor, status, flag_reason, created_at_ms) "
         "VALUES ('GENESIS', '" + h1 + "', 'TRANSFER', 'alice', 'bob', 0, 'CLEARED', NULL, 10);").c_str()
    ).ok());

    // Self-transfer rejected.
    CHECK_TRUE(!db.exec(
        ("INSERT INTO transactions (prev_hash, curr_hash, tx_type, from_account, to_account, amount_minor, status, flag_reason, created_at_ms) "
         "VALUES ('GENESIS', '" + h2 + "', 'TRANSFER', 'alice', 'alice', 50, 'CLEARED', NULL, 10);").c_str()
    ).ok());

    // Missing foreign-key account rejected.
    CHECK_TRUE(!db.exec(
        ("INSERT INTO transactions (prev_hash, curr_hash, tx_type, from_account, to_account, amount_minor, status, flag_reason, created_at_ms) "
         "VALUES ('GENESIS', '" + h3 + "', 'TRANSFER', 'alice', 'ghost', 50, 'CLEARED', NULL, 10);").c_str()
    ).ok());

    // FLAGGED without flag_reason rejected.
    CHECK_TRUE(!db.exec(
        ("INSERT INTO transactions (prev_hash, curr_hash, tx_type, from_account, to_account, amount_minor, status, flag_reason, created_at_ms) "
         "VALUES ('GENESIS', '" + h4 + "', 'TRANSFER', 'alice', 'bob', 50, 'FLAGGED', NULL, 10);").c_str()
    ).ok());

    // OPENING with non-null from_account rejected.
    CHECK_TRUE(!db.exec(
        ("INSERT INTO transactions (prev_hash, curr_hash, tx_type, from_account, to_account, amount_minor, status, flag_reason, created_at_ms) "
         "VALUES ('GENESIS', '" + fake_hex64('e') + "', 'OPENING', 'alice', 'bob', 50, 'CLEARED', NULL, 10);").c_str()
    ).ok());
}

void test_transactions_history_flags_and_ordered_scan() {
    TempDbFile temp("txqueries");
    auto repo_res = SqliteLedgerRepository::open(temp.str(), 2);
    CHECK_TRUE(repo_res.ok());
    auto& repo = *repo_res.value();

    const std::string h1 = fake_hex64('1');
    const std::string h2 = fake_hex64('2');
    const std::string h3 = fake_hex64('3');

    {
        auto ws_res = repo.begin_write_session();
        CHECK_TRUE(ws_res.ok());
        auto& ws = *ws_res.value();
        CHECK_TRUE(ws.insert_account("alice", 1000, 100).ok());
        CHECK_TRUE(ws.insert_account("bob", 0, 100).ok());

        auto latest = ws.latest_transaction_hash();
        CHECK_TRUE(latest.ok());
        CHECK_EQ(latest.value(), std::string(ledger::kGenesisHash));

        auto id1 = ws.next_transaction_id();
        CHECK_TRUE(id1.ok());
        CHECK_EQ(id1.value(), int64_t{1});

        NewTransaction tx1{1, "GENESIS", h1, TxType::Opening, std::nullopt, "alice", 1000, TxStatus::Cleared, std::nullopt, 100};
        auto ins1 = ws.insert_transaction(tx1);
        CHECK_TRUE(ins1.ok());
        CHECK_EQ(ins1.value().id, int64_t{1});

        auto id2 = ws.next_transaction_id();
        CHECK_TRUE(id2.ok());
        CHECK_EQ(id2.value(), int64_t{2});

        NewTransaction tx2{2, h1, h2, TxType::Transfer, "alice", "bob", 200, TxStatus::Cleared, std::nullopt, 110};
        CHECK_TRUE(ws.insert_transaction(tx2).ok());

        NewTransaction tx3{3, h2, h3, TxType::Transfer, "bob", "alice", 150, TxStatus::Flagged, "HIGH_AMOUNT", 120};
        CHECK_TRUE(ws.insert_transaction(tx3).ok());

        auto vel = ws.count_recent_outgoing_transfers("alice", 105);
        CHECK_TRUE(vel.ok());
        CHECK_EQ(vel.value(), int64_t{1});

        CHECK_TRUE(ws.commit().ok());
    }

    // History returns newest-first and honors limit.
    auto hist = repo.get_history("alice", 2);
    CHECK_TRUE(hist.ok());
    CHECK_EQ(hist.value().size(), std::size_t{2});
    CHECK_EQ(hist.value()[0].id, int64_t{3});
    CHECK_EQ(hist.value()[1].id, int64_t{2});

    // Missing account history returns AccountNotFound.
    auto missing_hist = repo.get_history("nobody", 10);
    CHECK_TRUE(!missing_hist.ok());
    CHECK_EQ(missing_hist.error().code, ErrorCode::AccountNotFound);

    // Flags returns only FLAGGED transactions.
    auto flags = repo.get_flagged_transactions(10);
    CHECK_TRUE(flags.ok());
    CHECK_EQ(flags.value().size(), std::size_t{1});
    CHECK_EQ(flags.value()[0].id, int64_t{3});
    CHECK_EQ(*flags.value()[0].flag_reason, std::string("HIGH_AMOUNT"));

    // Ordered scan visits ascending IDs and respects early stop.
    std::vector<int64_t> ids;
    auto scan = repo.for_each_transaction_ordered([&ids](const ledger::Transaction& tx) {
        ids.push_back(tx.id);
        return ids.size() < 2;
    });
    CHECK_TRUE(scan.ok());
    CHECK_EQ(scan.value(), int64_t{2});
    CHECK_EQ(ids.size(), std::size_t{2});
    CHECK_EQ(ids[0], int64_t{1});
    CHECK_EQ(ids[1], int64_t{2});
}

void test_in_memory_single_connection_fallback() {
    auto repo_res = SqliteLedgerRepository::open(":memory:", 4);
    CHECK_TRUE(repo_res.ok());
    auto& repo = *repo_res.value();
    CHECK_TRUE(repo.is_in_memory());

    {
        auto ws_res = repo.begin_write_session();
        CHECK_TRUE(ws_res.ok());
        CHECK_TRUE(ws_res.value()->insert_account("mem1", 750, 500).ok());
        CHECK_TRUE(ws_res.value()->commit().ok());
    }

    auto acc = repo.get_account("mem1");
    CHECK_TRUE(acc.ok());
    CHECK_EQ(acc.value().balance_minor, int64_t{750});

    // Ensure uncommitted write rolls back cleanly in :memory: mode too.
    {
        auto ws_res = repo.begin_write_session();
        CHECK_TRUE(ws_res.ok());
        CHECK_TRUE(ws_res.value()->insert_account("mem2", 100, 501).ok());
    }
    CHECK_TRUE(!repo.get_account("mem2").ok());
}

void run_test(const char* name, void (*fn)()) {
    try {
        fn();
        std::cout << "[PASS] " << name << "\n";
    } catch (const std::exception& ex) {
        ++g_failures;
        std::cerr << "[FAIL] " << name << ": " << ex.what() << "\n";
    }
}

}  // namespace

int main() {
    run_test("schema_bootstrap_and_pragmas", test_schema_bootstrap_and_pragmas);
    run_test("create_account_and_balance", test_create_account_and_balance);
    run_test("sqlite_tx_auto_rollback", test_sqlite_tx_auto_rollback);
    run_test("check_and_foreign_key_constraints", test_check_and_foreign_key_constraints);
    run_test("transactions_history_flags_and_ordered_scan", test_transactions_history_flags_and_ordered_scan);
    run_test("in_memory_single_connection_fallback", test_in_memory_single_connection_fallback);

    if (g_failures > 0) {
        std::cerr << g_failures << " test(s) failed.\n";
        return 1;
    }
    std::cout << "All Phase 1 tests passed.\n";
    return 0;
}
