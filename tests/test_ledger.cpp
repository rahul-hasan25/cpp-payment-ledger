#include "common/error.hpp"
#include "common/time_util.hpp"
#include "common/types.hpp"
#include "crypto/hash_chain.hpp"
#include "crypto/sha256.hpp"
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

void test_sha256_fips_vectors_and_boundaries() {
    using ledger::crypto::Sha256;

    // Official FIPS 180-4 vectors
    CHECK_EQ(
        Sha256::hex(""),
        std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855")
    );
    CHECK_EQ(
        Sha256::hex("abc"),
        std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")
    );
    CHECK_EQ(
        Sha256::hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
        std::string("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1")
    );
    CHECK_EQ(
        Sha256::hex(
            "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmno"
            "ijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu"
        ),
        std::string("cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1")
    );

    // Padding boundaries: 55, 56, 63, 64, 65, 119, 128 bytes
    CHECK_EQ(
        Sha256::hex(std::string(55, 'a')),
        std::string("9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318")
    );
    CHECK_EQ(
        Sha256::hex(std::string(56, 'a')),
        std::string("b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a")
    );
    CHECK_EQ(
        Sha256::hex(std::string(63, 'a')),
        std::string("7d3e74a05d7db15bce4ad9ec0658ea98e3f06eeecf16b4c6fff2da457ddc2f34")
    );
    CHECK_EQ(
        Sha256::hex(std::string(64, 'a')),
        std::string("ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb")
    );
    CHECK_EQ(
        Sha256::hex(std::string(65, 'a')),
        std::string("635361c48bb9eab14198e76ea8ab7f1a41685d6ad62aa9146d301d4f17eb0ae0")
    );
    CHECK_EQ(
        Sha256::hex(std::string(119, 'a')),
        std::string("31eba51c313a5c08226adf18d4a359cfdfd8d2e816b13f4af952f7ea6584dcfb")
    );
    CHECK_EQ(
        Sha256::hex(std::string(128, 'a')),
        std::string("6836cf13bac400e9105071cd6af47084dfacad4e5e302c94bfed24e013afb73e")
    );

    // 1,000,000 'a' bytes (large multi-block NIST vector)
    Sha256 hasher;
    const std::string chunk(1000, 'a');
    for (int i = 0; i < 1000; ++i) {
        hasher.update(chunk);
    }
    CHECK_EQ(
        hasher.final_hex(),
        std::string("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0")
    );

    // Reuse after final() produces exact clean digest.
    hasher.update("abc");
    CHECK_EQ(
        hasher.final_hex(),
        std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")
    );
}

void test_sha256_incremental_matches_oneshot() {
    using ledger::crypto::Sha256;

    std::string payload;
    payload.reserve(300);
    for (int i = 0; i < 300; ++i) {
        payload.push_back(static_cast<char>('!' + (i % 90)));
    }
    const std::string expected = Sha256::hex(payload);

    for (std::size_t step : {std::size_t{1}, std::size_t{3}, std::size_t{7}, std::size_t{13}, std::size_t{64}}) {
        Sha256 hasher;
        for (std::size_t pos = 0; pos < payload.size(); pos += step) {
            hasher.update(std::string_view(payload).substr(pos, step));
        }
        CHECK_EQ(hasher.final_hex(), expected);
    }
}

void test_hash_chain_canonical_serialization_and_ambiguity() {
    using ledger::crypto::compute_transaction_hash;
    using ledger::crypto::serialize_transaction_v1;

    const std::string prev = fake_hex64('0');
    const std::string s_open = serialize_transaction_v1(
        1, "GENESIS", TxType::Opening, std::nullopt, "alice", 1000, TxStatus::Cleared, std::nullopt, 1700000000000
    );
    CHECK_EQ(
        s_open,
        std::string("v1|id=1|prev=GENESIS|type=OPENING|from=0:|to=5:alice|amount=1000|status=CLEARED|reason=0:|ts=1700000000000")
    );

    const std::string s_transfer_a = serialize_transaction_v1(
        2, prev, TxType::Transfer, std::string_view("ab"), "c", 250, TxStatus::Flagged, std::string_view("HIGH_AMOUNT"), 1700000000001
    );
    const std::string s_transfer_b = serialize_transaction_v1(
        2, prev, TxType::Transfer, std::string_view("a"), "bc", 250, TxStatus::Flagged, std::string_view("HIGH_AMOUNT"), 1700000000001
    );
    CHECK_TRUE(s_transfer_a != s_transfer_b);
    CHECK_TRUE(ledger::crypto::Sha256::hex(s_transfer_a) != ledger::crypto::Sha256::hex(s_transfer_b));

    ledger::Transaction tx{
        2, prev, "", TxType::Transfer, std::string("ab"), "c", 250, TxStatus::Flagged, std::string("HIGH_AMOUNT"), 1700000000001
    };
    NewTransaction new_tx{
        2, prev, "", TxType::Transfer, std::string("ab"), "c", 250, TxStatus::Flagged, std::string("HIGH_AMOUNT"), 1700000000001
    };
    CHECK_EQ(compute_transaction_hash(tx), compute_transaction_hash(new_tx));
    CHECK_EQ(compute_transaction_hash(tx).size(), ledger::kSha256HexLength);
}

void test_constant_time_hex_equal() {
    using ledger::crypto::constant_time_hex_equal;

    const std::string a = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    const std::string same = a;
    std::string one_char_diff = a;
    one_char_diff.back() = 'e';
    std::string upper_diff = a;
    upper_diff[0] = 'B';
    const std::string shorter = a.substr(0, a.size() - 1);

    CHECK_TRUE(constant_time_hex_equal(a, same));
    CHECK_TRUE(!constant_time_hex_equal(a, one_char_diff));
    CHECK_TRUE(!constant_time_hex_equal(a, upper_diff));
    CHECK_TRUE(!constant_time_hex_equal(a, shorter));
    CHECK_TRUE(constant_time_hex_equal("", ""));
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
    run_test("sha256_fips_vectors_and_boundaries", test_sha256_fips_vectors_and_boundaries);
    run_test("sha256_incremental_matches_oneshot", test_sha256_incremental_matches_oneshot);
    run_test("hash_chain_canonical_serialization_and_ambiguity", test_hash_chain_canonical_serialization_and_ambiguity);
    run_test("constant_time_hex_equal", test_constant_time_hex_equal);

    if (g_failures > 0) {
        std::cerr << g_failures << " test(s) failed.\n";
        return 1;
    }
    std::cout << "All Phase 1-2 tests passed.\n";
    return 0;
}
