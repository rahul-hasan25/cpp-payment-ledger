#include "aml/compliance_rules.hpp"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace ledger::aml {

HighAmountRule::HighAmountRule(int64_t threshold_minor) noexcept
    : threshold_minor_(threshold_minor) {}

std::optional<FlagReason> HighAmountRule::evaluate(const ComplianceContext& ctx) const {
    if (ctx.amount_minor > threshold_minor_) {
        return FlagReason::HighAmount;
    }
    return std::nullopt;
}

HighVelocityRule::HighVelocityRule(int64_t max_transfers_per_window) noexcept
    : max_transfers_per_window_(max_transfers_per_window) {}

std::optional<FlagReason> HighVelocityRule::evaluate(const ComplianceContext& ctx) const {
    if (ctx.prior_transfers_in_window >= max_transfers_per_window_) {
        return FlagReason::HighVelocity;
    }
    return std::nullopt;
}

ComplianceEngine ComplianceEngine::from_config(const EngineConfig& config) {
    ComplianceEngine engine;
    engine.add_rule(std::make_unique<HighAmountRule>(config.high_amount_threshold_minor));
    engine.add_rule(std::make_unique<HighVelocityRule>(config.max_tx_per_window));
    return engine;
}

void ComplianceEngine::add_rule(std::unique_ptr<IComplianceRule> rule) {
    if (rule) {
        rules_.push_back(std::move(rule));
    }
}

ComplianceDecision ComplianceEngine::evaluate(const ComplianceContext& ctx) const {
    std::vector<FlagReason> triggered;
    triggered.reserve(rules_.size());

    for (const auto& rule : rules_) {
        if (const auto flag = rule->evaluate(ctx); flag.has_value()) {
            triggered.push_back(*flag);
        }
    }

    if (triggered.empty()) {
        return ComplianceDecision{TxStatus::Cleared, std::nullopt};
    }

    // Canonical order: HIGH_AMOUNT before HIGH_VELOCITY, deduplicated.
    std::sort(triggered.begin(), triggered.end());
    triggered.erase(std::unique(triggered.begin(), triggered.end()), triggered.end());

    std::string combined;
    for (std::size_t i = 0; i < triggered.size(); ++i) {
        if (i > 0) {
            combined.push_back(',');
        }
        combined.append(to_string(triggered[i]));
    }
    return ComplianceDecision{TxStatus::Flagged, std::move(combined)};
}

}  // namespace ledger::aml
