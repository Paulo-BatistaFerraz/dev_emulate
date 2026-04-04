// =============================================================================
// strategy/alpha_model.cpp
// =============================================================================
// Implementation of AlphaModel.
//
// This file contains the signal generation logic for the two microstructure
// signals described in alpha_model.hpp:
//
//   1. Mid-price momentum
//   2. Spread compression → urgency upgrade
//
// Market microstructure background
// ---------------------------------
// Market microstructure is the study of how individual trades, quotes, and
// order flow aggregate into observed prices.  The key insight for our model:
//
//   Price discovery is a process, not an event.
//
//   When a large informed trader (institution, hedge fund) begins to trade,
//   they typically start small to avoid moving the market.  Their early trades
//   reveal information to market makers, who adjust their quotes.  The mid-price
//   drifts in the direction of the informed trader's order flow.  Later
//   participants who detect this drift can profit by trading in the same
//   direction before the full information is priced in.
//
//   This is the core of momentum-based alpha:  we are trying to detect the
//   signature of informed order flow in the evolution of the mid-price.
//
// The challenge: noise
//   The bid-ask bounce is the dominant source of noise at short horizons.
//   When orders alternate between hitting the bid and lifting the ask, the
//   last-trade price oscillates between bid and ask even when no real
//   information is arriving.  Using the mid-price instead of the last trade
//   price largely eliminates bid-ask bounce from our signal.
//
//   Remaining noise sources:
//     - Quote stuffing (adversarial quote updates designed to confuse models)
//     - Fleeting orders (orders placed and cancelled in microseconds)
//     - Rebalancing flow (large index funds rebalancing — mechanical, not
//       information-driven)
//
//   Our threshold (momentum_threshold_) is set to filter out the typical
//   magnitude of these noise sources.  2bps is a reasonable default for
//   liquid US equities; illiquid names or ETFs may require a higher threshold.
//
// Spread compression signal
//   The bid-ask spread reflects the market maker's uncertainty about the
//   true fair value.  When makers are confident, they tighten the spread.
//   Tight spreads occur:
//     a) During calm, liquid periods (low information asymmetry)
//     b) Just before a large directional move when a well-capitalised market
//        maker is aggressively quoting to attract order flow
//
//   Case (b) is dangerous — you are trading against someone who knows more
//   than you.  Our spread compression signal only fires when BOTH spread is
//   tight AND momentum already exists.  This conjunction requirement filters
//   case (b): if you're seeing concurrent tight spread AND directional price
//   drift, you're more likely in case (a) catching the tail of a move than
//   in case (b) being adversely selected.
//
//   In practice: UrgentBuy fires only when mid is moving up AND spread ≤ 1bp.
//   This keeps false urgent signals rare.
//
// Signal strength calibration
//   Strength is the key parameter for position sizing.  We compute:
//     strength = clamp(|momentum| / momentum_threshold, 0, 1)
//
//   Interpretation:
//     strength = 0.5 → half-threshold move → send 50% of normal slice size
//     strength = 1.0 → at or above threshold → send full slice
//
//   The execution algo is free to use strength differently — VWAP might
//   ignore it entirely, while Sniper might scale urgency by strength.  We
//   express it here as a normalised confidence and let the algo decide.
//
// onBook logic flow
//   1. Only process Add messages.  Cancel and Modify messages change the
//      depth of the book but often don't move the BBO (best bid/offer) and
//      add latency to process.  For a momentum signal at the 5–50ms horizon,
//      the dominant information is in Add messages that establish new BBO.
//   2. Update the symbol state's bid or ask from the message.
//   3. Compute the new mid = (bid + ask) / 2.
//   4. Compute momentum = (new_mid - prev_mid) / prev_mid.
//   5. If |momentum| > threshold: emit directional signal.
//   6. If spread < spread_threshold AND step 5 generated a directional signal:
//      upgrade to urgent.
//   7. Push signal to history_.
//   8. Return signal.
//
// =============================================================================

#include "alpha_model.hpp"

#include <cmath>   // std::abs, std::isfinite

// ---------------------------------------------------------------------------
// onBook
// ---------------------------------------------------------------------------
// Hot path.  This is called on EVERY normalized book update tick.
// Profiling note: the unordered_map lookup (states_[msg.symbol]) is the most
// expensive operation here.  On a warm cache it is ~5ns; on a cold cache it
// can be 50–100ns due to the pointer chase.  For a small universe of symbols
// (≤64) a flat array indexed by symbol id would be faster.

