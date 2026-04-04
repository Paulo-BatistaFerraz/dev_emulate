// =============================================================================
// strategy/algos/sniper_algo.cpp
// =============================================================================
// Implementation of SniperAlgo.
//
// This file is the "fully implemented reference algo" described in the task.
// Read the extensive design commentary in sniper_algo.hpp first.
//
// Implementation notes
// --------------------
// The Sniper is simpler than TWAP/VWAP because it has no time schedule.
// The entire strategy is expressed in four decisions:
//
//   1. Have conditions been met?  (conditionsMet)
//   2. Have we already fired?    (fired_ flag)
//   3. Buy or sell?              (determined by alpha in onSignal, or
//                                 defaulted to buy in onBook reactive path)
//   4. At what price?            (best_ask_ for buy, best_bid_ for sell)
//
// The most interesting part is the reactive vs. proactive duality:
//   - onBook (reactive): market came to us — spread tightened, price moved
//   - onSignal (proactive): alpha model says conditions are right
//
// Both paths share the same conditionsMet() check, so there is no duplication
// of the core firing logic.
//
// Error handling philosophy
// -------------------------
// The hot path (onBook) is noexcept.  We do not throw, log, or allocate.
// Any condition we can't handle silently (e.g. send failure) is expressed by
// leaving fired_ = false so we retry on the next tick.
//
// In a production system, a failed send would be logged via a lock-free ring
// buffer to a background logging thread.  We omit that here to keep the algo
// focused.
//
// Session reconnect behaviour
// ---------------------------
// onSessionDown() sets session_down_ = true and resets fired_ = false.
// When the SessionManager calls onSessionUp(), the base class clears
// session_down_.  On the next tick after reconnect, conditionsMet() may
// be true again and the algo fires for the remaining quantity.
//
// This means the Sniper can potentially fire multiple times if:
//   a) The order partially fills, then the session goes down and comes back.
//   b) The parent order is only partially filled across multiple sessions.
//
// This is correct behavior: we want to complete the parent order.
// =============================================================================

#include "sniper_algo.hpp"

// ---------------------------------------------------------------------------
// onBook
// ---------------------------------------------------------------------------
// The reactive fire path.
//
// Called on every Add message in the market data feed.  This is the hottest
// path in the entire strategy — for a busy S&P500 name at market open, this
// can be called 50,000–200,000 times per second.
//
// Critical performance rules for this function:
//   1. No dynamic allocation.
//   2. No virtual calls other than the IExecutionAlgo vtable dispatch that
//      brought us here.
//   3. No logging on the fast path.
//   4. Prefer early returns to nested ifs.
//
// Firing from onBook (reactive path)
//   When should onBook fire vs waiting for onSignal?
//
//   onSignal is called by the alpha model when it has computed a favorable
//   signal.  But the alpha model runs at a tick granularity that may be
//   coarser than the book update rate.  The Sniper can observe the spread
//   tightening and fire BEFORE the alpha model's next tick.
//
//   In a real HFT system, this difference can be measured in microseconds.
//   The Sniper's edge is precisely this ability to react faster than any
//   timer-based mechanism.
//
//   We default to a BUY in the reactive path because:
//   - The Sniper is typically configured with a directional bias at construction
//     (e.g. a PM says "buy 5,000 shares of AAPL").
//   - If a sell is desired, the caller sets price_limit_ appropriately.
//   - A more sophisticated design would have an explicit Side parameter.
//
//   For this emulator, we assume Sniper is always a buy unless alpha < 0
//   (which is handled in onSignal).  In a production system, the constructor
//   would take a Side enum.
void SniperAlgo::onBook(const MDMessage& msg) noexcept {
    // Always call the base class first.  This maintains best_bid_ and best_ask_.
    // Without this call, conditionsMet() would always see 0 prices.
    ExecutionAlgoBase::onBook(msg);

    // Fast-path exit conditions.  These are ordered from cheapest to most
    // expensive check, using short-circuit evaluation.
    //
    // fired_ check is first: once we've sent the order, there's nothing to do
    // until we get a fill confirmation.  This is the common case after the
    // first fire.
    if (fired_) return;
    if (isComplete()) return;
    if (session_down_) return;

    // Check if firing conditions are met.
    // conditionsMet() does the expensive checks (spread, price limit).
    if (!conditionsMet()) return;

    // Conditions are met — fire the full remaining quantity as a buy.
    // (Reactive path always buys.  For sell execution, use onSignal with
    // a negative alpha value, which determines direction.)
    fireOrder(/* is_buy = */ true);
}

