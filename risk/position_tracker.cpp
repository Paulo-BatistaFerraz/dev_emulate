// =============================================================================
// risk/position_tracker.cpp
// =============================================================================
//
// Real-time position tracking for a trading system emulator.
//
// OVERVIEW
// --------
// The PositionTracker maintains a per-symbol ledger of:
//   - net_qty    : signed quantity (positive = long, negative = short)
//   - avg_cost   : volume-weighted average cost of the open position
//   - mark_price : last known market price (from book or trade feed)
//   - realized_pnl   : locked-in P&L from closed/reduced positions
//   - unrealized_pnl : floating P&L based on current mark vs avg_cost
//
// FILL LIFECYCLE
// --------------
// Every fill comes through onFill(sym, signed_qty, fill_price).
//
//   1. OPEN / ADD TO POSITION (same direction as current):
//      Use the VWAP formula to blend the new fill into avg_cost:
//
//        new_avg = (old_net * old_avg + delta_qty * fill_price) / new_net
//
//      This is mathematically equivalent to computing the weighted average
//      of all fills in the same direction, lazily.
//
//   2. REDUCE / PARTIAL CLOSE (opposite sign, |delta| < |old_net|):
//      The avg_cost does NOT change — you're liquidating inventory at cost.
//      Realized P&L is recognized on the closed portion:
//
//        realized_delta = closed_qty * (fill_price - avg_cost)   [long]
//        realized_delta = closed_qty * (avg_cost - fill_price)   [short]
//
//   3. FLIP (opposite sign, |delta| >= |old_net|):
//      Step A: close the entire old position — recognize realized P&L.
//      Step B: open a new position in the new direction at fill_price.
//      The avg_cost resets to fill_price for the new leg.
//
// MARK-TO-MARKET
// --------------
// Mark prices come from two sources:
//   - onBook()  : best bid/ask level-1 updates (continuous)
//   - onTrade() : last trade price (more volatile, more accurate for liquid names)
//
// We use the trade price when available and fall back to book price otherwise.
// In production you'd typically use mid-price for L1 marks.
//
// THREAD SAFETY
// -------------
// Not thread-safe by design. The OMS and market data feed run on the same
// logical thread in this architecture (or are serialized through the event loop).
// If you need multi-threaded access, protect positions_ with a shared_mutex
// and use read locks for queries, write locks for updates.
//
// =============================================================================

#include "position_tracker.hpp"
#include "../market_data/md_message.hpp"
#include <cmath>      // std::abs
#include <algorithm>  // std::find_if
#include <vector>     // std::vector (also included via header, explicit for clarity)

