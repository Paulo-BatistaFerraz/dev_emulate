#pragma once
// =============================================================================
// strategy/algos/sniper_algo.hpp
// =============================================================================
// SniperAlgo: aggressive "take-liquidity" execution algorithm.
//
// Philosophy
// ----------
// The Sniper algorithm represents the most aggressive execution style:
// it sends the ENTIRE remaining parent order as a single child order the
// moment market conditions are favorable.  There is no slicing, no timing
// schedule, no volume-weighting — just wait for the right moment and fire.
//
// When is Sniper appropriate?
//   - Urgent alpha signals: the AlphaModel has fired UrgentBuy/UrgentSell,
//     meaning spread is tight AND price momentum is present.  The window for
//     favorable execution may close within milliseconds.
//   - Small parent orders: for an order of a few hundred shares, TWAP/VWAP
//     overhead is not justified.  Sniper gets in and out fast.
//   - HFT-style execution: strategies trading on sub-second alpha must execute
//     before the signal decays.  A 30-minute TWAP is useless if the edge
//     evaporates in 500ms.
//
// When is Sniper DANGEROUS?
//   - Large orders: sending 100,000 shares at once sweeps multiple book levels,
//     causing massive market impact.  Never use Sniper for large parent orders
//     without verifying that book depth can absorb the full quantity.
//   - Illiquid markets: thin books mean high price impact.  The cost of
//     Sniper may far exceed the alpha being captured.
//   - Wide spreads: crossing a 10bp spread to catch a 3bp signal is a
//     negative-expectancy trade.  The max_spread_bps_ parameter guards this.
//
// Conditions for firing
// ---------------------
// The Sniper fires when ALL of these are true:
//
//   1. !fired_: we haven't already sent the order.  Once fired, we wait for
//      fill confirmation before potentially re-entering (if partial fill).
//      In this implementation, fired_ = true means "done, wait for fills".
//
//   2. spreadBps() < max_spread_bps_: the bid-ask spread is within the
//      acceptable range.  Default is 5bps (0.05% of mid-price).  For a
//      $100 stock, 5bps = $0.05.
//
//   3. price_limit_ check:
//      - If price_limit_ == 0.0 (not set), this check is skipped.
//      - For buy orders: best_ask_ <= price_limit_ (don't pay more than limit)
//      - For sell orders: best_bid_ >= price_limit_ (don't sell below limit)
//      The price_limit_ provides a circuit breaker against unfavorable fills.
//
//   4. Market is not in session_down_ state.
//
//   5. remainingQty() > 0 (not already complete).
//
//   6. Both best_bid_ and best_ask_ are known (non-zero).
//
// Urgency vs. waiting
// -------------------
// The Sniper has an important design tension:
//
//   Sniper onBook path (real-time):
//     Every book update, we check conditionsMet().  If conditions are met,
//     we immediately fire via onBook.  This is the "reactive" path — we
//     react to the market coming to us.
//
//   Sniper onSignal path (timer/alpha driven):
//     The EventLoop calls onSignal() when the alpha model fires.  We re-check
//     conditions here as well.  This is the "proactive" path — the alpha
//     model has decided conditions are good.
//
//   Both paths check conditionsMet() and both can fire.  The fired_ flag
//   prevents double-firing: once the order is sent via onBook, the next
//   onSignal call will see fired_ == true and return.
//
// Order type
// ----------
// Sniper sends a marketable LIMIT order, not a market order.  Why?
//
//   A market order has no price protection.  In a fast market, a market order
//   for 1,000 shares could fill against illiquid levels far from the current
//   best ask.  For example, if the book looks like:
//
//     Ask: 100.00 (100 shares), 100.10 (200 shares), 100.50 (700 shares)
//
//   A market buy for 1,000 shares would fill at 100.00 (100), 100.10 (200),
//   and 100.50 (700) — an average of ~$100.43.  A limit at 100.10 would only
//   fill 300 shares but at a much better average price.
//
//   Our Sniper uses price_limit_ as the limit price for buy orders and
//   best_bid_ * (1 - some_margin) for sell orders.  This provides a cap on
//   how far we "reach" into the book.
//
//   If price_limit_ == 0.0, we use best_ask_ + 1 tick as a marketable limit
//   (1 tick above the ask means we accept any fill at or below best_ask_ + 1).
//   In practice this is very close to a market order for liquid securities.
//
// Implementation summary
// ----------------------
//   onBook:    if !fired_ && conditionsMet() → fireOrder(), set fired_ = true
//   onSignal:  same as onBook (the alpha model confirming it's time to fire)
//   onFill:    call base, reset fired_ if partial fill remains
//   onSessionDown: call base, reset fired_ so we can re-fire on reconnect
//
// =============================================================================

#include "../execution_algo.hpp"
#include <cmath>

// ---------------------------------------------------------------------------
// SniperAlgo
// ---------------------------------------------------------------------------
class SniperAlgo final : public ExecutionAlgoBase {
public:
    // -----------------------------------------------------------------------
    // Construction
    // -----------------------------------------------------------------------

