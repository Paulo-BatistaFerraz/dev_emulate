#pragma once
// =============================================================================
// risk/pre_trade_checks.hpp
// =============================================================================
//
// Convenience wrapper: owns a standard pre-trade risk pipeline.
//
// WHAT IS PRE-TRADE RISK?
// ------------------------
// Pre-trade risk checks run BEFORE an order is sent to the exchange.
// They enforce limits and constraints intended to prevent:
//   - Position breaches (buying too much of one stock)
//   - Fat-finger errors (accidentally ordering 1,000,000 shares)
//   - Runaway algos (sending 50,000 orders/second due to a bug)
//   - Trading through a kill-switch event (manual halt, drawdown breach)
//
// The alternative — post-trade risk — catches violations AFTER they happen
// (e.g., reconciliation at end of day). Post-trade is necessary but not
// sufficient: you can't un-send an order once it's on the exchange.
//
// Regulatory note: MiFID II (EU), SEC Rule 15c3-5 (US), and FINRA rules
// all REQUIRE pre-trade risk controls for algorithmic trading. This isn't
// optional — it's a legal obligation.
//
// PIPELINE ORDER
// ---------------
// Current pipeline:
//   PositionCheck → KillSwitchCheck
//
// Intended pipeline (after DEV-005):
//   PositionCheck → RateLimitCheck → KillSwitchCheck
//
// Design principle: KillSwitchCheck is ALWAYS last.
// If the kill switch is armed, we want to reject regardless of what other
// checks say. Putting it first would hide the failure reason (we'd always
// see "KillSwitchCheck" instead of the original trigger).
// Putting it last means: if we somehow get through position and rate checks,
// the kill switch is the final gate.
//
// Actually, for true hard-stop behavior, the kill switch should be first
// (to avoid wasting time on other checks when we know we'll stop).
// Current implementation puts it last — this is a performance optimization
// trade-off. On the hot path, the kill switch check is so fast (one atomic
// load) that the ordering doesn't matter much in practice.
//
// =============================================================================
#include "../interfaces/i_risk_check.hpp"
#include "risk_pipeline.hpp"
#include "checks/position_check.hpp"
#include "checks/kill_switch_check.hpp"
// DEV-005: uncomment after implementing RateLimitCheck:
// #include "checks/rate_limit_check.hpp"
#include <memory>

class PreTradeChecks {
public:
    // -------------------------------------------------------------------------
    // Constructor.
    //
    // max_position:  Maximum allowed net position (in shares/contracts).
    //                 e.g., 10000.0 = no more than 10,000 shares net long/short
    //                 PositionCheck uses ctx.net_position > max_position to reject.
    //
    // max_notional:  Maximum allowed single-order notional (qty * price).
    //                 e.g., 1,000,000.0 = no single order > $1M
    //                 Unused directly here (NotionalCheck is a separate check);
    //                 stored for future pipeline extensions.
    //
    // Both limits should be loaded from config, not hardcoded.
    // In production, these come from a risk config file that ops can update
    // without recompiling (and ideally hot-reload without restart).
    // -------------------------------------------------------------------------
    PreTradeChecks(double max_position, double max_notional);

    // -------------------------------------------------------------------------
    // run()
    //
    // Runs the full pre-trade pipeline for the given order and context.
    //
    // Returns:
    //   RiskResult::Pass      — all checks passed, order may proceed to gateway
    //   RiskResult::Reject    — a check rejected the order (soft stop)
    //   RiskResult::HardStop  — kill switch fired, all trading halted
    //
    // On Reject or HardStop, call lastFailure() to get the name of the
    // check that triggered the stop. Log this — it's essential for debugging.
    //
    // Thread safety: Not thread-safe. The OMS calls run() on a single thread.
    // If you need concurrent pre-trade checks, protect with a mutex or use
    // a per-thread pipeline instance.
    //
    // [[nodiscard]]: MUST check the return value. Ignoring RiskResult means
    // orders go out unchecked — a critical bug.
    // -------------------------------------------------------------------------
    [[nodiscard]] RiskResult run(const IOrder& order, const RiskContext& ctx) noexcept;

    // -------------------------------------------------------------------------
    // lastFailure()
    //
    // Returns the name() of the last check that returned non-Pass.
    // Returns nullptr if no failure has occurred yet.
    //
    // Used for logging and alerting:
    //   if (result != RiskResult::Pass) {
    //       logger.warn("Pre-trade reject: {}", checks.lastFailure());
    //   }
    //
    // The returned pointer is stable for the lifetime of this PreTradeChecks
    // instance — it points to a string literal in the check object.
    // -------------------------------------------------------------------------
    [[nodiscard]] const char* lastFailure() const noexcept;

private:
    // -------------------------------------------------------------------------
    // Pipeline: the Chain of Responsibility container.
    // Holds non-owning pointers to the check objects below.
    // The check objects are members of this class (value semantics, no heap).
    // -------------------------------------------------------------------------
    RiskPipeline    pipeline_;

    // -------------------------------------------------------------------------
    // Check objects — owned by value (no heap allocation).
    //
    // Value semantics are deliberate:
    //   - No separate heap allocation for each check
    //   - The pipeline_ holds raw pointers into these members
    //   - This class is non-copyable (pipeline_ pointers would dangle after copy)
    //   - Move is also disabled for the same reason
    //
    // Order in the pipeline (registered in constructor):
    //   1. position_check_     — enforces position limits
    //   2. [rate_check_]       — DEV-005: token bucket rate limiter (not yet active)
    //   3. kill_switch_check_  — final hard stop gate
    // -------------------------------------------------------------------------
    PositionCheck   position_check_;

    // DEV-005: Uncomment after implementing RateLimitCheck
    // RateLimitCheck  rate_check_;

    KillSwitchCheck kill_switch_check_;

    // Stored for reference / future extension
    double max_notional_;
};

// AGENT: done