Signal AlphaModel::onBook(const MDMessage& msg) noexcept {
    // ------------------------------------------------------------------
    // Step 0: Filter message type
    // ------------------------------------------------------------------
    // We only process Add messages.  Rationale:
    //
    //   - Add: establishes or improves the best bid/ask.  This is the event
    //     that actually moves the mid-price.
    //   - Cancel: removes a resting order.  If it was not at the BBO, the
    //     mid is unchanged.  If it was at the BBO, we'll hear the next best
    //     level when a new Add arrives.  Processing Cancels here would add
    //     noise — we'd see many cancels of orders far from the BBO.
    //   - Modify: repricing an existing order.  Similar reasoning to Cancel.
    //   - Trade: handled by onTrade().  A trade message that also implies a
    //     quote update will be followed by an Add message anyway.
    //   - Status: informational (e.g. halted, resumed).  Not a price signal.
    //
    // In a production system you would maintain a full order book and update
    // best bid/ask precisely on every event type.  Here we approximate by
    // only updating on Add, which gives us the "last seen" best prices.
    // This is accurate enough for a 5–50ms momentum signal.
    if (msg.type != MDMessage::Type::Add) {
        // Return a None signal — no alpha information in this message.
        return Signal{};
    }

    // ------------------------------------------------------------------
    // Step 1: Retrieve (or create) per-symbol state
    // ------------------------------------------------------------------
    // operator[] on unordered_map performs a find-or-insert with value
    // initialization.  SymbolState has a trivial default constructor that
    // zeroes all fields, so a first-seen symbol starts with prev_mid = 0.
    // We handle the zero-prev_mid case explicitly in step 3.
    SymbolState& state = states_[msg.symbol];

    // ------------------------------------------------------------------
    // Step 2: Update bid/ask from the incoming message
    // ------------------------------------------------------------------
    // The message tells us the side (Bid or Ask) and the price.
    // We update the corresponding field in the symbol state.
    //
    // Note: in a full order book implementation, we'd need to check whether
    // this price improves the current BBO.  Here we use a simpler "last seen
    // Add at this side" approach.  This introduces a small bias on fast-
    // moving markets (stale best price) but is acceptable for our signal
    // horizon.
    if (msg.side == MDSide::Bid) {
        // Update best bid: take the max with the previous best bid.
        // An Add on the bid side with a higher price establishes a new BBO.
        // An Add with a lower price is adding depth but not changing the BBO.
        // We approximate by always using the max.
        if (msg.price > state.prev_bid || state.prev_bid == 0.0) {
            state.prev_bid = msg.price;
        }
    } else {
        // Ask side: take the min with the previous best ask.
        if (msg.price < state.prev_ask || state.prev_ask == 0.0) {
            state.prev_ask = msg.price;
        }
    }

    // Update the timestamp.
    state.last_ts = msg.timestamp_ns;

    // ------------------------------------------------------------------
    // Step 3: Compute the new mid-price
    // ------------------------------------------------------------------
    // Both bid and ask must be known (non-zero) before we can compute a mid.
    // On the very first tick for a symbol, only one side is known — skip.
    if (state.prev_bid <= 0.0 || state.prev_ask <= 0.0) {
        return Signal{};
    }

    // Sanity check: bid must be less than ask.  In a crossed market (bid ≥ ask)
    // something is wrong with the data.  Silently discard.
    if (state.prev_bid >= state.prev_ask) {
        return Signal{};
    }

    const double new_mid = (state.prev_bid + state.prev_ask) / 2.0;

    // Guard against non-finite prices from bad data or integer overflow.
    if (!std::isfinite(new_mid) || new_mid <= 0.0) {
        return Signal{};
    }

    // ------------------------------------------------------------------
    // Step 4: Compute momentum
    // ------------------------------------------------------------------
    // computeMomentum updates state.prev_mid as a side effect and returns
    // the fractional change.
    //
    // Returns 0 on the first tick (prev_mid was 0).
    const double momentum = computeMomentum(state, new_mid);

    // ------------------------------------------------------------------
    // Step 5: Determine signal direction and strength
    // ------------------------------------------------------------------
    // Base case: no signal.
    Signal sig{};
    sig.symbol = msg.symbol;
    sig.ts_ns  = msg.timestamp_ns;

    if (std::abs(momentum) <= momentum_threshold_) {
        // Momentum is within noise — emit Neutral if we have any recent
        // history (so the execution algo knows the model fired but found
        // nothing), otherwise emit None.
        if (!history_.empty()) {
            sig.type     = SignalType::Neutral;
            sig.strength = 0.0;
        }
        // else: leave type = None (no history yet, model cold-starting)
        history_.push(sig);
        return sig;
    }

    // We have a signal.  Compute strength = |momentum| / threshold, clamped
    // to [0, 1].  Values above threshold clamp to 1.0 — they are "max
    // confident" regardless of magnitude.
    //
    // Design note: why clamp at 1.0?
    //   Allowing strength > 1.0 would give arbitrarily large position sizes
    //   for large moves.  But a 10x-threshold move is more likely a data
    //   error or news event than a signal we can safely trade.  The execution
    //   algo's own risk limits are the final guard, but clamping here keeps
    //   signal strength semantically clean.
    const double raw_strength = std::abs(momentum) / momentum_threshold_;
    sig.strength = clamp(raw_strength, 0.0, 1.0);

    if (momentum > 0.0) {
        sig.type = SignalType::BuyAlpha;
    } else {
        sig.type = SignalType::SellAlpha;
    }

    // ------------------------------------------------------------------
    // Step 6: Check spread compression for urgency upgrade
    // ------------------------------------------------------------------
    // Compute the fractional spread.
    const double spread_frac = computeSpread(state.prev_bid, state.prev_ask);

    // Urgency conditions:
    //   a) Spread is compressed below the threshold
    //   b) We already have a directional signal (step 5 passed)
    //   c) Both prices are positive (sanity, already checked above)
    //
    // Urgency is meaningful: if we upgrade to Urgent, the SniperAlgo fires
    // the full remaining qty immediately.  We don't want spurious urgency.
    if (spread_frac > 0.0 && spread_frac < spread_threshold_) {
        // Spread is tight AND we have momentum — upgrade to urgent.
        if (sig.type == SignalType::BuyAlpha) {
            sig.type = SignalType::UrgentBuy;
        } else if (sig.type == SignalType::SellAlpha) {
            sig.type = SignalType::UrgentSell;
        }
        // Note: if for some reason we get here with type==Neutral (shouldn't
        // happen given the logic above, but defensive), we don't upgrade.
    }

    // ------------------------------------------------------------------
    // Step 7: Record in history and return
    // ------------------------------------------------------------------
    history_.push(sig);
    return sig;
}

