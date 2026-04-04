// =============================================================================
// risk/pre_trade_checks.cpp
// =============================================================================
//
// Pre-trade risk pipeline implementation.
//
// PHILOSOPHY OF PRE-TRADE RISK
// ==============================
//
// The core insight: every risk system is fighting two opposite failure modes.
//
//   FAILURE MODE A: Risk check too LOOSE
//     → Orders that should be rejected get through.
//     → Results in: position breaches, fat-finger losses, exchange fines,
//       runaway algo disasters (e.g., Knight Capital 2012: $440M in 45 minutes).
//
//   FAILURE MODE B: Risk check too TIGHT
//     → Orders that should go through get rejected.
//     → Results in: missed opportunities, frustrated traders,
//       potentially breaking hedges (a rejected hedge leg leaves you EXPOSED).
//
// The kill switch is the ultimate expression of failure mode B acceptability:
// "We'd rather reject every order in the universe than let one bad order through."
// That trade-off is correct for catastrophic scenarios (system malfunction)
// but not for routine limit checks (where a rejection should be a warning,
// not a total halt).
//
// This pipeline runs three checks:
//
//   1. PositionCheck
//      Soft limit. Rejects a single order if it would breach the position limit.
//      Does NOT arm the kill switch — just says "not this order."
//      An order can be rejected while the strategy continues to trade.
//
//      Example: Position limit is 10,000 shares. Current net is 9,500.
//      A buy order for 1,000 would bring us to 10,500 → Rejected.
//      A buy order for 400 → Passes (10,500 → wait, still exceeds... 9,900 < 10,000 → passes).
//
//   2. [RateLimitCheck — DEV-005, not yet active]
//      Soft limit. Rejects if we're sending too many orders per second.
//      Token-bucket algorithm allows short bursts while capping sustained rate.
//      An over-rate rejection is transient — wait a tick and retry.
//
//   3. KillSwitchCheck
//      Hard stop. If the kill switch is armed, NOTHING goes out. No recovery.
//      The arm is set by DrawdownCheck, external signal, or manual operator action.
//      Only an explicit operator disarm (not automated) restores order flow.
//
// THE CHAIN OF RESPONSIBILITY PATTERN
// =====================================
// The pipeline is a Chain of Responsibility (GoF behavioral pattern):
//   - Each check is a "handler" in the chain.
//   - A handler either handles the request (returns non-Pass and short-circuits)
//     or passes it to the next handler.
//   - The chain terminates at the end (all checks pass) or at the first failure.
//
// Benefits of this pattern for risk:
//   - Adding a new check = new file, zero changes to existing checks.
//   - Order of checks is explicit and configurable at construction time.
//   - Each check is independently testable (unit test each in isolation).
//   - The pipeline itself is testable with mock checks.
//
// Anti-patterns avoided:
//   - Big switch/if-else on check type: would require modifying the switch for
//     each new check, violating Open/Closed Principle.
//   - Monolithic risk function: hard to test, hard to modify, easy to break.
//   - Reflection-based registration: complex, slow, non-obvious.
//
// =============================================================================

#include "pre_trade_checks.hpp"