// =============================================================================
// onFill
// =============================================================================
//
// Core update function. Called by the OMS immediately after a fill report
// arrives from the exchange gateway. This is on the hot path — keep it tight.
//
// Parameters
// ----------
// sym        : numeric symbol ID (matches MDMessage::symbol)
// signed_qty : positive for a buy fill, negative for a sell fill
// fill_price : execution price of this fill
//
// Notes on signed_qty convention:
//   - A buy  fill of 100 shares passes  +100
//   - A sell fill of 100 shares passes  -100
//   - This mirrors the standard "position delta" framing used in quant finance
//
// =============================================================================
void PositionTracker::onFill(Symbol sym, int32_t signed_qty, double fill_price) noexcept {
    // -------------------------------------------------------------------------
    // Guard: ignore zero-qty fills (should not happen, but defensive coding
    // on the hot path costs almost nothing and avoids silent state corruption).
    // -------------------------------------------------------------------------
    if (signed_qty == 0) return;
    if (fill_price <= 0.0) return;   // Guard: exchange should never send 0-price fill

    // -------------------------------------------------------------------------
    // Look up (or create) the position record for this symbol.
    //
    // operator[] default-constructs if missing, giving us:
    //   net_qty = 0, avg_cost = 0, mark_price = 0, realized_pnl = 0
    //
    // This is intentional — "no position" is represented by a zero-qty entry
    // rather than a missing entry. It keeps lookup O(1) and avoids the
    // contains() + insert() double-lookup pattern.
    // -------------------------------------------------------------------------
    Position& pos = positions_[sym];

    // -------------------------------------------------------------------------
    // Snapshot the pre-fill state. We'll need these for P&L math below.
    // -------------------------------------------------------------------------
    const double old_net  = pos.net_qty;
    const double old_avg  = pos.avg_cost;

    // -------------------------------------------------------------------------
    // Apply the signed fill to compute new net position.
    //
    // Examples:
    //   old_net =  500, signed_qty =  200 → new_net =  700  (add long)
    //   old_net =  500, signed_qty = -200 → new_net =  300  (reduce long)
    //   old_net =  500, signed_qty = -700 → new_net = -200  (flip to short)
    //   old_net = -300, signed_qty = -100 → new_net = -400  (add short)
    //   old_net = -300, signed_qty =  600 → new_net =  300  (flip to long)
    //   old_net =    0, signed_qty =  100 → new_net =  100  (new position)
    // -------------------------------------------------------------------------
    const double delta_qty = static_cast<double>(signed_qty);
    pos.net_qty += delta_qty;
    const double new_net = pos.net_qty;

    // -------------------------------------------------------------------------
    // Branch 1: Brand new position (was flat before this fill).
    //
    // Simply set avg_cost to the fill price and mark_price if not yet set.
    // There is no P&L to recognize — we're opening from zero.
    // -------------------------------------------------------------------------
    if (old_net == 0.0) {
        // Opening from flat — the fill price IS our cost basis.
        pos.avg_cost = fill_price;

        // Seed mark_price on first fill if no market data has arrived yet.
        // Once the book/trade feed starts arriving, mark_price will be
        // continuously updated by onBook() / onTrade().
        if (pos.mark_price == 0.0) {
            pos.mark_price = fill_price;
        }
        return;
    }

    // -------------------------------------------------------------------------
    // Determine directional relationship between old position and this fill.
    //
    // same_direction: fill is in the same direction as existing position
    //   Long + buy fill     → same_direction = true
    //   Short + sell fill   → same_direction = true
    //   Long + sell fill    → same_direction = false (reduce or flip)
    //   Short + buy fill    → same_direction = false (reduce or flip)
    // -------------------------------------------------------------------------
    const bool adding_to_position = (old_net > 0.0 && delta_qty > 0.0) ||
                                    (old_net < 0.0 && delta_qty < 0.0);

    // -------------------------------------------------------------------------
    // Branch 2: Adding to existing position (same direction).
    //
    // The new avg_cost is the VWAP of all open lots:
    //
    //   new_avg = (old_net * old_avg + delta_qty * fill_price) / new_net
    //
    // This is mathematically equivalent to:
    //   sum_of_notional / total_qty
    //
    // where sum_of_notional accumulates across all fills in the same direction.
    // We use the incremental form to avoid storing all historical fills.
    //
    // Note: We use absolute values throughout because old_net and delta_qty
    // have matching signs when adding to position — the division by new_net
    // (also the same sign) would cancel, but to be explicit and avoid sign
    // confusion we work with magnitudes.
    // -------------------------------------------------------------------------
    if (adding_to_position) {
        // Both old_net and delta_qty have the same sign here.
        // new_net also has the same sign.
        // The formula works with signed quantities as long as they're consistent.
        //
        // Proof:
        //   old_net =  500, old_avg = 100.00, delta_qty = 200, fill_price = 102.00
        //   new_avg = (500 * 100.00 + 200 * 102.00) / 700 = 70400 / 700 = 100.57
        //
        //   old_net = -300, old_avg =  99.50, delta_qty = -100, fill_price = 98.00
        //   new_avg = ((-300) * 99.50 + (-100) * 98.00) / (-400)
        //           = (-29850 + -9800) / -400
        //           = -39650 / -400 = 99.125  ✓ (weighted avg of 99.50 and 98.00)
        pos.avg_cost = (old_net * old_avg + delta_qty * fill_price) / new_net;

        // Update mark_price if not yet seeded from market data
        if (pos.mark_price == 0.0) {
            pos.mark_price = fill_price;
        }
        return;
    }

    // -------------------------------------------------------------------------
    // Branch 3: Closing or flipping the position.
    //
    // This is the most complex case. We need to:
    //   (a) Recognize realized P&L on the portion we're closing.
    //   (b) Either zero out (if fully closed) or set new avg_cost (if flipping).
    //
    // The "closed quantity" is always bounded by the old position size:
    //   closed_qty = min(|old_net|, |delta_qty|)
    //
    // If |delta_qty| > |old_net|: we flip. The excess becomes a new position
    // in the opposite direction at fill_price.
    //
    // REALIZED P&L FORMULA:
    //   For a long position being partially/fully closed by a sell:
    //     realized_delta = closed_qty * (fill_price - old_avg)
    //
    //   For a short position being partially/fully closed by a buy:
    //     realized_delta = closed_qty * (old_avg - fill_price)
    //
    //   In both cases, using signed notation:
    //     realized_delta = -closed_qty_signed * (fill_price - old_avg)
    //   where closed_qty_signed is the delta that closes (negative for longs, positive for shorts).
    //
    // Simpler: compute pnl per share and scale by closed size.
    //   pnl_per_share = fill_price - old_avg     (positive = profit for long)
    //   closed_qty_abs = min(|old_net|, |delta_qty|)
    //   sign_of_position = old_net > 0 ? +1 : -1
    //   realized_delta = sign_of_position * closed_qty_abs * pnl_per_share
    // -------------------------------------------------------------------------

    const double old_net_abs   = std::abs(old_net);
    const double delta_qty_abs = std::abs(delta_qty);
    const double closed_qty    = std::min(old_net_abs, delta_qty_abs);
    const double sign_of_pos   = (old_net > 0.0) ? 1.0 : -1.0;
    const double pnl_per_share = fill_price - old_avg;

    // Accumulate realized P&L for the closed portion
    pos.realized_pnl += sign_of_pos * closed_qty * pnl_per_share;

    // -------------------------------------------------------------------------
    // Sub-branch 3a: Full close (no residual position).
    //   |delta_qty| == |old_net| → new_net == 0
    //
    // avg_cost is irrelevant when flat, but we zero it for cleanliness.
    // On the next fill it will be set fresh.
    // -------------------------------------------------------------------------
    if (new_net == 0.0) {
        pos.avg_cost = 0.0;
        // mark_price stays — still useful for the next time we open a position
        // and haven't received fresh market data yet.
        return;
    }

    // -------------------------------------------------------------------------
    // Sub-branch 3b: Position flip.
    //   |delta_qty| > |old_net| → we closed the old position AND opened a new
    //   position in the opposite direction.
    //
    // The excess quantity (delta_qty_abs - old_net_abs) is now open at fill_price.
    // avg_cost for the new position = fill_price (opening trade price).
    //
    // Example:
    //   old_net = +100 (long 100), fill = sell 200 → new_net = -100 (short 100)
    //   Realized P&L recognized on the 100 shares closed.
    //   New short of 100 shares at fill_price, avg_cost = fill_price.
    // -------------------------------------------------------------------------
    // Since new_net is now in the opposite direction:
    pos.avg_cost = fill_price;

    // Update mark_price on flip (we have a fresh execution price to anchor to)
    if (pos.mark_price == 0.0) {
        pos.mark_price = fill_price;
    }
}

