#pragma once

#include "common/types.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace ledger::aml {

enum class FlagReason {
    HighAmount,
    HighVelocity,
};

inline constexpr std::string_view to_string(FlagReason reason) noexcept {
    switch (reason) {
        case FlagReason::HighAmount:
            return "HIGH_AMOUNT";
        case FlagReason::HighVelocity:
            return "HIGH_VELOCITY";
    }
    return "UNKNOWN";
}

struct ComplianceContext {
    std::string_view from_account;
    std::string_view to_account;
    int64_t amount_minor = 0;
    int64_t prior_transfers_in_window = 0;
    int64_t timestamp_ms = 0;
};

struct ComplianceDecision {
    TxStatus status = TxStatus::Cleared;
    std::optional<std::string> reason;
};

class IComplianceRule {
public:
    virtual ~IComplianceRule() = default;
    virtual std::optional<FlagReason> evaluate(const ComplianceContext& ctx) const = 0;
};

}  // namespace ledger::aml
