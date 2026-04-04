#pragma once
// =============================================================================
// risk/checks/drawdown_check.hpp
// =============================================================================
//
// Drawdown-based kill switch trigger.
//
// WHAT IS A DRAWDOWN LIMIT?
// --------------------------
// A drawdown limit is a maximum tolerated loss from a reference point
// (usually start-of-day P&L or peak P&L). When losses exceed this threshold,
// trading is halted automatically.
//
// This check monitors ctx.notional_exposure as a proxy for drawdown severity.
//
// NOTE on the ctx.notional_exposure proxy:
//   In a production system, DrawdownCheck would receive the actual realized
//   P&L from PnlCalculator (e.g., via a reference to the calculator, checking
//   calculator.realizedPnl() < -max_drawdown_).
//
//   In this implementation, we use ctx.notional_exposure because:
//     (a) The RiskContext doesn't include a P&L field (that's a reasonable
//         extension: add realized_pnl to RiskContext and populate it in the OMS).
//     (b) For simulation purposes, notional exposure can serve as a rough proxy
//         for risk magnitude.
//
//   For production, the recommended approach is:
//     - Add `double realized_pnl` to RiskContext
//     - Populate it from PnlCalculator::realizedPnl() in the OMS risk loop
//     - Change check logic to: if (ctx.realized_pnl < -max_drawdown_) arm
//
// DIFFERENCE FROM POSITION / NOTIONAL CHECKS
// --------------------------------------------
// The other checks (PositionCheck, NotionalCheck) are SOFT limits:
//   - They reject a single order.
//   - The strategy can retry with a smaller order.
//   - No global halt.
//
// DrawdownCheck is a HARD limit:
//   - It arms the kill switch.
//   - KillSwitchCheck (which always runs last) then returns HardStop.
//   - All trading stops, globally, for this process.
//   - Only an operator can resume (manual disarm).
//
// WHY ARM THE KILL SWITCH RATHER THAN RETURNING HARDSTOP DIRECTLY?
// ------------------------------------------------------------------
// Two-phase design:
//   1. DrawdownCheck.check() → arms the switch, returns PASS
//      (or you could return HardStop directly — both work)
//   2. KillSwitchCheck.check() → sees armed=true, returns HardStop
//
// Advantage of the two-phase approach:
//   - DrawdownCheck arms the switch once, even if check() is called
//     concurrently (the atomic arm is idempotent).
//   - KillSwitchCheck is the single authoritative source of HardStop.
//   - Even if DrawdownCheck is removed from the pipeline, the global
//     g_kill_switch still gates order flow.
//   - Ops can arm g_kill_switch externally WITHOUT going through DrawdownCheck.
//
// The current implementation returns HardStop directly (not just Pass) after
// arming, so the short-circuit happens immediately without waiting for
// KillSwitchCheck to run. This is faster and unambiguous.
//
// =============================================================================

#include "../../interfaces/i_risk_check.hpp"
#include "../kill_switch.hpp"

// Arms the kill switch when cumulative exposure/loss exceeds max_drawdown_.
class DrawdownCheck final : public IRiskCheck {
public:
    // -------------------------------------------------------------------------
    // Constructor.
    //
    // max_drawdown: the threshold at which to arm the kill switch.
    //   Semantics depend on what ctx.notional_exposure represents in your system.
    //   If you extend RiskContext with realized_pnl, use that instead.
    //
    //   Typical values (USD):
    //     Aggressive sim:   100,000.0 ($100k drawdown limit)
    //     Conservative sim:  10,000.0 ($10k drawdown limit)
    //     Institutional:  1,000,000.0 ($1M drawdown limit)
    //
    // ks: reference to the KillSwitch to arm when the limit is breached.
    //   Typically &g_kill_switch (the global instance).
    //   Using a reference (not pointer) because:
    //     - ks is always required (no null is valid)
    //     - Reference makes the non-nullability guarantee explicit
    //     - KillSwitch has no value semantics (atomic member) so no copy issues
    // -------------------------------------------------------------------------
    DrawdownCheck(double max_drawdown, KillSwitch& ks)
        : max_drawdown_(max_drawdown)
        , ks_(ks)
    {}

    // -------------------------------------------------------------------------
    // check()
    //
    // Checks if notional_exposure exceeds max_drawdown_.
    // If yes: arms the kill switch and returns HardStop immediately.
    // If no:  returns Pass.
    //
    // Note: Using ctx.notional_exposure as drawdown proxy.
    // In production, replace with ctx.realized_pnl (see header notes above).
    //
    // Returns:
    //   HardStop if ctx.notional_exposure > max_drawdown_
    //   Pass     otherwise
    // -------------------------------------------------------------------------
    RiskResult check(const IOrder& order, const RiskContext& ctx) noexcept override;

    const char* name() const noexcept override { return "DrawdownCheck"; }

private:
    double      max_drawdown_;   // Threshold above which to halt
    KillSwitch& ks_;             // Kill switch to arm on breach (non-owning ref)
};

// AGENT: done
