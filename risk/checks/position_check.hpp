#pragma once
#include "../../interfaces/i_risk_check.hpp"

// Chain of Responsibility: link 1
// Rejects if net position would exceed the configured hard limit.

class PositionCheck final : public IRiskCheck {
public:
    explicit PositionCheck(double max_position)
        : max_position_(max_position) {}

    RiskResult check(const IOrder&     order,
                     const RiskContext& ctx) noexcept override {
        if (ctx.net_position > max_position_) {
            return RiskResult::Reject;
        }
        return RiskResult::Pass;
    }

    const char* name() const noexcept override { return "PositionCheck"; }

private:
    double max_position_;
};
