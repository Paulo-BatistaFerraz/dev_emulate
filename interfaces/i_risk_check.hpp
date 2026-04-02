#pragma once
#include "i_order.hpp"

// Chain of Responsibility contract.
// RiskPipeline runs each check in sequence.
// Adding a new check = new file that implements this. Zero edits elsewhere.
//
// Implementors: PositionCheck, NotionalCheck, OrderRateCheck, KillSwitchCheck
//
// Rule: check() must be noexcept. A throwing risk check halts order flow.
//       Return RiskResult::REJECT with a reason code instead.

enum class RiskResult : uint8_t {
    Pass,
    Reject,
    HardStop   // triggers kill switch — halts all sends
};

struct RiskContext {
    double   net_position;
    double   notional_exposure;
    uint32_t order_rate_per_sec;
    bool     kill_switch_armed;
};

struct IRiskCheck {
    virtual RiskResult check(const IOrder&      order,
                             const RiskContext&  ctx) noexcept = 0;
    virtual const char* name() const noexcept = 0;

    virtual ~IRiskCheck() = default;
};
