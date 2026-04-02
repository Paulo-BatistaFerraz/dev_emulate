#pragma once
#include "../../interfaces/i_risk_check.hpp"

// Chain of Responsibility: final link — always runs last.
// If kill switch is armed, nothing goes out. No exceptions.

class KillSwitchCheck final : public IRiskCheck {
public:
    RiskResult check(const IOrder&,
                     const RiskContext& ctx) noexcept override {
        if (ctx.kill_switch_armed) {
            return RiskResult::HardStop;
        }
        return RiskResult::Pass;
    }

    const char* name() const noexcept override { return "KillSwitchCheck"; }
};