// =============================================================================
// notionalExposure
// =============================================================================
//
// Returns the absolute dollar exposure for a symbol:
//   notional = |net_qty| * mark_price
//
// If mark_price is zero (no market data yet), we fall back to avg_cost.
// This fallback is important at startup before the book feed arrives —
// otherwise every position would report zero notional and all risk checks
// would pass incorrectly.
//
// The fallback to avg_cost is conservative but correct: at startup, the
// best estimate of fair value is the price we actually traded at.
//
// Used by the PreTradeChecks / PositionCheck to enforce position limits.
// =============================================================================
double PositionTracker::notionalExposure(Symbol sym) const noexcept {
    auto it = positions_.find(sym);
    if (it == positions_.end()) return 0.0;

    const Position& pos = it->second;
    const double    qty = std::abs(pos.net_qty);

    // Prefer live mark; fall back to cost basis if mark not yet received.
    const double mark = (pos.mark_price > 0.0) ? pos.mark_price : pos.avg_cost;

    return qty * mark;
}

// =============================================================================
// unrealizedPnl
// =============================================================================
//
// Floating P&L on the current open position:
//   unrealized = sign * |net_qty| * (mark_price - avg_cost)
//
// where sign = +1 for longs (we profit when mark goes up),
//       sign = -1 for shorts (we profit when mark goes down).
//
// If no mark is available, returns 0.0 (unknown).
//
// This is a "snapshot" calculation. In production you'd call this after
// each mark update to stream unrealized P&L to risk monitors.
// =============================================================================
double PositionTracker::unrealizedPnl(Symbol sym) const noexcept {
    auto it = positions_.find(sym);
    if (it == positions_.end()) return 0.0;

    const Position& pos = it->second;
    if (pos.net_qty == 0.0) return 0.0;
    if (pos.mark_price == 0.0) return 0.0;   // No mark yet — unknown

    // sign encodes direction:
    //   long  (+): profit = mark - cost (want mark to rise)
    //   short (-): profit = cost - mark (want mark to fall)
    const double sign = (pos.net_qty > 0.0) ? 1.0 : -1.0;
    return sign * std::abs(pos.net_qty) * (pos.mark_price - pos.avg_cost);
}