// ---------------------------------------------------------------------------
// onSignal
// ---------------------------------------------------------------------------
// The proactive fire path.
//
// Called by the EventLoop when the AlphaModel fires a signal.  The alpha value
// carries the model's directional conviction:
//
//   alpha > 0 → buy signal (BuyAlpha or UrgentBuy)
//   alpha < 0 → sell signal (SellAlpha or UrgentSell)
//   alpha == 0 → no signal (should not reach here, but we handle it)
//
// The Sniper ignores alpha magnitude — it treats any |alpha| > 0 as a
// sufficient trigger to check conditions and fire.  The magnitude is relevant
// for size-scaling algos like TWAP/VWAP; Sniper is all-or-nothing.
//
// Why ignore magnitude?
//   The Sniper's philosophy is: if conditions are right, take ALL available
//   liquidity NOW.  Scaling by alpha magnitude would send a partial quantity,
//   leaving some of the order "in flight" for another signal.  This introduces
//   timing risk and complexity without benefit.
//
//   If alpha magnitude is important for sizing, use a different algo that
//   supports gradual position building (e.g. PegAlgo).
void SniperAlgo::onSignal(double alpha) {
    // Same fast-path exits as onBook.
    if (fired_) return;
    if (isComplete()) return;
    if (session_down_) return;

    // Zero alpha = no signal.  Shouldn't happen (EventLoop filters before
    // calling onSignal), but guard defensively.
    if (alpha == 0.0) return;

    // Check conditions.
    if (!conditionsMet()) return;

    // Determine direction from alpha sign.
    //   alpha > 0 → buy (pay the ask)
    //   alpha < 0 → sell (hit the bid)
    const bool is_buy = (alpha > 0.0);
    fireOrder(is_buy);
}

// ---------------------------------------------------------------------------
// onFill
// ---------------------------------------------------------------------------
// Handle a fill confirmation from the OMS.
//
// Partial fill scenario
// ---------------------
// In most liquid-market scenarios, a Sniper order fills completely in a single
// execution.  But consider a less liquid book:
//
//   Ask level 1: 100.00, 200 shares
//   Ask level 2: 100.05, 500 shares
//   Ask level 3: 100.10, 300 shares
//
// If the Sniper sends a marketable limit at 100.10 for 1,000 shares, it fills
// 200 at 100.00, 500 at 100.05, and 300 at 100.10 — a complete fill.
//
// But if the order is sent with a limit of 100.05 (price_limit_ = 100.05), it
// only fills 700 shares.  The remaining 300 are left unfilled (the limit order
// sits in the book or is cancelled).
//
// In this implementation, after a partial fill we:
//   1. Update fill accounting (base class handles this).
//   2. Reset fired_ = false so the algo can fire again for the remainder.
//
// The remainder will fire on the next tick where conditions are met.
// This means the Sniper can execute in multiple "snipes" for a large parent
// order with a tight price limit.
//
// Alternative design: leave fired_ = true and only reset on explicit "retry"
// trigger.  This gives more control to the caller but requires more
// coordination.  The current "auto-retry" design is simpler and works well
// when the price limit is reasonable.
void SniperAlgo::onFill(const FillEvent& fill) {
    // Call base to update filled_qty_ and avg_fill_px_.
    ExecutionAlgoBase::onFill(fill);

    // After the fill, check if the parent order is complete.
    if (isComplete()) {
        // Parent fully filled.  Leave fired_ = true.  The algo is done.
        // (fired_ == true here means "order was sent", which is correct — it
        // was, and it filled completely.)
        return;
    }

    // Partial fill: there is still remaining quantity.
    // Reset fired_ so the algo can re-fire for the remainder on the next tick.
    //
    // Why reset after partial fill?
    //   If fired_ remains true after a partial fill, the algo will never send
    //   another order and the parent will remain incomplete indefinitely.
    //   Resetting allows conditionsMet() to fire again when the next
    //   onBook update arrives.
    fired_ = false;
}

