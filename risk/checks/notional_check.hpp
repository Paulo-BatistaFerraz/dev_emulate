#pragma once
// =============================================================================
// risk/checks/notional_check.hpp
// =============================================================================
//
// Fat-finger guard: rejects if single-order notional exceeds the configured limit.
//
// WHAT IS A FAT FINGER?
// ----------------------
// A "fat finger" trade is a mistake caused by accidentally entering wrong values
// — typically too many zeros. Famous examples:
//
//   - 2005 Mizuho Securities (Japan): Trader intended to sell 1 share of
//     J-Com at ¥610,000. Instead sold 610,000 shares at ¥1 each.
//     Loss: ~$225 million. (The exchange's system accepted the order — no check.)
//
//   - 2010 Flash Crash (partially): A single $4.1B sell order in E-mini S&P
//     futures (intended as a hedging trade) was executed too aggressively,
//     triggering a cascade that erased ~$1 trillion in market cap in minutes.
//
//   - 2012 Knight Capital (component): Stale SMARS orders placed positions
//     far beyond what was intended.
//
// The notional check is simple but effective:
//   A single order for 1,000,000 shares of a $100 stock = $100M notional.
//   If your limit is $10M per order, this gets caught and rejected.
//   The trader (or algo) gets a Reject instead of executing a catastrophic trade.
//
// IMPLEMENTATION
// ---------------
// ctx.notional_exposure is computed by the OMS before running the pipeline:
//   ctx.notional_exposure = order.qty * order.price  (for limit orders)
//   ctx.notional_exposure = order.qty * mark_price   (for market orders — use last mark)
//
// The check is trivial: if ctx.notional_exposure > max_notional_ → Reject.
//
// Note: this check does NOT arm the kill switch (unlike DrawdownCheck).
//   A single fat-finger order should be rejected and logged, but it doesn't
//   necessarily mean the SYSTEM is broken — it might be a human data entry error.
//   The human gets a rejection, corrects the quantity, and resubmits.
//
//   If we armed the kill switch on a notional breach, a single typo by a
//   trader would halt all trading for the entire firm — too aggressive.
//
// =============================================================================

#include "../../interfaces/i_risk_check.hpp"

// Rejects orders where single-order notional (qty * price) exceeds max_notional_.
class NotionalCheck final : public IRiskCheck {
public:
    // -------------------------------------------------------------------------
    // Constructor.
    //
    // max_notional: the maximum allowed dollar value for a single order.
    //   e.g., 1,000,000.0 = max $1M per order
    //   e.g., 10,000,000.0 = max $10M per order (institutional)
    //
    // Rule of thumb: set max_notional to something that would clearly indicate
    // a data entry error for your typical order sizes. If you normally send
    // $50,000 orders, a $1M limit catches obvious errors while allowing
    // intentional larger orders.
    // -------------------------------------------------------------------------
    explicit NotionalCheck(double max_notional) : max_notional_(max_notional) {}

    // -------------------------------------------------------------------------
    // check()
    //
    // Compares ctx.notional_exposure against max_notional_.
    //
    // ctx.notional_exposure is pre-computed by the OMS:
    //   = order.qty * order.price  (for priced orders)
    //   = order.qty * last_mark    (for market orders — approximation)
    //
    // Returns:
    //   Reject  if notional_exposure > max_notional_
    //   Pass    otherwise
    //
    // Note: (void)order cast suppresses "unused parameter" warning.
    //       We intentionally don't use the order directly — all needed
    //       information is in the ctx (pre-computed by OMS).
    // -------------------------------------------------------------------------
    RiskResult check(const IOrder& order, const RiskContext& ctx) noexcept override {
        (void)order;  // All needed info is in ctx

        // Reject if single-order notional exceeds the fat-finger limit
        if (ctx.notional_exposure > max_notional_) {
            return RiskResult::Reject;
        }
        return RiskResult::Pass;
    }

    const char* name() const noexcept override { return "NotionalCheck"; }

private:
    // Maximum allowed notional per order (USD or whatever your base currency is).
    double max_notional_;
};

// AGENT: done
