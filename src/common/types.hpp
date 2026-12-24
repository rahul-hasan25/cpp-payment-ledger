#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace ledger {

inline constexpr std::string_view kGenesisHash = "GENESIS";
inline constexpr std::size_t kSha256HexLength = 64;
inline constexpr std::size_t kMaxAccountIdLength = 32;
inline constexpr int kDefaultQueryLimit = 50;
inline constexpr int kMaxQueryLimit = 500;

enum class TxType {
    Opening,
    Transfer,
};

inline constexpr std::string_view to_string(TxType type) noexcept {
    switch (type) {
        case TxType::Opening:
            return "OPENING";
        case TxType::Transfer:
            return "TRANSFER";
    }
    return "UNKNOWN";
}

inline std::optional<TxType> parse_tx_type(std::string_view text) noexcept {
    if (text == "OPENING") {
        return TxType::Opening;
    }
    if (text == "TRANSFER") {
        return TxType::Transfer;
    }
    return std::nullopt;
}

enum class TxStatus {
    Cleared,
    Flagged,
};

inline constexpr std::string_view to_string(TxStatus status) noexcept {
    switch (status) {
        case TxStatus::Cleared:
            return "CLEARED";
        case TxStatus::Flagged:
            return "FLAGGED";
    }
    return "UNKNOWN";
}

inline std::optional<TxStatus> parse_tx_status(std::string_view text) noexcept {
    if (text == "CLEARED") {
        return TxStatus::Cleared;
    }
    if (text == "FLAGGED") {
        return TxStatus::Flagged;
    }
    return std::nullopt;
}

struct Account {
    std::string account_id;
    int64_t balance_minor = 0;
    int64_t created_at_ms = 0;
};

struct Transaction {
    int64_t id = 0;
    std::string prev_hash;
    std::string curr_hash;
    TxType type = TxType::Transfer;
    std::optional<std::string> from_account;
    std::string to_account;
    int64_t amount_minor = 0;
    TxStatus status = TxStatus::Cleared;
    std::optional<std::string> flag_reason;
    int64_t created_at_ms = 0;
};

struct NewTransaction {
    int64_t expected_id = 0;
    std::string prev_hash;
    std::string curr_hash;
    TxType type = TxType::Transfer;
    std::optional<std::string> from_account;
    std::string to_account;
    int64_t amount_minor = 0;
    TxStatus status = TxStatus::Cleared;
    std::optional<std::string> flag_reason;
    int64_t created_at_ms = 0;
};

enum class VerifyFailureReason {
    GenesisMismatch,
    PrevHashMismatch,
    HashMismatch,
};

inline constexpr std::string_view to_string(VerifyFailureReason reason) noexcept {
    switch (reason) {
        case VerifyFailureReason::GenesisMismatch:
            return "GENESIS_MISMATCH";
        case VerifyFailureReason::PrevHashMismatch:
            return "PREV_HASH_MISMATCH";
        case VerifyFailureReason::HashMismatch:
            return "HASH_MISMATCH";
    }
    return "UNKNOWN";
}

struct VerifyResult {
    bool valid = true;
    int64_t checked_count = 0;
    std::string head_hash{kGenesisHash};
    std::optional<int64_t> failed_tx_id;
    std::optional<VerifyFailureReason> reason;
    std::string expected_hash;
    std::string actual_hash;
};

struct EngineConfig {
    std::string db_path = "ledger.db";
    std::size_t read_pool_size = 4;
    int64_t high_amount_threshold_minor = 100000;
    int64_t max_tx_per_window = 5;
    int64_t velocity_window_ms = 60000;
};

}  // namespace ledger
