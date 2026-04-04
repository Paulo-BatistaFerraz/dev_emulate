// =============================================================================
// risk/checks/drawdown_check.cpp
// =============================================================================
//
// Implementation of the drawdown-based kill switch trigger.
//
// OVERVIEW
// ---------
// This is one of the most critical checks in the entire risk pipeline.
// Its job is simple: monitor for catastrophic P&L deterioration and
// pull the emergency brake before the loss gets worse.
//
// Simple as it is, this check represents years of painful industry lessons:
//   - Knight Capital (2012): $440M lost in 45 minutes. No automated drawdown halt.
//   - Societe Generale (2008): €4.9B loss from a rogue trader. Automated
//     controls would have fired much earlier had they existed.
//   - MF Global (2011): $1.6B missing from segregated customer accounts.
//     Inadequate automated position/exposure monitoring.
//
// A drawdown check that fires at $100k of loss is not a "nice to have" —
// it's the difference between a bad day and a catastrophic event.
//
// HOW IT FITS IN THE PIPELINE
// ----------------------------
// DrawdownCheck is typically positioned BEFORE KillSwitchCheck:
//
//   PositionCheck → [RateLimitCheck] → DrawdownCheck → KillSwitchCheck
//
// Flow when drawdown is breached:
//   1. DrawdownCheck.check() runs, detects ctx.notional_exposure > max_drawdown_
//   2. DrawdownCheck.check() calls ks_.arm() — sets the global kill switch
//   3. DrawdownCheck.check() returns HardStop immediately (short-circuits pipeline)
//   4. run() on the pipeline sees HardStop, sets lastFailure_ = "DrawdownCheck"
//   5. No subsequent orders even reach KillSwitchCheck
//
// For subsequent orders (after the switch is armed):
//   1. PositionCheck runs, probably passes (it doesn't know about kill switch)
//   2. KillSwitchCheck runs, sees armed=true, returns HardStop
//   3. lastFailure_ = "KillSwitchCheck"
//
// This means: the FIRST breach shows "DrawdownCheck" as the cause.
//             SUBSEQUENT orders show "KillSwitchCheck" as the cause.
// Both behaviors are correct and informative.
//
// PRODUCTION NOTE: USING REALIZED P&L INSTEAD OF NOTIONAL EXPOSURE
// ------------------------------------------------------------------
// The current implementation uses ctx.notional_exposure as the drawdown proxy.
// This is a design simplification for the emulator.
//
// In a real system:
//   1. Add `double realized_pnl` to struct RiskContext (in i_risk_check.hpp)
//   2. Populate it in the OMS risk loop before calling pipeline_.run():
//        ctx.realized_pnl = pnl_calculator_.realizedPnl();
//   3. Change the check condition to:
//        if (ctx.realized_pnl < -max_drawdown_) { ... }
//      (negative because losses are negative in our cash-flow P&L model)
//
// You might also want a separate "unrealized drawdown" check:
//   if (ctx.realized_pnl + ctx.unrealized_pnl < -max_drawdown_) { ... }
// This catches situations where you're sitting on a large open loss
// even if you haven't closed it yet. More aggressive, but more correct.
//
// =============================================================================

#include "drawdown_check.hpp"

// =============================================================================
// check()
// =============================================================================
//
// Core logic: single comparison, arm if exceeded, return HardStop.
//
// This function is deliberately simple. Drawdown limit logic should be
// transparent and auditable — not clever. The simpler this function is,
// the harder it is to introduce a subtle bug that defeats the protection.
//
// Parameters:
//   order: ignored (we only care about portfolio-level exposure, not this order)
//   ctx:   RiskContext with notional_exposure as the drawdown proxy
//
// Returns:
//   RiskResult::HardStop if exposure exceeds max_drawdown_
//   RiskResult::Pass     otherwise
//
// Side effect when breaching:
//   ks_.arm() is called, which:
//     - Sets the global kill switch armed flag (atomic, memory_order_release)
//     - Records the timestamp (armed_at_ns_)
//     - Increments arm_count_
//
// The kill switch arm is idempotent — calling arm() multiple times is safe.
// In practice, after the first arm, subsequent orders will be rejected by
// KillSwitchCheck before they reach DrawdownCheck. But if somehow DrawdownCheck
// runs again while armed, the re-arm is harmless (it just updates the timestamp).
//
// Thread safety:
//   check() is called on the OMS thread.
//   ks_.arm() uses atomic operations — safe to call from any thread.
//   But this check itself is not thread-safe for concurrent calls
//   (two threads could both see exposure > limit and both try to arm — fine,
//    because arm() is idempotent).
// =============================================================================
RiskResult DrawdownCheck::check(const IOrder& order, const RiskContext& ctx) noexcept {
    // Suppress unused parameter warning (we don't use the order object —
    // drawdown is a portfolio-level metric, not per-order).
    (void)order;

    // -------------------------------------------------------------------------
    // Check: does current exposure/loss exceed the configured limit?
    //
    // ctx.notional_exposure > max_drawdown_ is the trigger condition.
    //
    // In production, this would be:
    //   ctx.realized_pnl < -max_drawdown_   (P&L has gone negative by more than limit)
    // or:
    //   (ctx.realized_pnl + ctx.unrealized_pnl) < -max_drawdown_   (total drawdown)
    //
    // The current proxy (notional_exposure as drawdown indicator) is appropriate
    // for the simulation context where RiskContext doesn't yet carry P&L data.
    // -------------------------------------------------------------------------
    if (ctx.notional_exposure > max_drawdown_) {
        // -----------------------------------------------------------------------
        // BREACH DETECTED: Arm the kill switch.
        //
        // arm() is atomic and idempotent:
        //   - Sets armed_ = true (memory_order_release)
        //   - Records armed_at_ns_ (timestamp)
        //   - Increments arm_count_
        //
        // After this call, any thread checking g_kill_switch.isArmed()
        // will observe true (due to acquire semantics on the read side).
        //
        // We arm BEFORE returning HardStop to ensure the switch is armed
        // even in the unlikely event that the return value is ignored by
        // a buggy caller. Defense in depth.
        // -----------------------------------------------------------------------
        ks_.arm();

        // -----------------------------------------------------------------------
        // Return HardStop to immediately short-circuit the pipeline.
        //
        // We could also return Pass and let KillSwitchCheck handle the halt
        // (since we just armed the switch). The HardStop return is more
        // direct — it doesn't rely on KillSwitchCheck being downstream.
        //
        // This matters if someone reorganizes the pipeline and accidentally
        // puts KillSwitchCheck before DrawdownCheck — returning HardStop
        // directly ensures the halt regardless of pipeline ordering.
        // -----------------------------------------------------------------------
        return RiskResult::HardStop;
    }

    // Exposure within limits — allow the order to proceed
    return RiskResult::Pass;
}

