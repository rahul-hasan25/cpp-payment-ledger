#pragma once

#include "aml/compliance_rules.hpp"
#include "common/error.hpp"
#include "common/time_util.hpp"
#include "common/types.hpp"
#include "storage/ledger_repository.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <vector>

namespace ledger {

struct CreateAccountResult {
    Account account;
    std::optional<int64_t> opening_tx_id;
};

struct TransferResult {
    Transaction tx;
    int64_t from_balance_minor = 0;
    int64_t to_balance_minor = 0;
};

class LedgerEngine {
public:
    static constexpr std::size_t kStripeCount = 64;

    LedgerEngine(
        std::shared_ptr<storage::ILedgerRepository> repository,
        EngineConfig config,
        ClockFn clock = now_epoch_ms
    );

    LedgerEngine(const LedgerEngine&) = delete;
    LedgerEngine& operator=(const LedgerEngine&) = delete;
    LedgerEngine(LedgerEngine&&) = delete;
    LedgerEngine& operator=(LedgerEngine&&) = delete;

    static bool is_valid_account_id(std::string_view account_id) noexcept;
    static std::size_t stripe_index(std::string_view account_id) noexcept;

    Result<CreateAccountResult> create_account(
        std::string_view account_id,
        int64_t initial_balance_minor = 0
    );

    Result<Account> get_balance(std::string_view account_id) const;

    Result<TransferResult> transfer(
        std::string_view from_account,
        std::string_view to_account,
        int64_t amount_minor
    );

    Result<std::vector<Transaction>> get_history(
        std::string_view account_id,
        int limit = kDefaultQueryLimit
    ) const;

    Result<std::vector<Transaction>> get_flags(int limit = kDefaultQueryLimit) const;

    Result<VerifyResult> verify_ledger() const;

private:
    // Lock hierarchy (strict DAG):
    //   Level 1: account_stripes_[0..63] (ascending index; deduplicated on collision)
    //   Level 2: writer_mutex_           (serializes BEGIN IMMEDIATE writes & hash-chain append)
    template <typename Fn>
    auto with_account_stripes(std::string_view a, std::string_view b, Fn&& fn) {
        const std::size_t s1 = stripe_index(a);
        const std::size_t s2 = stripe_index(b);
        if (s1 == s2) {
            std::lock_guard<std::mutex> guard(account_stripes_[s1]);
            return fn();
        }
        const std::size_t lo = (s1 < s2) ? s1 : s2;
        const std::size_t hi = (s1 < s2) ? s2 : s1;
        std::scoped_lock<std::mutex, std::mutex> guard(account_stripes_[lo], account_stripes_[hi]);
        return fn();
    }

    std::shared_ptr<storage::ILedgerRepository> repository_;
    EngineConfig config_;
    aml::ComplianceEngine compliance_;
    ClockFn clock_;

    std::array<std::mutex, kStripeCount> account_stripes_;
    std::mutex writer_mutex_;
};

}  // namespace ledger