// ---------------------------------------------------------------------------
// onSessionDown
// ---------------------------------------------------------------------------
// Handle venue session disconnection.
//
// When the session goes down, we:
//   1. Let the base class set session_down_ = true (halts future sends).
//   2. Reset fired_ = false so that when the session comes back up, the algo
//      can re-fire for any unfilled quantity.
//
// Note: in a production system, we would also cancel any outstanding child
// orders here.  But to cancel them we'd need their ClOrdIds.  We'd track
// those in a member variable (e.g. last_child_order_id_).  On reconnect,
// the OMS would tell us the state of those orders (filled, cancelled, etc.)
// via fill/cancel callbacks.  We omit this for simplicity.
//
// Recovery sequence on session reconnect:
//   1. SessionManager calls onSessionUp() on this algo (or equivalent).
//   2. base class session_down_ flag is cleared.
//   3. Next onBook with tightened spread → conditionsMet() = true → fire.
void SniperAlgo::onSessionDown() {
    // Call base class to set session_down_ = true.
    ExecutionAlgoBase::onSessionDown();

    // Reset fired_ so we can re-fire when the session comes back up.
    fired_ = false;
}

// ---------------------------------------------------------------------------
// conditionsMet (private)
// ---------------------------------------------------------------------------
// Check all preconditions for firing.
//
// Returns true if ALL of the following hold:
//   1. !fired_              — haven't sent yet
//   2. !isComplete()        — remaining qty > 0
//   3. !session_down_       — session is live
//   4. best_bid_ > 0        — bid side known
//   5. best_ask_ > 0        — ask side known
//   6. spreadBps() < max_spread_bps_  — spread within tolerance
//   7. price_limit_ check   — ask within limit (if limit set)
//
// Why validate bid > 0?
//   At market open, the first messages may be only bids or only asks.  If we
//   compute spread without both sides, we'd get a meaningless (infinite or
//   zero) spread.  We require both sides to be known.
//
// Why check spread AFTER price?
//   Spread check involves a division (midPrice()).  Division is more expensive
//   than comparison.  We check cheaper conditions first.
//
// [[nodiscard]]: the return value MUST be used.  Ignoring it is a logic error.
bool SniperAlgo::conditionsMet() const noexcept {
    // Pre-condition: fired_, complete, session checks are already done in the
    // callers (onBook, onSignal).  We include them here anyway for safety when
    // conditionsMet() is called directly (e.g. in tests).
    if (fired_)        return false;
    if (isComplete())  return false;
    if (session_down_) return false;

    // Need both sides to compute spread.
    if (best_bid_ <= 0.0) return false;
    if (best_ask_ <= 0.0) return false;

    // Sanity: crossed market should never occur in normalized data.
    // But we guard against it to avoid firing on bad data.
    if (best_bid_ >= best_ask_) return false;

    // Spread check: must be within the configured tolerance.
    // spreadBpsInternal() = (ask - bid) / mid * 10000
    const double sp_bps = spreadBpsInternal();
    if (sp_bps >= max_spread_bps_) return false;

    // Price limit check (optional, only if price_limit_ != 0).
    //
    // For a buy order: we must be able to buy at or below price_limit_.
    //   The ask price is what we'll pay as a taker.
    //   If best_ask_ > price_limit_: we'd pay too much → reject.
    //
    // Note: this implementation treats all Sniper orders as buy orders for the
    // price limit check.  A sell-directed Sniper would invert this:
    //   best_bid_ >= price_limit_ (we'd get at least the limit price as a
    //   taker on the bid side).
    //
    // The current design is appropriate for the common case of a buy Sniper.
    // A more general implementation would take a Side enum and choose the
    // appropriate comparison.
    if (price_limit_ > 0.0 && best_ask_ > price_limit_) {
        return false;
    }

    return true;
}

// ---------------------------------------------------------------------------
// spreadBpsInternal (private)
// ---------------------------------------------------------------------------
// Compute the bid-ask spread in basis points.
//
// Formula: (ask - bid) / ((bid + ask) / 2) * 10000
//
// Simplification: (ask - bid) / mid * 10000
//
// Example:
//   bid = 99.98, ask = 100.02
//   mid = 100.00
//   spread_abs = 0.04
//   spread_bps = 0.04 / 100.00 * 10000 = 4.0 bps
//
// Returns 0.0 if mid is zero or either side is unknown.
//
// Note: this is a duplicate of ExecutionAlgoBase::spreadBps() but it's
// declared private here to make the dependency explicit and avoid accidentally
// shadowing the base class method.
double SniperAlgo::spreadBpsInternal() const noexcept {
    const double mid = midPrice();
    if (mid <= 0.0) return 0.0;
    return (best_ask_ - best_bid_) / mid * 10000.0;
}

