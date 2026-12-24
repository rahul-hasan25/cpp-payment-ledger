#pragma once

#include "aml/compliance_rule.hpp"
#include "common/types.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace ledger::aml {

class HighAmountRule final : public IComplianceRule {
public:
    explicit HighAmountRule(int64_t threshold_minor) noexcept;
    std::optional<FlagReason> evaluate(const ComplianceContext& ctx) const override;

private:
    int64_t threshold_minor_;
};

class HighVelocityRule final : public IComplianceRule {
public:
    explicit HighVelocityRule(int64_t max_transfers_per_window) noexcept;
    std::optional<FlagReason> evaluate(const ComplianceContext& ctx) const override;

private:
    int64_t max_transfers_per_window_;
};

class ComplianceEngine {
public:
    ComplianceEngine() = default;

    static ComplianceEngine from_config(const EngineConfig& config);

    void add_rule(std::unique_ptr<IComplianceRule> rule);
    ComplianceDecision evaluate(const ComplianceContext& ctx) const;

private:
    std::vector<std::unique_ptr<IComplianceRule>> rules_;
};

}  // namespace ledger::aml