// =============================================================================
// Constructor
// =============================================================================
//
// Initializes the check objects and registers them with the pipeline.
//
// The pipeline holds raw non-owning pointers into the check member objects.
// This is safe because:
//   - The check objects are members of PreTradeChecks (same lifetime).
//   - PreTradeChecks is non-copyable (pointers would dangle after a copy).
//   - The pipeline never stores or outlives this PreTradeChecks instance.
//
// IMPORTANT: The order of addCheck() calls defines the order checks run.
// Always add KillSwitchCheck LAST.
//
// max_position: forwarded to PositionCheck constructor.
//   PositionCheck rejects if ctx.net_position > max_position.
//   Units: shares (for equities), contracts (for futures), etc.
//   Typical values: 10,000 (conservative retail sim), 100,000 (institutional).
//
// max_notional: stored for future use (NotionalCheck integration, DEV-006?).
//   Not passed to any current check — PositionCheck operates on share count,
//   not dollar value. To add a NotionalCheck, you'd:
//     1. Create risk/checks/notional_check.hpp (see provided stub)
//     2. Add notional_check_(max_notional) member initialization
//     3. Uncomment: pipeline_.addCheck(&notional_check_)
//
// =============================================================================
PreTradeChecks::PreTradeChecks(double max_position, double max_notional)
    : position_check_(max_position)
    , max_notional_(max_notional)
{
    // -------------------------------------------------------------------------
    // Register checks in the desired execution order.
    //
    // Order rationale:
    //   1. PositionCheck first: most common rejection reason.
    //      Rejecting early avoids spending time on later checks.
    //      In normal operation, this is the check most likely to fire.
    //
    //   2. DEV-005: RateLimitCheck goes here (between position and kill switch).
    //      Rate limit is a soft, transient rejection — retry is appropriate.
    //      It must come BEFORE the kill switch so that rate limit rejects don't
    //      look like hard stops in the logs.
    //
    //   3. KillSwitchCheck last: unconditional hard stop.
    //      Even if position and rate checks pass, kill switch veto is final.
    //      We run it last to maintain proper lastFailure() semantics:
    //      if the kill switch fires, the log shows "KillSwitchCheck" as cause.
    // -------------------------------------------------------------------------
    pipeline_.addCheck(&position_check_);

    // DEV-005: add rate_check_ here between position and kill switch.
    // Uncomment once RateLimitCheck is implemented:
    //   pipeline_.addCheck(&rate_check_);
    //
    // Configuration suggestion: max_rate_per_sec from same config file
    // as max_position and max_notional. Example:
    //   rate_check_ = RateLimitCheck(config.max_order_rate_per_sec);
    //
    // Typical values:
    //   Conservative sim: 100 orders/sec
    //   Aggressive HFT:   5,000 orders/sec
    //   Exchange limit:   varies (10,000 for NASDAQ)
    // Always set BELOW the exchange limit with a safety margin.

    pipeline_.addCheck(&kill_switch_check_);
}

// =============================================================================
// run()
// =============================================================================
//
// Delegates to the pipeline's run() method.
// The pipeline runs all registered checks in order, short-circuiting on the
// first non-Pass result.
//
// This thin wrapper exists because:
//   1. PreTradeChecks owns the check objects (lifecycle management).
//   2. Callers shouldn't need to know about the pipeline internals.
//   3. Future instrumentation (timing, metrics, logging) goes here,
//      not in the pipeline itself.
//
// On hot path performance:
//   - In normal operation (all Pass), cost is:
//       2 virtual function calls + 2 comparisons + 1 atomic load
//   - Each virtual call is ~1-3ns on a modern x86 (branch predictor helps).
//   - Total: ~5-10ns for the full pipeline in the Pass case.
//   - Well within the latency budget for a sub-microsecond order path.
//
// After adding RateLimitCheck (DEV-005), add 1 more virtual call +
// the token bucket math (~1 steady_clock call + 2 arithmetic ops).
// Expect to add ~50-100ns total (steady_clock is the dominant cost).
// =============================================================================
RiskResult PreTradeChecks::run(const IOrder& order, const RiskContext& ctx) noexcept {
    // Delegate to the chain of responsibility
    return pipeline_.run(order, ctx);
}

// =============================================================================
// lastFailure()
// =============================================================================
//
// Returns the name of the last check that returned non-Pass.
// Delegates to pipeline_.lastFailure().
//
// The returned C-string is a literal in the check object (e.g., "PositionCheck").
// It is NOT heap-allocated and does NOT need to be freed.
// It is stable for the lifetime of this PreTradeChecks instance.
//
// Returns nullptr if run() has never been called or all calls passed.
// Callers should null-check before logging:
//   const char* failure = checks.lastFailure();
//   if (failure) logger.warn("Risk check failed: {}", failure);
// =============================================================================
const char* PreTradeChecks::lastFailure() const noexcept {
    return pipeline_.lastFailure();
}

