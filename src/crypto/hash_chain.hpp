#pragma once

#include "common/types.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace ledger::crypto {

// Builds the unambiguous v1 length-prefixed canonical serialization covered by SHA-256:
// v1|id=<id>|prev=<prev_hash>|type=<OPENING|TRANSFER>|from=<len>:<from_or_empty>|
// to=<len>:<to>|amount=<int64>|status=<CLEARED|FLAGGED>|reason=<len>:<reason_or_empty>|ts=<epoch_ms>
std::string serialize_transaction_v1(
    int64_t id,
    std::string_view prev_hash,
    TxType type,
    std::optional<std::string_view> from_account,
    std::string_view to_account,
    int64_t amount_minor,
    TxStatus status,
    std::optional<std::string_view> flag_reason,
    int64_t created_at_ms
);

std::string serialize_transaction_v1(const Transaction& tx);

std::string compute_transaction_hash(const Transaction& tx);
std::string compute_transaction_hash(const NewTransaction& tx);

// Constant-time comparison across bytes for equal-length hex strings (case-sensitive lowercase).
bool constant_time_hex_equal(std::string_view a, std::string_view b) noexcept;

}  // namespace ledger::crypto
