#include "aml/compliance_rules.hpp"
#include "common/error.hpp"
#include "common/time_util.hpp"
#include "common/types.hpp"
#include "crypto/hash_chain.hpp"
#include "crypto/sha256.hpp"
#include "engine/ledger_engine.hpp"
#include "net/line_reader.hpp"
#include "net/socket.hpp"
#include "net/tcp_server.hpp"
#include "protocol/command_dispatcher.hpp"
#include "protocol/formatter.hpp"
#include "protocol/parser.hpp"
#include "storage/sqlite_ledger_repository.hpp"
#include "storage/sqlite_raii.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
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

class StartBarrier {
public:
    explicit StartBarrier(std::size_t parties) : remaining_(parties) {}

    void arrive_and_wait() {
        std::unique_lock<std::mutex> lock(mutex_);
        const std::size_t gen = generation_;
        if (--remaining_ == 0) {
            ++generation_;
            cv_.notify_all();
        } else {
            cv_.wait(lock, [this, gen]() { return generation_ != gen; });
        }
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    std::size_t remaining_ = 0;
    std::size_t generation_ = 0;
};

ledger::EngineConfig make_test_config(const std::string& db_path) {
    ledger::EngineConfig cfg;
    cfg.db_path = db_path;
    cfg.read_pool_size = 4;
    cfg.high_amount_threshold_minor = 100000;
    cfg.max_tx_per_window = 5;
    cfg.velocity_window_ms = 60000;
    return cfg;
}

std::pair<std::string, std::string> find_colliding_stripe_accounts() {
    for (int i = 0; i < 5000; ++i) {
        const std::string a = "acct_a_" + std::to_string(i);
        const std::size_t target = ledger::LedgerEngine::stripe_index(a);
        for (int j = i + 1; j < 5000; ++j) {
            const std::string b = "acct_b_" + std::to_string(j);
            if (ledger::LedgerEngine::stripe_index(b) == target) {
                return {a, b};
            }
        }
    }
    throw TestFailure("could not find two account IDs colliding on the same FNV-1a stripe");
}

void test_engine_validation_and_overflow() {
    TempDbFile temp("engine_validation");
    const auto cfg = make_test_config(temp.str());
    auto repo_res = SqliteLedgerRepository::open(cfg.db_path, cfg.read_pool_size);
    CHECK_TRUE(repo_res.ok());
    ledger::LedgerEngine engine(std::shared_ptr<ledger::storage::ILedgerRepository>(std::move(repo_res.value())), cfg);

    // Empty ledger verifies cleanly.
    auto empty_verify = engine.verify_ledger();
    CHECK_TRUE(empty_verify.ok());
    CHECK_TRUE(empty_verify.value().valid);
    CHECK_EQ(empty_verify.value().checked_count, int64_t{0});
    CHECK_EQ(empty_verify.value().head_hash, std::string(ledger::kGenesisHash));

    // Invalid account IDs and negative opening balance.
    CHECK_EQ(engine.create_account("", 0).error().code, ErrorCode::InvalidAccountId);
    CHECK_EQ(engine.create_account("bad space", 0).error().code, ErrorCode::InvalidAccountId);
    CHECK_EQ(engine.create_account(std::string(33, 'x'), 0).error().code, ErrorCode::InvalidAccountId);
    CHECK_EQ(engine.create_account("alice", -5).error().code, ErrorCode::InvalidAmount);

    // Zero-balance creation does not add an OPENING row; positive balance does.
    auto zero_acc = engine.create_account("zero", 0);
    CHECK_TRUE(zero_acc.ok());
    CHECK_TRUE(!zero_acc.value().opening_tx_id.has_value());

    auto alice_acc = engine.create_account("alice", 100);
    CHECK_TRUE(alice_acc.ok());
    CHECK_TRUE(alice_acc.value().opening_tx_id.has_value());
    CHECK_EQ(*alice_acc.value().opening_tx_id, int64_t{1});

    CHECK_EQ(engine.create_account("alice", 10).error().code, ErrorCode::AccountExists);

    // Transfer validation rules.
    CHECK_EQ(engine.transfer("alice", "alice", 10).error().code, ErrorCode::SelfTransfer);
    CHECK_EQ(engine.transfer("alice", "zero", 0).error().code, ErrorCode::InvalidAmount);
    CHECK_EQ(engine.transfer("alice", "zero", -1).error().code, ErrorCode::InvalidAmount);
    CHECK_EQ(engine.transfer("missing", "zero", 10).error().code, ErrorCode::AccountNotFound);
    CHECK_EQ(engine.transfer("alice", "missing", 10).error().code, ErrorCode::AccountNotFound);
    CHECK_EQ(engine.transfer("alice", "zero", 101).error().code, ErrorCode::InsufficientFunds);

    // INT64_MAX overflow check leaves balances and ledger intact.
    const int64_t kMax = std::numeric_limits<int64_t>::max();
    CHECK_TRUE(engine.create_account("whale", kMax).ok());
    auto overflow_res = engine.transfer("alice", "whale", 1);
    CHECK_TRUE(!overflow_res.ok());
    CHECK_EQ(overflow_res.error().code, ErrorCode::AmountOverflow);
    CHECK_EQ(engine.get_balance("alice").value().balance_minor, int64_t{100});
    CHECK_EQ(engine.get_balance("whale").value().balance_minor, kMax);

    auto v = engine.verify_ledger();
    CHECK_TRUE(v.ok());
    CHECK_TRUE(v.value().valid);
    CHECK_EQ(v.value().checked_count, int64_t{2});  // alice + whale OPENING rows only.
}

void test_double_spend_stress_10_threads() {
    TempDbFile temp("double_spend");
    const auto cfg = make_test_config(temp.str());
    auto repo_res = SqliteLedgerRepository::open(cfg.db_path, cfg.read_pool_size);
    CHECK_TRUE(repo_res.ok());
    ledger::LedgerEngine engine(std::shared_ptr<ledger::storage::ILedgerRepository>(std::move(repo_res.value())), cfg);

    CHECK_TRUE(engine.create_account("src", 1000).ok());
    CHECK_TRUE(engine.create_account("dst", 0).ok());

    constexpr std::size_t kThreads = 10;
    StartBarrier barrier(kThreads);
    std::atomic<int> succeeded{0};
    std::atomic<int> insufficient{0};
    std::atomic<int> other_errors{0};

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (std::size_t i = 0; i < kThreads; ++i) {
        workers.emplace_back([&]() {
            barrier.arrive_and_wait();
            auto res = engine.transfer("src", "dst", 200);
            if (res.ok()) {
                ++succeeded;
            } else if (res.error().code == ErrorCode::InsufficientFunds) {
                ++insufficient;
            } else {
                ++other_errors;
            }
        });
    }
    for (auto& t : workers) {
        t.join();
    }

    CHECK_EQ(succeeded.load(), 5);
    CHECK_EQ(insufficient.load(), 5);
    CHECK_EQ(other_errors.load(), 0);
    CHECK_EQ(engine.get_balance("src").value().balance_minor, int64_t{0});
    CHECK_EQ(engine.get_balance("dst").value().balance_minor, int64_t{1000});

    auto verify = engine.verify_ledger();
    CHECK_TRUE(verify.ok());
    CHECK_TRUE(verify.value().valid);
    CHECK_EQ(verify.value().checked_count, int64_t{6});  // 1 OPENING + 5 TRANSFER.
}

void test_deadlock_bidirectional_stress() {
    TempDbFile temp("deadlock");
    const auto cfg = make_test_config(temp.str());
    auto repo_res = SqliteLedgerRepository::open(cfg.db_path, cfg.read_pool_size);
    CHECK_TRUE(repo_res.ok());
    ledger::LedgerEngine engine(std::shared_ptr<ledger::storage::ILedgerRepository>(std::move(repo_res.value())), cfg);

    const auto [acct_a, acct_b] = find_colliding_stripe_accounts();
    CHECK_EQ(ledger::LedgerEngine::stripe_index(acct_a), ledger::LedgerEngine::stripe_index(acct_b));
    const std::string acct_c = "acct_c_other";

    constexpr int64_t kSeed = 100000;
    CHECK_TRUE(engine.create_account(acct_a, kSeed).ok());
    CHECK_TRUE(engine.create_account(acct_b, kSeed).ok());
    CHECK_TRUE(engine.create_account(acct_c, kSeed).ok());

    const std::vector<std::pair<std::string, std::string>> routes = {
        {acct_a, acct_b}, {acct_b, acct_a},
        {acct_a, acct_b}, {acct_b, acct_a},
        {acct_b, acct_c}, {acct_c, acct_b},
        {acct_c, acct_a}, {acct_a, acct_c},
    };

    StartBarrier barrier(routes.size());
    std::atomic<int> unexpected_errors{0};
    std::vector<std::thread> threads;
    threads.reserve(routes.size());

    for (const auto& route : routes) {
        threads.emplace_back([&, route]() {
            barrier.arrive_and_wait();
            for (int iter = 0; iter < 25; ++iter) {
                auto res = engine.transfer(route.first, route.second, 100);
                if (!res.ok() && res.error().code != ErrorCode::InsufficientFunds) {
                    ++unexpected_errors;
                }
            }
        });
    }
    for (auto& t : threads) {
        t.join();
    }

    CHECK_EQ(unexpected_errors.load(), 0);
    const int64_t total =
        engine.get_balance(acct_a).value().balance_minor +
        engine.get_balance(acct_b).value().balance_minor +
        engine.get_balance(acct_c).value().balance_minor;
    CHECK_EQ(total, int64_t{kSeed * 3});

    auto verify = engine.verify_ledger();
    CHECK_TRUE(verify.ok());
    CHECK_TRUE(verify.value().valid);
    CHECK_EQ(verify.value().checked_count, int64_t{3 + 200});
}

void seed_three_tx_ledger(const std::string& db_path) {
    const auto cfg = make_test_config(db_path);
    auto repo_res = SqliteLedgerRepository::open(db_path, cfg.read_pool_size);
    CHECK_TRUE(repo_res.ok());
    ledger::LedgerEngine engine(std::shared_ptr<ledger::storage::ILedgerRepository>(std::move(repo_res.value())), cfg);

    CHECK_TRUE(engine.create_account("alice", 1000).ok());       // tx 1 (OPENING)
    CHECK_TRUE(engine.create_account("bob", 0).ok());            // no tx
    CHECK_TRUE(engine.transfer("alice", "bob", 200).ok());       // tx 2
    CHECK_TRUE(engine.transfer("alice", "bob", 300).ok());       // tx 3
    CHECK_TRUE(engine.verify_ledger().value().valid);
}

void test_hash_chain_tamper_detection() {
    // 1. Field modification (amount_minor) on tx 2 -> HashMismatch at tx_id 2.
    {
        TempDbFile temp("tamper_amount");
        seed_three_tx_ledger(temp.str());
        {
            auto db_res = SqliteDb::open(temp.str(), SQLITE_OPEN_READWRITE);
            CHECK_TRUE(db_res.ok());
            CHECK_TRUE(db_res.value().exec("UPDATE transactions SET amount_minor = 999 WHERE id = 2;").ok());
        }
        auto repo_res = SqliteLedgerRepository::open(temp.str(), 2);
        CHECK_TRUE(repo_res.ok());
        ledger::LedgerEngine engine(
            std::shared_ptr<ledger::storage::ILedgerRepository>(std::move(repo_res.value())),
            make_test_config(temp.str())
        );
        auto v = engine.verify_ledger();
        CHECK_TRUE(v.ok());
        CHECK_TRUE(!v.value().valid);
        CHECK_EQ(*v.value().failed_tx_id, int64_t{2});
        CHECK_EQ(*v.value().reason, ledger::VerifyFailureReason::HashMismatch);
    }

    // 2. Status / flag_reason edit on tx 2 -> HashMismatch at tx_id 2.
    {
        TempDbFile temp("tamper_status");
        seed_three_tx_ledger(temp.str());
        {
            auto db_res = SqliteDb::open(temp.str(), SQLITE_OPEN_READWRITE);
            CHECK_TRUE(db_res.ok());
            CHECK_TRUE(
                db_res.value()
                    .exec("UPDATE transactions SET status = 'FLAGGED', flag_reason = 'HIGH_AMOUNT' WHERE id = 2;")
                    .ok()
            );
        }
        auto repo_res = SqliteLedgerRepository::open(temp.str(), 2);
        CHECK_TRUE(repo_res.ok());
        ledger::LedgerEngine engine(
            std::shared_ptr<ledger::storage::ILedgerRepository>(std::move(repo_res.value())),
            make_test_config(temp.str())
        );
        auto v = engine.verify_ledger();
        CHECK_TRUE(v.ok());
        CHECK_TRUE(!v.value().valid);
        CHECK_EQ(*v.value().failed_tx_id, int64_t{2});
        CHECK_EQ(*v.value().reason, ledger::VerifyFailureReason::HashMismatch);
    }

    // 3. Delete middle row (tx 2) -> PrevHashMismatch at tx_id 3.
    {
        TempDbFile temp("tamper_delete_mid");
        seed_three_tx_ledger(temp.str());
        {
            auto db_res = SqliteDb::open(temp.str(), SQLITE_OPEN_READWRITE);
            CHECK_TRUE(db_res.ok());
            CHECK_TRUE(db_res.value().exec("DELETE FROM transactions WHERE id = 2;").ok());
        }
        auto repo_res = SqliteLedgerRepository::open(temp.str(), 2);
        CHECK_TRUE(repo_res.ok());
        ledger::LedgerEngine engine(
            std::shared_ptr<ledger::storage::ILedgerRepository>(std::move(repo_res.value())),
            make_test_config(temp.str())
        );
        auto v = engine.verify_ledger();
        CHECK_TRUE(v.ok());
        CHECK_TRUE(!v.value().valid);
        CHECK_EQ(*v.value().failed_tx_id, int64_t{3});
        CHECK_EQ(*v.value().reason, ledger::VerifyFailureReason::PrevHashMismatch);
    }

    // 4. Delete genesis row (tx 1) -> GenesisMismatch at tx_id 2.
    {
        TempDbFile temp("tamper_delete_genesis");
        seed_three_tx_ledger(temp.str());
        {
            auto db_res = SqliteDb::open(temp.str(), SQLITE_OPEN_READWRITE);
            CHECK_TRUE(db_res.ok());
            CHECK_TRUE(db_res.value().exec("DELETE FROM transactions WHERE id = 1;").ok());
        }
        auto repo_res = SqliteLedgerRepository::open(temp.str(), 2);
        CHECK_TRUE(repo_res.ok());
        ledger::LedgerEngine engine(
            std::shared_ptr<ledger::storage::ILedgerRepository>(std::move(repo_res.value())),
            make_test_config(temp.str())
        );
        auto v = engine.verify_ledger();
        CHECK_TRUE(v.ok());
        CHECK_TRUE(!v.value().valid);
        CHECK_EQ(*v.value().failed_tx_id, int64_t{2});
        CHECK_EQ(*v.value().reason, ledger::VerifyFailureReason::GenesisMismatch);
    }
}

void test_aml_threshold_velocity_and_rollback() {
    TempDbFile temp("aml_rules");
    ledger::EngineConfig cfg = make_test_config(temp.str());
    cfg.high_amount_threshold_minor = 500;
    cfg.max_tx_per_window = 3;
    cfg.velocity_window_ms = 60000;

    std::atomic<int64_t> fake_now{1700000000000};
    auto fake_clock = [&fake_now]() -> int64_t { return fake_now.load(); };

    auto repo_res = SqliteLedgerRepository::open(cfg.db_path, cfg.read_pool_size);
    CHECK_TRUE(repo_res.ok());
    ledger::LedgerEngine engine(
        std::shared_ptr<ledger::storage::ILedgerRepository>(std::move(repo_res.value())),
        cfg,
        fake_clock
    );

    CHECK_TRUE(engine.create_account("alice", 5000).ok());
    CHECK_TRUE(engine.create_account("bob", 0).ok());

    // Exact threshold (500) -> CLEARED.
    auto t1 = engine.transfer("alice", "bob", 500);
    CHECK_TRUE(t1.ok());
    CHECK_EQ(t1.value().tx.status, TxStatus::Cleared);
    CHECK_TRUE(!t1.value().tx.flag_reason.has_value());

    // Above threshold (501) -> HIGH_AMOUNT.
    auto t2 = engine.transfer("alice", "bob", 501);
    CHECK_TRUE(t2.ok());
    CHECK_EQ(t2.value().tx.status, TxStatus::Flagged);
    CHECK_EQ(*t2.value().tx.flag_reason, std::string("HIGH_AMOUNT"));

    // Failed transfer (insufficient funds) must NOT count toward velocity.
    auto fail_tx = engine.transfer("alice", "bob", 999999);
    CHECK_TRUE(!fail_tx.ok());
    CHECK_EQ(fail_tx.error().code, ErrorCode::InsufficientFunds);

    // 3rd valid transfer (prior count = 2 < 3) -> CLEARED.
    auto t3 = engine.transfer("alice", "bob", 100);
    CHECK_TRUE(t3.ok());
    CHECK_EQ(t3.value().tx.status, TxStatus::Cleared);

    // 4th valid transfer at +59s (prior count = 3 >= 3) -> HIGH_VELOCITY.
    fake_now.store(1700000000000 + 59000);
    auto t4 = engine.transfer("alice", "bob", 100);
    CHECK_TRUE(t4.ok());
    CHECK_EQ(t4.value().tx.status, TxStatus::Flagged);
    CHECK_EQ(*t4.value().tx.flag_reason, std::string("HIGH_VELOCITY"));

    // 5th valid transfer at +59s exceeding threshold too -> HIGH_AMOUNT,HIGH_VELOCITY.
    auto t5 = engine.transfer("alice", "bob", 600);
    CHECK_TRUE(t5.ok());
    CHECK_EQ(t5.value().tx.status, TxStatus::Flagged);
    CHECK_EQ(*t5.value().tx.flag_reason, std::string("HIGH_AMOUNT,HIGH_VELOCITY"));

    // Advance to +61s: t1, t2, t3 expired; only t4 and t5 remain (prior = 2 < 3) -> CLEARED.
    fake_now.store(1700000000000 + 61000);
    auto t6 = engine.transfer("alice", "bob", 100);
    CHECK_TRUE(t6.ok());
    CHECK_EQ(t6.value().tx.status, TxStatus::Cleared);

    // FLAGS returns exact 3 flagged rows newest-first (t5, t4, t2).
    auto flags = engine.get_flags(10);
    CHECK_TRUE(flags.ok());
    CHECK_EQ(flags.value().size(), std::size_t{3});
    CHECK_EQ(flags.value()[0].id, t5.value().tx.id);
    CHECK_EQ(*flags.value()[0].flag_reason, std::string("HIGH_AMOUNT,HIGH_VELOCITY"));
    CHECK_EQ(flags.value()[1].id, t4.value().tx.id);
    CHECK_EQ(*flags.value()[1].flag_reason, std::string("HIGH_VELOCITY"));
    CHECK_EQ(flags.value()[2].id, t2.value().tx.id);
    CHECK_EQ(*flags.value()[2].flag_reason, std::string("HIGH_AMOUNT"));

    auto verify = engine.verify_ledger();
    CHECK_TRUE(verify.ok());
    CHECK_TRUE(verify.value().valid);
    CHECK_EQ(verify.value().checked_count, int64_t{7});  // 1 OPENING + 6 TRANSFER.
}

void test_protocol_parser_all_commands_and_edge_cases() {
    using namespace ledger::protocol;

    // Valid commands + case-normalized verbs + case-sensitive account IDs.
    {
        auto p = parse_command("  ping \t ");
        CHECK_TRUE(p.ok());
        CHECK_TRUE(std::holds_alternative<PingCommand>(p.value()));
    }
    {
        auto p = parse_command("create_acc Alice_01");
        CHECK_TRUE(p.ok());
        const auto& c = std::get<CreateAccountCommand>(p.value());
        CHECK_EQ(c.account_id, std::string("Alice_01"));
        CHECK_EQ(c.initial_balance_minor, int64_t{0});
    }
    {
        auto p = parse_command("CREATE_ACC alice-2 9223372036854775807");
        CHECK_TRUE(p.ok());
        const auto& c = std::get<CreateAccountCommand>(p.value());
        CHECK_EQ(c.account_id, std::string("alice-2"));
        CHECK_EQ(c.initial_balance_minor, std::numeric_limits<int64_t>::max());
    }
    {
        auto p = parse_command("balance Alice");
        CHECK_TRUE(p.ok());
        CHECK_EQ(std::get<BalanceCommand>(p.value()).account_id, std::string("Alice"));
    }
    {
        auto p = parse_command("TrAnSfEr Alice alice 25");
        CHECK_TRUE(p.ok());
        const auto& c = std::get<TransferCommand>(p.value());
        CHECK_EQ(c.from_account, std::string("Alice"));
        CHECK_EQ(c.to_account, std::string("alice"));
        CHECK_EQ(c.amount_minor, int64_t{25});
    }
    {
        auto p = parse_command("HISTORY alice");
        CHECK_TRUE(p.ok());
        CHECK_EQ(std::get<HistoryCommand>(p.value()).limit, int{50});
    }
    {
        auto p = parse_command("HISTORY alice 500");
        CHECK_TRUE(p.ok());
        CHECK_EQ(std::get<HistoryCommand>(p.value()).limit, int{500});
    }
    {
        auto p = parse_command("verify_ledger");
        CHECK_TRUE(p.ok());
        CHECK_TRUE(std::holds_alternative<VerifyLedgerCommand>(p.value()));
    }
    {
        auto p = parse_command("flags 1");
        CHECK_TRUE(p.ok());
        CHECK_EQ(std::get<FlagsCommand>(p.value()).limit, int{1});
    }
    {
        auto p = parse_command("quit");
        CHECK_TRUE(p.ok());
        CHECK_TRUE(std::holds_alternative<QuitCommand>(p.value()));
    }

    // Invalid request bytes (embedded NUL, CR, LF, DEL, non-ASCII).
    const std::string with_nul("PING\0EXTRA", 10);
    CHECK_EQ(parse_command(with_nul).error().code, ErrorCode::InvalidRequest);
    CHECK_EQ(parse_command("PING\r").error().code, ErrorCode::InvalidRequest);
    CHECK_EQ(parse_command("PING\n").error().code, ErrorCode::InvalidRequest);
    CHECK_EQ(parse_command("PING\x7F").error().code, ErrorCode::InvalidRequest);
    CHECK_EQ(parse_command("BALANCE caf\xC3\xA9").error().code, ErrorCode::InvalidRequest);

    // Empty & unknown commands.
    CHECK_EQ(parse_command("").error().code, ErrorCode::EmptyCommand);
    CHECK_EQ(parse_command("   \t  ").error().code, ErrorCode::EmptyCommand);
    CHECK_EQ(parse_command("DROP_TABLE accounts").error().code, ErrorCode::UnknownCommand);

    // Syntax errors (missing or trailing arguments).
    CHECK_EQ(parse_command("PING extra").error().code, ErrorCode::InvalidSyntax);
    CHECK_EQ(parse_command("QUIT now").error().code, ErrorCode::InvalidSyntax);
    CHECK_EQ(parse_command("VERIFY_LEDGER 1").error().code, ErrorCode::InvalidSyntax);
    CHECK_EQ(parse_command("CREATE_ACC").error().code, ErrorCode::InvalidSyntax);
    CHECK_EQ(parse_command("CREATE_ACC a 1 2").error().code, ErrorCode::InvalidSyntax);
    CHECK_EQ(parse_command("BALANCE").error().code, ErrorCode::InvalidSyntax);
    CHECK_EQ(parse_command("TRANSFER a b").error().code, ErrorCode::InvalidSyntax);
    CHECK_EQ(parse_command("TRANSFER a b 1 extra").error().code, ErrorCode::InvalidSyntax);
    CHECK_EQ(parse_command("HISTORY a 10 extra").error().code, ErrorCode::InvalidSyntax);
    CHECK_EQ(parse_command("FLAGS 10 extra").error().code, ErrorCode::InvalidSyntax);

    // Account ID validation.
    CHECK_EQ(parse_command("CREATE_ACC bad!id 10").error().code, ErrorCode::InvalidAccountId);
    CHECK_EQ(parse_command("CREATE_ACC " + std::string(33, 'a')).error().code, ErrorCode::InvalidAccountId);

    // Self-transfer.
    CHECK_EQ(parse_command("TRANSFER alice alice 10").error().code, ErrorCode::SelfTransfer);

    // Strict integer amount parsing.
    CHECK_EQ(parse_command("TRANSFER a b 0").error().code, ErrorCode::InvalidAmount);
    CHECK_EQ(parse_command("TRANSFER a b -1").error().code, ErrorCode::InvalidAmount);
    CHECK_EQ(parse_command("TRANSFER a b +10").error().code, ErrorCode::InvalidAmount);
    CHECK_EQ(parse_command("TRANSFER a b 10.50").error().code, ErrorCode::InvalidAmount);
    CHECK_EQ(parse_command("TRANSFER a b 0x10").error().code, ErrorCode::InvalidAmount);
    CHECK_EQ(parse_command("TRANSFER a b 100abc").error().code, ErrorCode::InvalidAmount);
    CHECK_EQ(parse_command("TRANSFER a b 9223372036854775808").error().code, ErrorCode::InvalidAmount);
    CHECK_EQ(parse_command("CREATE_ACC a -1").error().code, ErrorCode::InvalidAmount);
    CHECK_EQ(parse_command("CREATE_ACC a 9223372036854775808").error().code, ErrorCode::InvalidAmount);

    // Limit validation.
    CHECK_EQ(parse_command("HISTORY a 0").error().code, ErrorCode::InvalidLimit);
    CHECK_EQ(parse_command("HISTORY a 501").error().code, ErrorCode::InvalidLimit);
    CHECK_EQ(parse_command("FLAGS 0").error().code, ErrorCode::InvalidLimit);
    CHECK_EQ(parse_command("FLAGS 501").error().code, ErrorCode::InvalidLimit);
    CHECK_EQ(parse_command("FLAGS -5").error().code, ErrorCode::InvalidLimit);
    CHECK_EQ(parse_command("FLAGS abc").error().code, ErrorCode::InvalidLimit);
    CHECK_EQ(parse_command("FLAGS 99999999999999999999").error().code, ErrorCode::InvalidLimit);
}

void test_protocol_formatter_and_dispatcher_wire_output() {
    using namespace ledger::protocol;

    TempDbFile temp("protocol_dispatch");
    ledger::EngineConfig cfg = make_test_config(temp.str());
    cfg.high_amount_threshold_minor = 500;
    cfg.max_tx_per_window = 5;
    std::atomic<int64_t> fake_now{1700000000000};

    auto repo_res = SqliteLedgerRepository::open(cfg.db_path, cfg.read_pool_size);
    CHECK_TRUE(repo_res.ok());
    ledger::LedgerEngine engine(
        std::shared_ptr<ledger::storage::ILedgerRepository>(std::move(repo_res.value())),
        cfg,
        [&fake_now]() { return fake_now.load(); }
    );
    CommandDispatcher dispatcher(engine);

    // PING
    auto ping = dispatcher.dispatch_line("PING");
    CHECK_EQ(ping.wire_response, std::string("OK PING PONG\n"));
    CHECK_TRUE(!ping.close_connection);

    // CREATE_ACC (zero & funded)
    CHECK_EQ(
        dispatcher.dispatch_line("CREATE_ACC bob").wire_response,
        std::string("OK CREATE_ACC account=bob balance=0 opening_tx=NONE\n")
    );
    CHECK_EQ(
        dispatcher.dispatch_line("CREATE_ACC alice 1000").wire_response,
        std::string("OK CREATE_ACC account=alice balance=1000 opening_tx=1\n")
    );

    // BALANCE
    CHECK_EQ(
        dispatcher.dispatch_line("BALANCE alice").wire_response,
        std::string("OK BALANCE account=alice balance=1000\n")
    );

    // TRANSFER (flagged HIGH_AMOUNT)
    auto xfer = dispatcher.dispatch_line("TRANSFER alice bob 600");
    CHECK_TRUE(xfer.wire_response.rfind(
        "OK TRANSFER tx_id=2 from=alice to=bob amount=600 from_balance=400 to_balance=600 "
        "status=FLAGGED reason=HIGH_AMOUNT hash=",
        0
    ) == 0);
    CHECK_EQ(xfer.wire_response.back(), '\n');

    // HISTORY
    auto hist = dispatcher.dispatch_line("HISTORY alice 10");
    CHECK_TRUE(hist.wire_response.rfind("OK HISTORY account=alice count=2\nTX id=2 type=TRANSFER from=alice to=bob amount=600 status=FLAGGED reason=HIGH_AMOUNT ts=1700000000000 hash=", 0) == 0);
    CHECK_TRUE(hist.wire_response.find("\nTX id=1 type=OPENING from=NONE to=alice amount=1000 status=CLEARED reason=NONE ts=1700000000000 hash=") != std::string::npos);
    CHECK_TRUE(hist.wire_response.size() >= 4 && hist.wire_response.substr(hist.wire_response.size() - 4) == "END\n");

    // FLAGS
    auto flags = dispatcher.dispatch_line("FLAGS 10");
    CHECK_TRUE(flags.wire_response.rfind("OK FLAGS count=1\nTX id=2 type=TRANSFER ", 0) == 0);
    CHECK_TRUE(flags.wire_response.substr(flags.wire_response.size() - 4) == "END\n");

    // VERIFY_LEDGER valid
    auto verify_ok = dispatcher.dispatch_line("VERIFY_LEDGER");
    CHECK_TRUE(verify_ok.wire_response.rfind("OK VERIFY_LEDGER VALID count=2 head=", 0) == 0);

    // QUIT
    auto quit = dispatcher.dispatch_line("QUIT");
    CHECK_EQ(quit.wire_response, std::string("OK QUIT BYE\n"));
    CHECK_TRUE(quit.close_connection);

    // Error formatting sanitizes CR/LF injection.
    CHECK_EQ(
        format_error(ledger::Error{ErrorCode::InternalError, "line1\r\nline2"}),
        std::string("ERR INTERNAL_ERROR line1  line2\n")
    );

    // Tamper DB and verify TAMPERED wire format.
    {
        auto db_res = SqliteDb::open(temp.str(), SQLITE_OPEN_READWRITE);
        CHECK_TRUE(db_res.ok());
        CHECK_TRUE(db_res.value().exec("UPDATE transactions SET amount_minor = 1 WHERE id = 2;").ok());
    }
    auto verify_bad = dispatcher.dispatch_line("VERIFY_LEDGER");
    CHECK_TRUE(verify_bad.wire_response.rfind(
        "OK VERIFY_LEDGER TAMPERED tx_id=2 reason=HASH_MISMATCH checked=2 expected=",
        0
    ) == 0);
    CHECK_TRUE(verify_bad.wire_response.find(" actual=") != std::string::npos);
    CHECK_EQ(verify_bad.wire_response.back(), '\n');
}

std::string recv_line_from_socket(const ledger::net::TcpSocket& sock, ledger::net::LineReader& reader) {
    std::array<char, 1024> buf{};
    while (true) {
        auto next = reader.next_line();
        if (next.status == ledger::net::LineStatus::LineReady) {
            return next.line;
        }
        if (next.status != ledger::net::LineStatus::NeedMoreData) {
            throw TestFailure("unexpected LineReader status in TCP test");
        }
        std::size_t n = 0;
        const auto st = sock.recv_some(buf.data(), buf.size(), n);
        if (st != ledger::net::RecvStatus::Data) {
            throw TestFailure("socket recv failed or closed unexpectedly in TCP test");
        }
        reader.feed(buf.data(), n);
    }
}

void test_line_reader_framing_edge_cases() {
    using ledger::net::LineReader;
    using ledger::net::LineStatus;

    // 1. 1-byte chunked partial delivery with CRLF.
    {
        LineReader reader;
        const std::string msg = "PING\r\n";
        for (std::size_t i = 0; i + 1 < msg.size(); ++i) {
            reader.feed(msg.data() + i, 1);
            CHECK_EQ(reader.next_line().status, LineStatus::NeedMoreData);
        }
        reader.feed(msg.data() + msg.size() - 1, 1);
        auto res = reader.next_line();
        CHECK_EQ(res.status, LineStatus::LineReady);
        CHECK_EQ(res.line, std::string("PING"));
        CHECK_EQ(reader.next_line().status, LineStatus::NeedMoreData);
    }

    // 2. Coalesced multi-line packet mixing LF and CRLF.
    {
        LineReader reader;
        reader.feed("PING\nBALANCE alice\r\nQUIT\n");
        auto l1 = reader.next_line();
        auto l2 = reader.next_line();
        auto l3 = reader.next_line();
        auto l4 = reader.next_line();
        CHECK_EQ(l1.status, LineStatus::LineReady);
        CHECK_EQ(l1.line, std::string("PING"));
        CHECK_EQ(l2.status, LineStatus::LineReady);
        CHECK_EQ(l2.line, std::string("BALANCE alice"));
        CHECK_EQ(l3.status, LineStatus::LineReady);
        CHECK_EQ(l3.line, std::string("QUIT"));
        CHECK_EQ(l4.status, LineStatus::NeedMoreData);
    }

    // 3. Exact 4096-byte payload + CRLF succeeds; 4097-byte payload triggers LineTooLong.
    {
        LineReader reader;
        const std::string exact = std::string(LineReader::kMaxLineLength, 'A') + "\r\n";
        reader.feed(exact);
        auto ok = reader.next_line();
        CHECK_EQ(ok.status, LineStatus::LineReady);
        CHECK_EQ(ok.line.size(), LineReader::kMaxLineLength);

        const std::string too_big(LineReader::kMaxLineLength + 1, 'B');
        reader.feed(too_big);
        CHECK_EQ(reader.next_line().status, LineStatus::LineTooLong);

        const std::string huge(LineReader::kMaxLineLength + 500, 'C');
        reader.feed(huge);
        CHECK_EQ(reader.next_line().status, LineStatus::LineTooLong);
    }

    // 4. Embedded NUL rejected (both before newline and with newline).
    {
        LineReader reader;
        const std::string nul_partial("PI\0NG", 5);
        reader.feed(nul_partial);
        CHECK_EQ(reader.next_line().status, LineStatus::InvalidRequest);

        const std::string nul_line("PI\0NG\n", 6);
        reader.feed(nul_line);
        CHECK_EQ(reader.next_line().status, LineStatus::InvalidRequest);
    }
}

void test_tcp_server_end_to_end_and_concurrency() {
    using ledger::net::LineReader;
    using ledger::net::ServerConfig;
    using ledger::net::SocketRuntime;
    using ledger::net::TcpServer;
    using ledger::net::TcpSocket;

    SocketRuntime runtime;
    CHECK_TRUE(runtime.ok());

    TempDbFile temp("tcp_e2e");
    ledger::EngineConfig engine_cfg = make_test_config(temp.str());
    engine_cfg.high_amount_threshold_minor = 500;
    engine_cfg.max_tx_per_window = 10;

    auto repo_res = SqliteLedgerRepository::open(engine_cfg.db_path, engine_cfg.read_pool_size);
    CHECK_TRUE(repo_res.ok());
    ledger::LedgerEngine engine(
        std::shared_ptr<ledger::storage::ILedgerRepository>(std::move(repo_res.value())),
        engine_cfg
    );

    ServerConfig server_cfg;
    server_cfg.host = "127.0.0.1";
    server_cfg.port = 0;  // Ephemeral port assigned by OS.
    server_cfg.worker_threads = 4;
    server_cfg.max_connections = 4;
    server_cfg.accept_poll_ms = 50;
    server_cfg.client_idle_timeout_ms = 5000;

    TcpServer server(server_cfg, engine);
    CHECK_TRUE(server.start().ok());
    const uint16_t port = server.bound_port();
    CHECK_TRUE(port > 0);

    // Client 1: full command flow including multi-line HISTORY and FLAGS.
    {
        auto c_res = TcpSocket::connect_tcp("127.0.0.1", port);
        CHECK_TRUE(c_res.ok());
        TcpSocket client = std::move(c_res.value());
        CHECK_TRUE(client.set_recv_timeout(5000).ok());
        LineReader reader;

        CHECK_TRUE(client.send_all("PING\r\n").ok());
        CHECK_EQ(recv_line_from_socket(client, reader), std::string("OK PING PONG"));

        CHECK_TRUE(client.send_all("CREATE_ACC alice 1000\nCREATE_ACC bob 0\n").ok());
        CHECK_EQ(recv_line_from_socket(client, reader), std::string("OK CREATE_ACC account=alice balance=1000 opening_tx=1"));
        CHECK_EQ(recv_line_from_socket(client, reader), std::string("OK CREATE_ACC account=bob balance=0 opening_tx=NONE"));

        CHECK_TRUE(client.send_all("TRANSFER alice bob 600\n").ok());
        const std::string xfer = recv_line_from_socket(client, reader);
        CHECK_TRUE(xfer.rfind("OK TRANSFER tx_id=2 from=alice to=bob amount=600 from_balance=400 to_balance=600 status=FLAGGED reason=HIGH_AMOUNT hash=", 0) == 0);

        CHECK_TRUE(client.send_all("HISTORY alice 10\n").ok());
        CHECK_EQ(recv_line_from_socket(client, reader), std::string("OK HISTORY account=alice count=2"));
        CHECK_TRUE(recv_line_from_socket(client, reader).rfind("TX id=2 ", 0) == 0);
        CHECK_TRUE(recv_line_from_socket(client, reader).rfind("TX id=1 ", 0) == 0);
        CHECK_EQ(recv_line_from_socket(client, reader), std::string("END"));

        CHECK_TRUE(client.send_all("FLAGS 10\n").ok());
        CHECK_EQ(recv_line_from_socket(client, reader), std::string("OK FLAGS count=1"));
        CHECK_TRUE(recv_line_from_socket(client, reader).rfind("TX id=2 ", 0) == 0);
        CHECK_EQ(recv_line_from_socket(client, reader), std::string("END"));

        CHECK_TRUE(client.send_all("VERIFY_LEDGER\n").ok());
        CHECK_TRUE(recv_line_from_socket(client, reader).rfind("OK VERIFY_LEDGER VALID count=2 head=", 0) == 0);

        CHECK_TRUE(client.send_all("QUIT\n").ok());
        CHECK_EQ(recv_line_from_socket(client, reader), std::string("OK QUIT BYE"));
    }

    // Concurrent clients firing simultaneous transfers over loopback TCP.
    {
        constexpr std::size_t kClients = 4;
        StartBarrier barrier(kClients);
        std::atomic<int> ok_count{0};
        std::atomic<int> fail_count{0};

        std::vector<std::thread> clients;
        clients.reserve(kClients);
        for (std::size_t i = 0; i < kClients; ++i) {
            clients.emplace_back([&]() {
                auto c_res = TcpSocket::connect_tcp("127.0.0.1", port);
                if (!c_res.ok()) {
                    ++fail_count;
                    return;
                }
                TcpSocket sock = std::move(c_res.value());
                (void)sock.set_recv_timeout(5000);
                LineReader reader;
                barrier.arrive_and_wait();
                if (!sock.send_all("TRANSFER alice bob 100\nQUIT\n").ok()) {
                    ++fail_count;
                    return;
                }
                const std::string reply = recv_line_from_socket(sock, reader);
                const std::string bye = recv_line_from_socket(sock, reader);
                if (reply.rfind("OK TRANSFER ", 0) == 0 && bye == "OK QUIT BYE") {
                    ++ok_count;
                } else {
                    ++fail_count;
                }
            });
        }
        for (auto& t : clients) {
            t.join();
        }
        CHECK_EQ(fail_count.load(), 0);
        CHECK_EQ(ok_count.load(), static_cast<int>(kClients));
        CHECK_EQ(engine.get_balance("alice").value().balance_minor, int64_t{0});
        CHECK_EQ(engine.get_balance("bob").value().balance_minor, int64_t{1000});
        CHECK_TRUE(engine.verify_ledger().value().valid);
    }

    // Oversized line triggers ERR LINE_TOO_LONG.
    {
        auto c_res = TcpSocket::connect_tcp("127.0.0.1", port);
        CHECK_TRUE(c_res.ok());
        TcpSocket sock = std::move(c_res.value());
        CHECK_TRUE(sock.set_recv_timeout(5000).ok());
        LineReader reader;
        const std::string oversize(LineReader::kMaxLineLength + 10, 'X');
        CHECK_TRUE(sock.send_all(oversize + "\n").ok());
        const std::string reply = recv_line_from_socket(sock, reader);
        CHECK_TRUE(reply.rfind("ERR LINE_TOO_LONG ", 0) == 0);
    }

    // Graceful shutdown with an idle connected client completes promptly.
    {
        auto idle_res = TcpSocket::connect_tcp("127.0.0.1", port);
        CHECK_TRUE(idle_res.ok());
        TcpSocket idle_client = std::move(idle_res.value());
        CHECK_TRUE(idle_client.set_recv_timeout(5000).ok());
        LineReader reader;
        CHECK_TRUE(idle_client.send_all("PING\n").ok());
        CHECK_EQ(recv_line_from_socket(idle_client, reader), std::string("OK PING PONG"));

        server.stop();
        CHECK_TRUE(!server.is_running());
    }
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
    run_test("engine_validation_and_overflow", test_engine_validation_and_overflow);
    run_test("double_spend_stress_10_threads", test_double_spend_stress_10_threads);
    run_test("deadlock_bidirectional_stress", test_deadlock_bidirectional_stress);
    run_test("hash_chain_tamper_detection", test_hash_chain_tamper_detection);
    run_test("aml_threshold_velocity_and_rollback", test_aml_threshold_velocity_and_rollback);
    run_test("protocol_parser_all_commands_and_edge_cases", test_protocol_parser_all_commands_and_edge_cases);
    run_test("protocol_formatter_and_dispatcher_wire_output", test_protocol_formatter_and_dispatcher_wire_output);
    run_test("line_reader_framing_edge_cases", test_line_reader_framing_edge_cases);
    run_test("tcp_server_end_to_end_and_concurrency", test_tcp_server_end_to_end_and_concurrency);

    if (g_failures > 0) {
        std::cerr << g_failures << " test(s) failed.\n";
        return 1;
    }
    std::cout << "All Phase 1-5 tests passed.\n";
    return 0;
}