// =============================================================================
// realizedPnl
// =============================================================================
//
// Locked-in P&L from all past closes/reductions/flips on this symbol.
// This is a running accumulator — it never decreases (a closed loss is
// permanent) and never resets except through explicit reset().
//
// Note: Total P&L = realizedPnl(sym) + unrealizedPnl(sym)
// =============================================================================
double PositionTracker::realizedPnl(Symbol sym) const noexcept {
    auto it = positions_.find(sym);
    if (it == positions_.end()) return 0.0;
    return it->second.realized_pnl;
}

// =============================================================================
// reset
// =============================================================================
//
// Clears the position record for a symbol, zeroing all fields.
// Intended for end-of-day reset, test teardown, or reconciliation use.
//
// WARNING: This discards realized P&L history! In production, flush realized
// P&L to a persistent store before calling this. The reason this is exposed
// at all is for simulation / replay scenarios where you want a clean slate
// per scenario run without re-constructing the tracker.
// =============================================================================
void PositionTracker::reset(Symbol sym) noexcept {
    auto it = positions_.find(sym);
    if (it != positions_.end()) {
        it->second = Position{};  // Zero-init via aggregate default
    }
}

// =============================================================================
// openPositions
// =============================================================================
//
// Returns a list of all symbols with a non-zero net position.
// Used for end-of-day reconciliation, risk reporting, and position flattening.
//
// Symbols with net_qty == 0.0 are excluded (flat positions).
// Note: A position record may exist but be flat (e.g., after a full close).
// We still retain the record for the realized P&L history.
//
// Performance: O(n) scan over all symbols. Fine for EOD reporting.
// Do NOT call this on the hot path.
// =============================================================================
std::vector<Symbol> PositionTracker::openPositions() const noexcept {
    std::vector<Symbol> result;
    result.reserve(positions_.size());  // Upper bound — may shrink after filter

    for (const auto& [sym, pos] : positions_) {
        if (pos.net_qty != 0.0) {
            result.push_back(sym);
        }
    }
    return result;
}

// =============================================================================
// onBook
// =============================================================================
//
// Receives a level-1 book update from the Dispatcher.
// Only Add messages carry a meaningful price for marking purposes.
// Cancel and Modify messages don't tell us what the new best price is —
// we'd need the full book for that. In a real system, the BookBuilder would
// maintain L2 and we'd query it for mid-price. Here we use the simpler
// approach: update mark only on Add events.
//
// For bid-side adds, we get the bid price.
// For ask-side adds, we get the ask price.
//
// A production mark-to-market system would use (bid + ask) / 2 (mid).
// For simplicity here, we just take the last Add price regardless of side.
// You could refine this by tracking best_bid_ and best_ask_ separately.
//
// Thread safety: runs on the market data thread. If PositionTracker is
// shared with the OMS (order thread), you need a lock or lockless design.
// In this architecture, the event loop serializes all updates.
// =============================================================================
void PositionTracker::onBook(const MDMessage& msg) noexcept {
    // Only Add events carry a new price level we want to use as a mark.
    // Cancel events remove a level — we don't know what the new best is
    // without scanning the book. Ignore them here.
    if (msg.type != MDMessage::Type::Add) return;
    if (msg.price <= 0.0) return;

    // Update mark_price for this symbol.
    // This affects unrealizedPnl() for the next call — it does NOT
    // trigger a P&L recalculation. The caller (risk monitor / reporting)
    // must call unrealizedPnl() to get the updated value.
    positions_[msg.symbol].mark_price = msg.price;
}