// =============================================================================
// DESIGN NOTES — Drawdown Monitoring Best Practices
// =============================================================================
//
// ABSOLUTE VS. RELATIVE DRAWDOWN
// --------------------------------
// Two common ways to define the drawdown limit:
//
//   ABSOLUTE: "Stop if I've lost more than $X today."
//     Simple, clear. Independent of starting capital.
//     Example: max_drawdown = $100,000
//     This check: realized_pnl < -100,000
//
//   RELATIVE: "Stop if I've lost more than X% of starting capital."
//     Scales with position size. Better for variable-capital strategies.
//     Example: max_drawdown_pct = 0.05 (5% of $10M = $500k)
//     This check: realized_pnl < -(starting_capital * max_drawdown_pct)
//
//   PEAK-TO-TROUGH: "Stop if I've fallen more than X% from my high-water mark."
//     Standard in hedge fund risk management.
//     More complex: requires tracking peak_realized_pnl separately.
//     Example: stop if (current_pnl - peak_pnl) / starting_capital < -0.05
//
// This implementation uses absolute drawdown. For relative/peak-to-trough,
// you'd add more state to DrawdownCheck (starting_capital, peak_pnl).
//
//
// INTRADAY VS. RUNNING DRAWDOWN
// ------------------------------
// Intraday: Reset the reference at start of each trading day.
//   "How much have I lost TODAY?"
//   Common for day-trading strategies.
//   Implementation: the OMS calls pnl_calculator_.reset() at market open.
//
// Running: Never reset. Cumulative loss from inception.
//   "How much have I lost since the strategy started?"
//   Common for slower strategies where daily resets would be too permissive.
//   More conservative — a bad week shows up as a bad running number.
//
// Most risk systems use both:
//   Tight intraday limit: stops algo if today goes badly.
//   Wider running limit: safety net for cumulative multi-day deterioration.
//
//
// WHO GETS NOTIFIED WHEN THE SWITCH FIRES?
// ------------------------------------------
// In a production system, arm() would trigger:
//   1. Alert to risk ops (pager/Slack): "Kill switch armed at 14:32:07"
//   2. Log entry with: arm_count, armed_at_ns, last fill, last mark, P&L
//   3. Optional: email to trader/PM
//   4. Optional: cancel all open orders (separate "cancel-on-disconnect" flow)
//
// This class doesn't handle notifications — it's a pure risk check.
// Notification logic belongs in an AlertManager or EventBus layer.
//
//
// WHAT HAPPENS TO OPEN ORDERS WHEN THE SWITCH FIRES?
// ----------------------------------------------------
// The kill switch prevents NEW orders from going out.
// It does NOT automatically cancel EXISTING open orders on the exchange.
//
// Existing open orders continue to work and can fill.
// To cancel them, you need a separate "cancel-on-halt" flow:
//
//   1. Detect kill switch armed (in the event loop or a monitoring thread).
//   2. Pull all open orders from the OMS.
//   3. Send cancel requests for each.
//   4. Wait for confirmations (or timeout and consider them cancelled).
//
// This is called "order book squaring" and is a standard part of the
// kill switch operational runbook.
//
// Note: Even cancel requests go through the risk pipeline! If the kill
// switch is armed, cancel requests are also blocked!
//
// Solution: KillSwitchCheck should allow Cancel messages through.
// Extend IRiskCheck to pass the order TYPE (or add a RiskContext flag):
//   if (ctx.kill_switch_armed && order.isCancelRequest()) return Pass;
//   if (ctx.kill_switch_armed) return HardStop;
//
// This nuance is left as a future improvement (DEV-008 or similar).
//
// =============================================================================

// AGENT: done