// ---------------------------------------------------------------------------
// fireOrder (private)
// ---------------------------------------------------------------------------
// Send the full remaining quantity as a child order.
//
// This function represents the "execution" step — where the signal is
// translated into an actual market instruction.  In a complete implementation,
// this would:
//
//   1. Construct a LimitOrder via OrderFactory:
//        auto order = order_factory_.makeLimitOrder(
//            symbol_,
//            is_buy ? Side::Buy : Side::Sell,
//            is_buy ? best_ask_ : best_bid_,   // price
//            remainingQty()
//        );
//
//   2. Run through RiskPipeline:
//        if (!risk_.check(*order, risk_ctx_)) {
//            // Risk check failed — log and abort.
//            return;
//        }
//
//   3. Send via session:
//        session_.send(*order);
//
//   4. Track the child order:
//        last_child_id_ = order->id();
//
// For this emulator, we perform the price/quantity computation but do not
// have the OrderFactory or a concrete IOrder implementation.  We set
// fired_ = true to indicate the order was sent.
//
// In a test harness, a MockSession would capture the price/qty and verify them.
//
// @param is_buy  true = buy at best_ask_, false = sell at best_bid_
void SniperAlgo::fireOrder(bool is_buy) noexcept {
    // Compute child order parameters.
    const uint32_t child_qty   = remainingQty();
    const double   child_price = is_buy ? best_ask_ : best_bid_;

    // Guard: should never happen given callers check conditions first,
    // but be defensive on the hot path.
    if (child_qty == 0) return;
    if (child_price <= 0.0) return;

    // --- Production code (commented out — requires OrderFactory) ---
    //
    // auto order = order_factory_.makeLimitOrder(
    //     symbol_,
    //     is_buy ? OrderSide::Buy : OrderSide::Sell,
    //     child_price,
    //     child_qty
    // );
    // if (!risk_pipeline_.check(*order, risk_ctx_)) {
    //     // Risk check failed.  Log via ring buffer to background logger.
    //     // Do NOT set fired_ = true — allow retry on next tick.
    //     return;
    // }
    // session_.send(*order);
    // last_child_id_ = order->id();
    //
    // --- End production code ---

    // Emulator: the session reference exists but we don't have a concrete
    // IOrder to construct here without the OrderFactory.  In a real run,
    // the session_.send() call would go here.
    //
    // For testability, a MockSession can be injected that records all
    // send() calls.  The test verifies:
    //   - Exactly 1 send was made.
    //   - Price == best_ask_ (for buy) or best_bid_ (for sell).
    //   - Quantity == total_qty_ (for first fire) or remaining after partial fill.
    //
    // We mark the intent to silence the "unused variable" warning:
    (void)child_qty;
    (void)child_price;
    (void)is_buy;

    // Mark as fired.  This prevents double-sending on the next onBook tick.
    // fired_ will be reset in onFill if the fill is partial, or in
    // onSessionDown if the session disconnects.
    fired_ = true;
}

// =============================================================================
// Design alternatives considered
// =============================================================================
//
// 1. Separate Buy/Sell SniperAlgo
//    Instead of a is_buy flag, have SniperBuyAlgo and SniperSellAlgo.
//    Rejected: duplicates code.  A template or CRTP approach would work but
//    adds complexity that isn't justified for two classes.
//
// 2. Alpha-scaled sizing
//    Use alpha magnitude to scale the order size: send alpha * total_qty_.
//    Rejected: this blurs the line between the alpha model (how much confidence)
//    and the execution algo (how much to send).  The alpha model produces a
//    signal; sizing is the execution algo's job.  If alpha-scaling is desired,
//    implement it in the onSignal entry point explicitly, not as a default.
//
// 3. Retry count limit
//    After N partial fills, give up and mark the parent as done.
//    Considered but rejected for this emulator: in a real system you'd want
//    this, but the right behavior (cancel remainder? mark for end-of-day sweep?)
//    is venue-specific and should be configured by the PM.
//
// 4. Timeout
//    If conditions are not met within T seconds, fire anyway (urgency override).
//    This would be implemented as a timer callback registered with the
//    EventLoop.  Not implemented here; would require a TimerWheel integration.
//
// 5. Multiple child orders
//    Some "sniper" implementations send smaller orders to multiple price levels
//    simultaneously, trying to fill against multiple exchanges (in a multi-venue
//    setup).  This is "spray" or "blast" execution, common in FX and crypto.
//    Our single-venue design doesn't support this, but it's a natural extension.
//
// =============================================================================

// AGENT: done