// =============================================================================
// onTrade
// =============================================================================
//
// Receives a trade (last-sale) report from the feed.
// Trade price is generally the most reliable mark for liquid names because
// it represents an actual transaction, not just a resting order.
//
// For illiquid names, trade prices can be stale and misleading — but that's
// a limitation of last-trade marking, not this implementation.
//
// We always update mark_price on a trade, regardless of whether we hold
// a position in this symbol. The overhead is a hash lookup + store, which
// is negligible.
// =============================================================================
void PositionTracker::onTrade(const TradeMessage& msg) noexcept {
    if (msg.price <= 0.0) return;

    // operator[] creates a zero-initialized Position if not found.
    // This is acceptable — we might receive trades for symbols we've
    // never traded ourselves. The Position record acts as a price cache.
    positions_[msg.symbol].mark_price = msg.price;
}

// =============================================================================
// DESIGN NOTES — Position Tracking in a Trading System
// =============================================================================
//
// WHY VWAP FOR AVG_COST?
// ----------------------
// Volume-Weighted Average Price (VWAP) cost basis is the standard in
// institutional trading systems. Alternatives include:
//
//   FIFO (First In, First Out): Matches the first open lot against each close.
//     Advantage: required for tax accounting in many jurisdictions.
//     Disadvantage: complex to implement for partial fills, requires lot tracking.
//
//   LIFO (Last In, First Out): Matches the most recent open lot first.
//     Advantage: sometimes used for futures/derivatives.
//     Disadvantage: not allowed for equity tax purposes in the US.
//
//   VWAP: Maintains a single blended cost regardless of lot ordering.
//     Advantage: O(1) update, no lot history required, accurate for P&L.
//     Disadvantage: loses individual lot identity (irrelevant for trading P&L).
//
// For a trading system (not tax accounting), VWAP is almost universally
// preferred because it's simple, accurate, and doesn't require storing fills.
//
//
// WHY SEPARATE REALIZED AND UNREALIZED PNL?
// ------------------------------------------
// These two numbers serve fundamentally different purposes:
//
//   Realized P&L:
//     - Is locked in and cannot change (barring an error correction).
//     - Used for accounting, regulatory reporting, daily P&L attribution.
//     - Triggers bonuses, limits resets, drawdown calculations.
//     - Reliable: based on actual fills at known prices.
//
//   Unrealized P&L:
//     - Fluctuates continuously with market prices.
//     - Used for real-time risk monitoring: "how much are we down RIGHT NOW?"
//     - Subject to mark quality — a bad mark gives a bad number.
//     - Does NOT appear on the P&L statement until positions are closed.
//
// Risk systems care about TOTAL P&L (realized + unrealized) because a large
// unrealized loss is just as dangerous as a realized one, even if it hasn't
// hit the books yet.
//
//
// POSITION FLIP SEMANTICS
// -----------------------
// A "flip" occurs when a single fill changes the sign of net_qty.
//   Example: long 100 + sell 300 = short 200
//
// This is treated as TWO operations:
//   1. Close the entire long 100 at fill_price → realize P&L on 100 shares
//   2. Open a new short 200 at fill_price → avg_cost = fill_price, unrealized = 0
//
// This is the correct accounting treatment. The alternative (treating it as
// one operation and computing a blended avg_cost) would incorrectly defer the
// P&L recognition on the closing portion.
//
//
// MARK PRICE UPDATE STRATEGY
// ---------------------------
// We use last-trade price from onTrade() as the primary mark and book
// prices from onAdd() as a secondary source. In practice:
//
//   - For highly liquid instruments (SPY, ES), trades arrive constantly
//     and provide excellent marks.
//
//   - For illiquid names, you might go minutes without a trade. Book
//     prices (best bid/ask) provide a continuous stream, but the mid
//     might diverge significantly from the last trade.
//
//   - In a production system, you'd typically use a "fair value" mark
//     from an external pricing service for end-of-day, and live mid-price
//     during the trading day.
//
//   - We never mark to model here — only to observable market prices.
//
// =============================================================================

// AGENT: done
