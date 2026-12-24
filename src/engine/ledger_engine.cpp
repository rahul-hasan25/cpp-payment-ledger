#include "engine/ledger_engine.hpp"
#include "crypto/hash_chain.hpp"

#include <limits>
#include <utility>

namespace ledger {

namespace {

bool is_ascii_account_char(char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') ||
           (ch >= 'a' && ch <= 'z') ||
           (ch >= '0' && ch <= '9') ||
           ch == '_' || ch == '-';
}

int64_t safe_window_start(int64_t now_ms, int64_t window_ms) noexcept {
    if (window_ms <= 0) {
        return now_ms;
    }
    constexpr int64_t kMin = std::numeric_limits<int64_t>::min();
    if (now_ms <= kMin + window_ms) {
        return kMin;
    }
    return now_ms - window_ms;
}

}  // namespace

LedgerEngine::LedgerEngine(
    std::shared_ptr<storage::ILedgerRepository> repository,
    EngineConfig config,
    ClockFn clock
)
    : repository_(std::move(repository)),
      config_(std::move(config)),
      compliance_(aml::ComplianceEngine::from_config(config_)),
      clock_(clock ? std::move(clock) : ClockFn(now_epoch_ms)) {}

bool LedgerEngine::is_valid_account_id(std::string_view account_id) noexcept {
    if (account_id.empty() || account_id.size() > kMaxAccountIdLength) {
        return false;
    }
    for (char ch : account_id) {
        if (!is_ascii_account_char(ch)) {
            return false;
        }
    }
    return true;
}

std::size_t LedgerEngine::stripe_index(std::string_view account_id) noexcept {
    // 64-bit FNV-1a (cross-compiler deterministic, unlike std::hash).
    constexpr uint64_t kFnvOffset = 14695981039346656037ULL;
    constexpr uint64_t kFnvPrime = 1099511628211ULL;
    uint64_t hash = kFnvOffset;
    for (char ch : account_id) {
        hash ^= static_cast<uint64_t>(static_cast<unsigned char>(ch));
        hash *= kFnvPrime;
    }
    return static_cast<std::size_t>(hash % kStripeCount);
}

Result<CreateAccountResult> LedgerEngine::create_account(
    std::string_view account_id,
    int64_t initial_balance_minor
) {
    if (!is_valid_account_id(account_id)) {
        return Result<CreateAccountResult>::failure(
            ErrorCode::InvalidAccountId,
            "account_id must match ^[A-Za-z0-9_-]{1,32}$"
        );
    }
    if (initial_balance_minor < 0) {
        return Result<CreateAccountResult>::failure(
            ErrorCode::InvalidAmount,
            "initial balance must be non-negative"
        );
    }
    if (!repository_) {
        return Result<CreateAccountResult>::failure(ErrorCode::InternalError, "repository not initialized");
    }

    const std::size_t stripe = stripe_index(account_id);
    std::lock_guard<std::mutex> stripe_guard(account_stripes_[stripe]);
    std::lock_guard<std::mutex> writer_guard(writer_mutex_);

    auto session_res = repository_->begin_write_session();
    if (!session_res) {
        return Result<CreateAccountResult>::failure(session_res.error());
    }
    storage::IWriteSession& session = *session_res.value();

    const int64_t now_ms = clock_();
    if (auto ins = session.insert_account(account_id, initial_balance_minor, now_ms); !ins) {
        return Result<CreateAccountResult>::failure(ins.error());
    }

    std::optional<int64_t> opening_tx_id;
    if (initial_balance_minor > 0) {
        auto next_id_res = session.next_transaction_id();
        if (!next_id_res) {
            return Result<CreateAccountResult>::failure(next_id_res.error());
        }
        auto prev_hash_res = session.latest_transaction_hash();
        if (!prev_hash_res) {
            return Result<CreateAccountResult>::failure(prev_hash_res.error());
        }

        NewTransaction opening;
        opening.expected_id = next_id_res.value();
        opening.prev_hash = std::move(prev_hash_res.value());
        opening.type = TxType::Opening;
        opening.from_account = std::nullopt;
        opening.to_account = std::string(account_id);
        opening.amount_minor = initial_balance_minor;
        opening.status = TxStatus::Cleared;
        opening.flag_reason = std::nullopt;
        opening.created_at_ms = now_ms;
        opening.curr_hash = crypto::compute_transaction_hash(opening);

        auto tx_res = session.insert_transaction(opening);
        if (!tx_res) {
            return Result<CreateAccountResult>::failure(tx_res.error());
        }
        opening_tx_id = tx_res.value().id;
    }

    if (auto commit_res = session.commit(); !commit_res) {
        return Result<CreateAccountResult>::failure(commit_res.error());
    }

    CreateAccountResult out;
    out.account = Account{std::string(account_id), initial_balance_minor, now_ms};
    out.opening_tx_id = opening_tx_id;
    return Result<CreateAccountResult>::success(std::move(out));
}

Result<Account> LedgerEngine::get_balance(std::string_view account_id) const {
    if (!is_valid_account_id(account_id)) {
        return Result<Account>::failure(
            ErrorCode::InvalidAccountId,
            "account_id must match ^[A-Za-z0-9_-]{1,32}$"
        );
    }
    if (!repository_) {
        return Result<Account>::failure(ErrorCode::InternalError, "repository not initialized");
    }
    return repository_->get_account(account_id);
}

Result<TransferResult> LedgerEngine::transfer(
    std::string_view from_account,
    std::string_view to_account,
    int64_t amount_minor
) {
    if (!is_valid_account_id(from_account) || !is_valid_account_id(to_account)) {
        return Result<TransferResult>::failure(
            ErrorCode::InvalidAccountId,
            "account_id must match ^[A-Za-z0-9_-]{1,32}$"
        );
    }
    if (from_account == to_account) {
        return Result<TransferResult>::failure(
            ErrorCode::SelfTransfer,
            "source and destination accounts must differ"
        );
    }
    if (amount_minor <= 0) {
        return Result<TransferResult>::failure(
            ErrorCode::InvalidAmount,
            "transfer amount must be positive"
        );
    }
    if (!repository_) {
        return Result<TransferResult>::failure(ErrorCode::InternalError, "repository not initialized");
    }

    return with_account_stripes(from_account, to_account, [&]() -> Result<TransferResult> {
        std::lock_guard<std::mutex> writer_guard(writer_mutex_);

        auto session_res = repository_->begin_write_session();
        if (!session_res) {
            return Result<TransferResult>::failure(session_res.error());
        }
        storage::IWriteSession& session = *session_res.value();

        auto from_res = session.get_account(from_account);
        if (!from_res) {
            return Result<TransferResult>::failure(from_res.error());
        }
        auto to_res = session.get_account(to_account);
        if (!to_res) {
            return Result<TransferResult>::failure(to_res.error());
        }

        const int64_t from_balance = from_res.value().balance_minor;
        const int64_t to_balance = to_res.value().balance_minor;

        if (from_balance < amount_minor) {
            return Result<TransferResult>::failure(ErrorCode::InsufficientFunds, "insufficient funds");
        }
        if (to_balance > std::numeric_limits<int64_t>::max() - amount_minor) {
            return Result<TransferResult>::failure(ErrorCode::AmountOverflow, "destination balance overflow");
        }

        const int64_t now_ms = clock_();
        const int64_t window_start = safe_window_start(now_ms, config_.velocity_window_ms);
        auto prior_res = session.count_recent_outgoing_transfers(from_account, window_start);
        if (!prior_res) {
            return Result<TransferResult>::failure(prior_res.error());
        }

        const aml::ComplianceContext aml_ctx{
            from_account,
            to_account,
            amount_minor,
            prior_res.value(),
            now_ms,
        };
        const aml::ComplianceDecision decision = compliance_.evaluate(aml_ctx);

        const int64_t new_from_balance = from_balance - amount_minor;
        const int64_t new_to_balance = to_balance + amount_minor;

        if (auto upd_from = session.update_account_balance(from_account, new_from_balance); !upd_from) {
            return Result<TransferResult>::failure(upd_from.error());
        }
        if (auto upd_to = session.update_account_balance(to_account, new_to_balance); !upd_to) {
            return Result<TransferResult>::failure(upd_to.error());
        }

        auto next_id_res = session.next_transaction_id();
        if (!next_id_res) {
            return Result<TransferResult>::failure(next_id_res.error());
        }
        auto prev_hash_res = session.latest_transaction_hash();
        if (!prev_hash_res) {
            return Result<TransferResult>::failure(prev_hash_res.error());
        }

        NewTransaction tx;
        tx.expected_id = next_id_res.value();
        tx.prev_hash = std::move(prev_hash_res.value());
        tx.type = TxType::Transfer;
        tx.from_account = std::string(from_account);
        tx.to_account = std::string(to_account);
        tx.amount_minor = amount_minor;
        tx.status = decision.status;
        tx.flag_reason = decision.reason;
        tx.created_at_ms = now_ms;
        tx.curr_hash = crypto::compute_transaction_hash(tx);

        auto ins_res = session.insert_transaction(tx);
        if (!ins_res) {
            return Result<TransferResult>::failure(ins_res.error());
        }

        if (auto commit_res = session.commit(); !commit_res) {
            return Result<TransferResult>::failure(commit_res.error());
        }

        return Result<TransferResult>::success(
            TransferResult{std::move(ins_res.value()), new_from_balance, new_to_balance}
        );
    });
}

Result<std::vector<Transaction>> LedgerEngine::get_history(std::string_view account_id, int limit) const {
    if (!is_valid_account_id(account_id)) {
        return Result<std::vector<Transaction>>::failure(
            ErrorCode::InvalidAccountId,
            "account_id must match ^[A-Za-z0-9_-]{1,32}$"
        );
    }
    if (limit < 1 || limit > kMaxQueryLimit) {
        return Result<std::vector<Transaction>>::failure(
            ErrorCode::InvalidLimit,
            "limit must be between 1 and 500"
        );
    }
    if (!repository_) {
        return Result<std::vector<Transaction>>::failure(ErrorCode::InternalError, "repository not initialized");
    }
    return repository_->get_history(account_id, limit);
}

Result<std::vector<Transaction>> LedgerEngine::get_flags(int limit) const {
    if (limit < 1 || limit > kMaxQueryLimit) {
        return Result<std::vector<Transaction>>::failure(
            ErrorCode::InvalidLimit,
            "limit must be between 1 and 500"
        );
    }
    if (!repository_) {
        return Result<std::vector<Transaction>>::failure(ErrorCode::InternalError, "repository not initialized");
    }
    return repository_->get_flagged_transactions(limit);
}

Result<VerifyResult> LedgerEngine::verify_ledger() const {
    if (!repository_) {
        return Result<VerifyResult>::failure(ErrorCode::InternalError, "repository not initialized");
    }

    VerifyResult result;
    result.valid = true;
    result.checked_count = 0;
    result.head_hash = std::string(kGenesisHash);

    std::string expected_prev(kGenesisHash);
    bool is_first = true;

    auto scan_res = repository_->for_each_transaction_ordered([&](const Transaction& tx) -> bool {
        ++result.checked_count;

        if (is_first) {
            if (tx.prev_hash != kGenesisHash) {
                result.valid = false;
                result.failed_tx_id = tx.id;
                result.reason = VerifyFailureReason::GenesisMismatch;
                result.expected_hash = std::string(kGenesisHash);
                result.actual_hash = tx.prev_hash;
                return false;
            }
            is_first = false;
        } else {
            if (!crypto::constant_time_hex_equal(tx.prev_hash, expected_prev)) {
                result.valid = false;
                result.failed_tx_id = tx.id;
                result.reason = VerifyFailureReason::PrevHashMismatch;
                result.expected_hash = expected_prev;
                result.actual_hash = tx.prev_hash;
                return false;
            }
        }

        const std::string recomputed = crypto::compute_transaction_hash(tx);
        if (!crypto::constant_time_hex_equal(tx.curr_hash, recomputed)) {
            result.valid = false;
            result.failed_tx_id = tx.id;
            result.reason = VerifyFailureReason::HashMismatch;
            result.expected_hash = recomputed;
            result.actual_hash = tx.curr_hash;
            return false;
        }

        expected_prev = tx.curr_hash;
        result.head_hash = tx.curr_hash;
        return true;
    });

    if (!scan_res) {
        return Result<VerifyResult>::failure(scan_res.error());
    }

    return Result<VerifyResult>::success(std::move(result));
}

}  // namespace ledger