// =============================================================================
// DESIGN NOTES — Pre-Trade Risk Philosophy
// =============================================================================
//
// LEGAL AND REGULATORY CONTEXT
// ------------------------------
// Pre-trade risk controls are MANDATORY under:
//
//   SEC Rule 15c3-5 (US, "Market Access Rule", effective 2011):
//     "A broker or dealer with market access ... shall establish, document,
//      and maintain a system of risk management controls and supervisory
//      procedures reasonably designed to manage the financial, regulatory,
//      and other risks of this market access."
//
//     Specifically requires:
//     - Pre-trade controls that prevent orders exceeding capital thresholds
//     - Duplicate order detection
//     - Kill switch functionality ("erroneous order controls")
//
//   MiFID II (EU, effective 2018):
//     Article 17 requires algorithmic traders to have:
//     - Pre-trade risk controls
//     - Kill switch functionality
//     - Circuit breakers for market-wide volatility
//
//   FINRA Rule 3110:
//     Requires supervisory systems including automated compliance monitoring
//     for algorithmic trading.
//
// This is not optional — regulators have fined firms millions of dollars for
// inadequate pre-trade controls. Knight Capital's 2012 $440M loss was partly
// an enforcement focus due to failures in pre-trade risk oversight.
//
//
// THE KNIGHT CAPITAL LESSON (2012)
// ---------------------------------
// Knight Capital Group deployed a new trading system with a bug that caused
// it to continuously buy and sell the same stocks at suboptimal prices.
// In 45 minutes, they lost $440M — almost their entire capital base.
//
// What went wrong:
//   1. A repurposed code path (SMARS) was accidentally left active on live servers.
//   2. When the new system deployed, SMARS started executing stale orders.
//   3. The firm had no real-time P&L monitoring that could auto-halt the system.
//   4. Manual intervention was delayed (people didn't understand what was happening).
//   5. Their kill switch existed but wasn't connected to the automated P&L monitor.
//
// What would have saved them:
//   - A DrawdownCheck that armed the kill switch when losses exceeded $1M.
//   - Real-time P&L monitoring connected to the kill switch.
//   - Automated alerting when order flow spiked to unusual levels.
//   - Proper deployment validation (testing new code on a separate kill-switch domain).
//
// The DrawdownCheck → KillSwitch connection in THIS system is exactly the
// pattern that would have halted Knight Capital's bug in seconds instead of
// 45 minutes.
//
//
// LATENCY VS. COVERAGE TRADE-OFF
// --------------------------------
// Every risk check adds latency. On a 100ns order path:
//   - Each check: ~5-10ns (virtual call + arithmetic)
//   - 3 checks:   ~20-30ns overhead (~20-30% of budget)
//
// For HFT, this is significant. The industry debate:
//
//   CAMP A ("latency first"):
//     "Skip pre-trade checks on the hot path. Run them async or on a
//      fast-path dedicated co-processor. Accept rare violations as cheaper
//      than latency."
//
//   CAMP B ("compliance first"):
//     "Pre-trade checks are mandatory. If they add 50ns, accept the 50ns.
//      The regulatory risk of skipping them is unbounded."
//
// Most institutional shops are in Camp B. The latency cost of pre-trade
// checks is typically dwarfed by exchange fees, network latency, and
// execution slippage. The compliance and safety benefits far outweigh the cost.
//
// The compromise: keep checks O(1) and in-cache. Atomic loads, comparisons,
// and simple arithmetic are fast. Avoid heap allocations, syscalls, or locks
// on the hot path.
//
//
// ADDING A NEW CHECK (EXTENSION GUIDE)
// ---------------------------------------
// To add a new pre-trade check (e.g., DEV-007 — SymbolBlacklistCheck):
//
//   1. Create: risk/checks/symbol_blacklist_check.hpp
//      - Implement IRiskCheck with your check logic.
//      - Return RiskResult::Reject if the order's symbol is blacklisted.
//
//   2. Add member to pre_trade_checks.hpp:
//      SymbolBlacklistCheck blacklist_check_;
//
//   3. Initialize in constructor:
//      : blacklist_check_(config.blacklisted_symbols)
//
//   4. Register in constructor body:
//      pipeline_.addCheck(&blacklist_check_);
//      (put it in the right position — after PositionCheck, before KillSwitchCheck)
//
//   5. Add unit test: tests/risk/test_pre_trade_checks.cpp::BlacklistedSymbolRejected
//
// That's it. No changes to RiskPipeline. No changes to other checks.
// Open/Closed Principle: open for extension, closed for modification.
//
// =============================================================================

// AGENT: done