// ---------------------------------------------------------------------------
// onTrade
// ---------------------------------------------------------------------------
// Process a trade (execution) message.
//
// Trade prints serve several purposes in a complete microstructure model:
//
//   1. Volume accumulation — the denominator for VWAP.
//   2. Order-flow imbalance — comparing buy-initiated vs sell-initiated
//      volume.  If buys > sells over a window, buyers are more aggressive
//      → price should drift up.  (Lee & Ready (1991) tick rule is the
//      standard method for classifying trade direction from prints.)
//   3. Confirmation of momentum — a trade at a new high/low confirms the
//      quote-based momentum signal.
//
// In this implementation, we only update prev_trade for potential future use
// and return a None signal.  The trade confirmation could be incorporated
// as: if momentum AND a trade in the same direction just printed → increase
// strength.  That is left as an enhancement.
Signal AlphaModel::onTrade(const TradeMessage& msg) noexcept {
    // Look up or create state for this symbol.
    // We need the state to record the trade price even if we're not computing
    // a signal from it.
    SymbolState& state = states_[msg.symbol];

    // Store the trade price.  This could be used by future signal generators
    // or by composite signals that combine trade and quote information.
    state.prev_trade = msg.price;
    state.last_ts    = msg.timestamp_ns;

    // Return a None signal.  Trades confirm momentum but don't generate new
    // directional information in our current model.
    //
    // If we wanted to add a trade-confirmation boost, we'd check:
    //   if (state.prev_mid > 0.0) {
    //       double trade_momentum = (msg.price - state.prev_mid) / state.prev_mid;
    //       // if trade is in the same direction as recent signal → boost strength
    //   }
    return Signal{};
}