    /// @param session          Venue session for child order submission.
    /// @param total_qty        Total parent order quantity.
    /// @param max_spread_bps   Maximum acceptable bid-ask spread in basis
    ///                         points.  Default 5.0bps.  The algo will not
    ///                         fire if the spread exceeds this threshold.
    ///                         Set to a very large value to disable the check.
    /// @param price_limit      For buy orders: do not pay more than this price.
    ///                         For sell orders: do not sell below this price.
    ///                         Set to 0.0 to disable (fire at any price within
    ///                         max_spread_bps constraint).
    SniperAlgo(ISession& session, uint32_t total_qty,
               double max_spread_bps = 5.0,
               double price_limit    = 0.0)
        : ExecutionAlgoBase(session, total_qty)
        , max_spread_bps_(max_spread_bps)
        , price_limit_(price_limit)
    {}

    // -----------------------------------------------------------------------
    // IExecutionAlgo overrides
    // -----------------------------------------------------------------------

    /// Process a book update.
    ///
    /// This is the primary fire path: every time the book updates, we check
    /// whether conditions are met.  If yes, fire immediately.
    ///
    /// noexcept: this runs on the hot path.  Any exception would terminate
    /// the feed.
    void onBook(const MDMessage& msg) noexcept override;

    /// Process a fill confirmation.
    ///
    /// Update fill accounting.  If the fill is partial (remainingQty() > 0),
    /// reset fired_ so the algo can fire again on the next favorable tick.
    ///
    /// In practice, a marketable limit order for a liquid security should
    /// fill immediately and completely.  Partial fills occur when the book
    /// depth is less than the order size — which shouldn't happen for small
    /// Sniper orders.  We handle it defensively.
    void onFill(const FillEvent& fill) override;

    /// Called by the alpha model / timer wheel when a signal fires.
    ///
    /// The alpha model fires this when it has computed a favorable signal.
    /// We re-check conditions (spread, price limit) and fire if all pass.
    ///
    /// @param alpha  Alpha value in [-1, 1].  We use the sign to determine
    ///               buy vs sell.  Sniper ignores the magnitude — it's binary:
    ///               either conditions are met and we fire, or they're not.
    void onSignal(double alpha) override;

    /// Handle session disconnect.
    ///
    /// Resets fired_ so the algo can re-fire when the session reconnects.
    /// The base class sets session_down_ = true, halting future sends until
    /// onSessionUp() is called.
    void onSessionDown() override;

    // -----------------------------------------------------------------------
    // Accessors
    // -----------------------------------------------------------------------

    /// Returns true if the Sniper has fired (order sent).
    /// Returns false after construction, after onSessionDown, and after
    /// a partial fill (so the algo can fire again for the remainder).
    [[nodiscard]] bool hasFired() const noexcept { return fired_; }

    /// Returns the configured maximum spread in basis points.
    [[nodiscard]] double maxSpreadBps() const noexcept { return max_spread_bps_; }

    /// Returns the configured price limit (0.0 = not set).
    [[nodiscard]] double priceLimit() const noexcept { return price_limit_; }

    // -----------------------------------------------------------------------
    // Configuration setters (for runtime parameter updates)
    // -----------------------------------------------------------------------

    /// Update the maximum spread threshold.  Takes effect on the next
    /// conditionsMet() check (i.e. the next onBook or onSignal call).
    void setMaxSpreadBps(double bps) noexcept { max_spread_bps_ = bps; }

    /// Update the price limit.  0.0 = disable the check.
    void setPriceLimit(double limit) noexcept { price_limit_ = limit; }

private:
    // -----------------------------------------------------------------------
    // Configuration
    // -----------------------------------------------------------------------
    double max_spread_bps_;   // max spread to accept (basis points)
    double price_limit_;      // max buy price / min sell price (0 = disabled)

    // -----------------------------------------------------------------------
    // State
    // -----------------------------------------------------------------------
    bool fired_ = false;   // true after we've sent the full child order

    // -----------------------------------------------------------------------
    // Private helpers
    // -----------------------------------------------------------------------

    /// Returns true if all firing conditions are satisfied:
    ///   - Not already fired
    ///   - Not session down
    ///   - Remaining qty > 0
    ///   - Both bid and ask are known
    ///   - Spread is within max_spread_bps_
    ///   - Price limit is satisfied (if set)
    [[nodiscard]] bool conditionsMet() const noexcept;

    /// Returns the current bid-ask spread in basis points.
    /// Returns 0.0 if mid is zero (can't compute relative spread).
    [[nodiscard]] double spreadBpsInternal() const noexcept;

    /// Send the full remaining quantity as a child order.
    ///
    /// For this emulator, we log the order parameters but do not construct
    /// a concrete IOrder (that would require the OrderFactory, which is
    /// a separate component).  In a production system, this would:
    ///   1. Construct a LimitOrder via OrderFactory.
    ///   2. Run through RiskPipeline.
    ///   3. Call session_.send(*order).
    ///   4. Record the ClOrdId for cancellation tracking.
    ///
    /// @param is_buy  true if buying (use best_ask_ as the order price),
    ///                false if selling (use best_bid_).
    void fireOrder(bool is_buy) noexcept;
};

// AGENT: done
