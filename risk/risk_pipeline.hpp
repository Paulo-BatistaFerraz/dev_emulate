#pragma once
#include <vector>
#include "../interfaces/i_risk_check.hpp"

// Chain of Responsibility implementation.
// Runs every registered check in order.
// First Reject or HardStop short-circuits the chain.
//
// Adding a new check:
//   1. Create a new file in /checks/ that implements IRiskCheck
//   2. Register it here at startup
//   3. Nothing else changes.
//
// That's the entire extension cost.

class RiskPipeline {
public:
    void addCheck(IRiskCheck* check) {
        checks_.push_back(check);
    }

    RiskResult run(const IOrder& order, const RiskContext& ctx) noexcept {
        for (auto* check : checks_) {
            auto result = check->check(order, ctx);
            if (result != RiskResult::Pass) {
                last_failure_ = check->name();
                return result;
            }
        }
        return RiskResult::Pass;
    }

    const char* lastFailure() const noexcept { return last_failure_; }

private:
    std::vector<IRiskCheck*> checks_;
    const char* last_failure_ = nullptr;
};