// ---------------------------------------------------------------------------
// computeMomentum (private)
// ---------------------------------------------------------------------------
// Computes the fractional change in mid-price from the previous tick.
//
// Arguments:
//   state    – the per-symbol state (updated in-place: prev_mid = new_mid)
//   new_mid  – the mid-price computed from the current tick's bid/ask
//
// Returns:
//   (new_mid - prev_mid) / prev_mid   if prev_mid > 0
//   0.0                               if this is the first tick (prev_mid == 0)
//
// The return value is a signed fractional change:
//   +0.0002 → mid moved up 2bps
//   -0.0001 → mid moved down 1bp
//
// Side effects:
//   state.prev_mid is updated to new_mid.
//
// Why fractional and not absolute?
//   Fractional returns are dimensionless and comparable across instruments.
//   A $0.01 move means very different things for a $5 stock vs a $500 stock.
//   Fractional returns are also stationary (approximately), which makes
//   threshold comparison robust to long-term price drifts.
double AlphaModel::computeMomentum(SymbolState& state, double new_mid) noexcept {
    double momentum = 0.0;

    if (state.prev_mid > 0.0) {
        // Standard fractional return: (p_t - p_{t-1}) / p_{t-1}
        momentum = (new_mid - state.prev_mid) / state.prev_mid;
    }
    // If prev_mid == 0, this is the first tick.  Momentum is undefined
    // (no previous reference price), so we return 0 and let the model
    // see a Neutral on the first tick.

    // Update state for next tick.
    state.prev_mid = new_mid;

    return momentum;
}

// ---------------------------------------------------------------------------
// computeSpread (private, static)
// ---------------------------------------------------------------------------
// Computes the fractional bid-ask spread: (ask - bid) / mid.
//
// Returns 0 if mid is zero (shouldn't happen after the guard in onBook, but
// defensive programming is good practice on the hot path).
//
// The fractional spread is more useful than the absolute spread because it
// is dimensionless and directly comparable with spread_threshold_, which is
// expressed as a fraction.
//
// Example:
//   bid = 99.98, ask = 100.02
//   mid = 100.00
//   spread_abs = 0.04
//   spread_frac = 0.04 / 100.00 = 0.0004 = 4bps
//
// For liquid US equities, a typical spread is 1–5bps.  The spread_threshold_
// default of 0.0001 (1bp) fires only when the market is extremely liquid.
double AlphaModel::computeSpread(double bid, double ask) noexcept {
    if (bid <= 0.0 || ask <= 0.0) return 0.0;
    const double mid = (bid + ask) / 2.0;
    if (mid <= 0.0) return 0.0;
    return (ask - bid) / mid;
}

// =============================================================================
// Design discussion: what we are NOT doing here
// =============================================================================
//
// This model is intentionally simple.  A production-grade alpha model would
// include many additional signal layers.  Here are some that an engineer
// extending this codebase might add:
//
// 1. Order-flow imbalance (OFI)
//    Defined as (buy volume - sell volume) / total volume over a rolling
//    window.  OFI is one of the most robust microstructure predictors of
//    short-term price moves.  Positive OFI → buyers more aggressive → expect
//    upward drift.  Reference: Cont, Kukanov & Stoikov (2013).
//
// 2. Queue position tracking
//    In a limit order book, orders at the same price level compete on
//    time priority (FIFO for most venues).  Knowing how far back in the
//    queue you are determines how likely you are to receive a fill at that
//    level vs having to cross the spread.  This requires full order book
//    maintenance, not just best bid/ask.
//
// 3. Multi-level book pressure
//    The depth at levels 2–5 of the book reveals hidden supply/demand.
//    A large resting bid at level 2 acts as a price floor; a large resting
//    offer at level 2 acts as a ceiling.  "Book pressure" metrics
//    (weighted bid/ask ratio across levels) are strong short-term signals.
//
// 4. Cross-asset momentum
//    Equity prices lead/lag each other within a sector.  If AAPL moves up
//    and MSFT has not responded yet, there is a statistical tendency for
//    MSFT to move up shortly after.  This is the basis of statistical
//    arbitrage ("stat arb") strategies.  The model would maintain correlations
//    between symbols and use them to generate cross-symbol signals.
//
// 5. News sentiment
//    NLP analysis of real-time news feeds (Reuters, Bloomberg) can generate
//    fundamental signals that complement the purely microstructure signals
//    here.  These would be fed in via a separate ISignalGenerator and
//    combined in the AlphaModel.
//
// 6. Regime detection
//    Markets alternate between trending and mean-reverting regimes.  Momentum
//    works in trending regimes; mean reversion works in ranging regimes.
//    A regime detector (e.g. Hurst exponent, or a simple HMM) can switch
//    between a momentum signal and a mean-reversion signal depending on the
//    current market state.
//
// All of the above would be implemented as additional methods on AlphaModel
// or as separate ISignalGenerator implementations.  The core onBook/onTrade
// interface remains unchanged — the EventLoop never needs to know which
// signals are active.
//
// =============================================================================

// AGENT: done
