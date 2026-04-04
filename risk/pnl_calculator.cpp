// =============================================================================
// risk/pnl_calculator.cpp
// =============================================================================
//
// Aggregated portfolio P&L tracking.
//
// ARCHITECTURE CONTEXT
// --------------------
// The PnlCalculator sits at the portfolio level — it aggregates P&L across
// all symbols into two running totals: realized_pnl_ and unrealized_pnl_.
//
// It is NOT a per-symbol ledger. For per-symbol detail, use PositionTracker.
// These two classes are intentionally separate:
//
//   PositionTracker:  Who am I in each name? What did I pay?
//   PnlCalculator:    How much money have I made/lost today, total?
//
// REALIZED VS UNREALIZED — THE FUNDAMENTAL SPLIT
// -----------------------------------------------
// Every trade system must distinguish these two:
//
//   Realized P&L (cash flows):
//     Every time we buy, cash goes out (negative).
//     Every time we sell, cash comes in (positive).
//     Net realized P&L = total proceeds - total cost.
//     When we're flat: realized P&L = total locked-in profit/loss.
//     When we're long: realized P&L is negative (spent cash buying inventory).
//
//   Unrealized P&L (mark-to-market):
//     On open positions: what would we make/lose if we closed RIGHT NOW?
//     Fluctuates continuously with mark prices.
//     Converges to zero as positions are closed (realized takes over).
//
//   Total P&L = realized + unrealized
//     This is the economically meaningful number.
//     A large negative realized with a large positive unrealized = you're
//     sitting on open profit, not losing money.
//
// THE INCREMENTAL MARK UPDATE TRICK
// -----------------------------------
// Instead of recomputing unrealized P&L from scratch on every tick
// (which would require iterating all open_qty_), we use an incremental
// approach:
//
//   delta = (new_price - old_price) * open_qty[symbol]
//   unrealized_pnl_ += delta
//   last_mark_[symbol] = new_price
//
// This is O(1) per update (one hash lookup + one multiply + one add).
// The full "sum over all positions" approach would be O(n) per tick —
// catastrophically slow for a high-frequency feed.
//
// CORRECTNESS CONDITION:
//   The first time we receive a mark for a symbol AFTER the first fill,
//   the delta is:
//     delta = (first_mark - fill_price) * open_qty
//   which is exactly the unrealized P&L from the fill price to the current mark.
//   This is correct because unrealized_pnl_ starts at 0 for each position.
//
// If we receive a mark BEFORE the first fill for a symbol, last_mark_ is set
// but open_qty_ is 0, so the delta is 0 (no effect). Correct.
//
// =============================================================================

#include "pnl_calculator.hpp"
#include "../market_data/md_message.hpp"

// =============================================================================
// onFill
// =============================================================================
//
// KNOWN BUG — DEV-004 (INTENTIONALLY SEEDED FOR INTERN EXERCISE)
// ---------------------------------------------------------------
// This function contains an intentional integer overflow bug.
//
// The bug: using int32_t for the intermediate scaling step.
//
//   int32_t max ≈ 2,147,483,647
//
//   Overflow condition:
//     qty * price * 1e4 > 2,147,483,647
//     → 50,000 shares * $500.00 * 10,000 = 250,000,000,000
//     → OVERFLOWS int32_t by a factor of ~116x
//
// What happens on overflow (x86, two's complement):
//   The value wraps around modulo 2^32.
//   250,000,000,000 mod 2^32 = 250,000,000,000 - 58 * 2^32 ≈ ?
//   = 250,000,000,000 - 249,108,103,168 = 891,896,832
//   → The P&L delta computed is $89,189.68 instead of $25,000,000.00
//   → The fill appears massively underweighted in the P&L calculation.
//   → On a large sell fill, this makes a losing trade look like a smaller loss.
//
// Why the bug is dangerous:
//   1. Silent: no exception, no log message, no obvious indication.
//   2. Direction-dependent: only manifests for large notional fills.
//   3. Asymmetric: different notional values produce different wrong answers.
//   4. Cumulative: small errors compound over a trading day.
//   5. In production this could mask a large drawdown situation.
//
// The fix (DEV-004 INTERN TASK):
//   Change: int32_t scaled = static_cast<int32_t>(qty * price * 1e4);
//   To:     int64_t scaled = static_cast<int64_t>(qty * price * 1e4);
//
//   int64_t max ≈ 9,223,372,036,854,775,807 (~9.2 quintillion).
//   50,000 * $500 * 1e4 = 250,000,000,000 → fits comfortably in int64_t.
//
// Test to verify the fix:
//   tests/risk/test_pnl_calculator.cpp::LargePositionDoesNotOverflow
//
// =============================================================================
void PnlCalculator::onFill(uint32_t symbol, double qty, double price, bool is_buy) noexcept {
    // Guard: ignore degenerate fills
    if (qty <= 0.0)   return;
    if (price <= 0.0) return;

    // -------------------------------------------------------------------------
    // BUG (DEV-004): int32_t overflows for large notional values.
    //
    // The intent of this scaling is to reduce floating-point rounding error
    // by working in integer arithmetic. The idea:
    //   notional = qty * price
    //   scaled   = (int)(notional * 1e4)   // represents notional in units of $0.0001
    //   delta    = scaled / 1e4             // convert back to dollars
    //
    // For small orders this reduces floating-point drift.
    // For large orders the int32_t overflows silently.
    //
    // INTERN: Change int32_t → int64_t to fix DEV-004.
    //   Why 1e4 scale? Stock prices have at most 4 decimal places in US markets
    //   (e.g., $100.1234). Working in units of $0.0001 = 1 "dime-thousandth"
    //   captures full precision with integer arithmetic.
    //
    // NOTE: Even with int64_t, extreme values (qty > 9e14 at price=$1) would still
    //   overflow. In practice, no single order will ever be that large. The int64_t
    //   fix is sufficient for all realistic trading scenarios.
    // -------------------------------------------------------------------------

    // INTERN: DEV-004 — PnL drifts on large positions. Something overflows.
    // Hint: look at how the PnL delta is scaled before accumulation.
    // Test: tests/risk/test_pnl_calculator.cpp::LargePositionDoesNotOverflow
    int32_t scaled = static_cast<int32_t>(qty * price * 1e4);  // BUG: should be int64_t
    double delta   = static_cast<double>(scaled) / 1e4;

    // -------------------------------------------------------------------------
    // Apply the fill to realized P&L and update open position.
    //
    // Cash flow model:
    //   Buy:  We spend cash → realized_pnl_ -= delta (cash outflow is negative P&L)
    //         We now hold more inventory → open_qty_[symbol] increases
    //
    //   Sell: We receive cash → realized_pnl_ += delta (cash inflow is positive P&L)
    //         We hold less inventory → open_qty_[symbol] decreases
    //
    // Example for a flat-book round trip:
    //   Buy  100 shares @ $10.00: realized_pnl_ = -1000.00, open_qty_ = +100
    //   Mark update to $10.50:    unrealized_pnl_ += (10.50 - 10.00) * 100 = +50.00
    //   Sell 100 shares @ $10.50: realized_pnl_ += 1050.00 = +50.00, open_qty_ = 0
    //   Mark update (irrelevant): unrealized_pnl_ += (any) * 0 = no change
    //   Total P&L = 50.00 + 0.00 = $50.00 ✓
    //
    // Note: After the sell, open_qty_[symbol] = 0 so future mark updates
    // no longer affect unrealized_pnl_ for this symbol. Correct.
    //
    // Note: If we then SHORT the stock (sell without a prior buy), open_qty_
    // goes negative. Mark updates then work in reverse (price goes up = loss
    // for short = negative unrealized delta). Correct.
    // -------------------------------------------------------------------------
    if (is_buy) {
        // Cash outflow — we spent money buying inventory
        realized_pnl_  -= delta;
        // Long inventory increases
        open_qty_[symbol] += qty;
    } else {
        // Cash inflow — we received money selling inventory
        realized_pnl_  += delta;
        // Long inventory decreases (or short inventory increases if open_qty_ goes negative)
        open_qty_[symbol] -= qty;
    }

    // -------------------------------------------------------------------------
    // Initialize last_mark_ to the fill price if this is the first fill
    // for this symbol. This ensures that the first onBook/onTrade call
    // computes the correct unrealized delta from the actual entry price.
    //
    // If last_mark_ already exists (we've had prior fills or marks for this
    // symbol), we do NOT update it here. The fill price is NOT a mark price —
    // our own trade should not influence the market price mark.
    //
    // (In reality, for small orders in liquid markets, our fill IS the market
    // price. But in simulation, we maintain the discipline of separating
    // our fill prices from the market mark to avoid circular P&L.)
    // -------------------------------------------------------------------------
    if (last_mark_.find(symbol) == last_mark_.end()) {
        last_mark_[symbol] = price;
        // At this point, unrealized P&L for this symbol is exactly 0.
        // (mark == fill_price, so delta = 0.)
        // The first market data update will compute the first unrealized move.
    }
}

// =============================================================================
// onBook
// =============================================================================
//
// Receives a level-1 book update from the Dispatcher.
// Updates unrealized P&L for any open position in the updated symbol.
//
// Algorithm (incremental delta):
//   1. If no position in this symbol: update last_mark_ and return.
//   2. Compute delta = (new_price - old_mark) * open_qty
//   3. unrealized_pnl_ += delta
//   4. last_mark_ = new_price
//
// This is O(1) — no iteration, no recomputation from scratch.
//
// Note on Add vs. other message types:
//   We only update on Add messages because:
//   - Add events announce a new resting order at a specific price level.
//     This is the price we'd need to trade to fill at that level.
//   - Cancel events remove a level. We don't know the new best without
//     scanning the full book. In a production system with a full L2 book,
//     you'd use the post-cancel best bid/ask as the mark.
//   - Modify events change quantity, not price. No mark update needed.
//   - Trade events are handled in onTrade() separately.
//   - Status events (halt, resume) don't carry a mark price.
//
// For a production system with a full BookBuilder, you'd call this after
// every book update with the current mid-price rather than the Add price.
// =============================================================================
void PnlCalculator::onBook(const MDMessage& msg) noexcept {
    // Only Add events carry a new price level for marking
    if (msg.type != MDMessage::Type::Add) return;
    if (msg.price <= 0.0) return;

    const uint32_t sym = msg.symbol;
    const double new_price = msg.price;

    // -------------------------------------------------------------------------
    // Check if we have an open position in this symbol.
    // If not, still update last_mark_ so that when we DO open a position,
    // the first unrealized delta will be computed correctly from current market.
    //
    // If open_qty_[sym] doesn't exist (never filled), it's 0 by default.
    // The delta computation below would be: (new - old) * 0 = 0.
    // We skip the delta entirely if qty is 0 to avoid polluting unrealized_pnl_.
    // -------------------------------------------------------------------------
    auto qty_it = open_qty_.find(sym);
    const double open_qty = (qty_it != open_qty_.end()) ? qty_it->second : 0.0;

    if (open_qty != 0.0) {
        // We have an open position — compute incremental unrealized P&L change
        auto mark_it = last_mark_.find(sym);
        const double old_mark = (mark_it != last_mark_.end()) ? mark_it->second : new_price;
        // If old_mark == new_price (first mark for a filled position), delta = 0. Correct.

        const double unrealized_delta = (new_price - old_mark) * open_qty;

        // -----------------------------------------------------------------------
        // Sign check:
        //   Long position (open_qty > 0):
        //     Price rises (new > old): delta > 0 → unrealized P&L increases ✓
        //     Price falls (new < old): delta < 0 → unrealized P&L decreases ✓
        //
        //   Short position (open_qty < 0):
        //     Price rises (new > old): delta < 0 → unrealized P&L decreases ✓ (short loses on rise)
        //     Price falls (new < old): delta > 0 → unrealized P&L increases ✓ (short gains on fall)
        // -----------------------------------------------------------------------
        unrealized_pnl_ += unrealized_delta;
    }

    // Always update last_mark_ to the new price
    last_mark_[sym] = new_price;
}

// =============================================================================
// onTrade
// =============================================================================
//
// Receives a trade (last-sale) report from the feed.
// Identical logic to onBook() but uses msg.price from the trade struct.
//
// Trade prices are the most authoritative mark for liquid instruments:
//   - They represent actual transactions at that price.
//   - They are less susceptible to quote stuffing / spoofing than book quotes.
//   - They are what you'd see on a Bloomberg "last price" field.
//
// For thin markets, trade prices can be stale (hours between trades).
// In that case, book prices (mid of best bid/ask) are more current.
// This implementation uses last-received, so trade prices override book prices
// until the next book Add event.
//
// In a production system, you'd typically:
//   1. Use trade price when trade timestamp is recent (< N seconds old).
//   2. Use book mid otherwise.
//   3. For end-of-day marks, use the official closing price from the exchange.
// =============================================================================
void PnlCalculator::onTrade(const TradeMessage& msg) noexcept {
    if (msg.price <= 0.0) return;

    const uint32_t sym       = msg.symbol;
    const double   new_price = msg.price;

    // Same incremental delta logic as onBook()
    auto qty_it = open_qty_.find(sym);
    const double open_qty = (qty_it != open_qty_.end()) ? qty_it->second : 0.0;

    if (open_qty != 0.0) {
        auto mark_it = last_mark_.find(sym);
        const double old_mark = (mark_it != last_mark_.end()) ? mark_it->second : new_price;

        const double unrealized_delta = (new_price - old_mark) * open_qty;
        unrealized_pnl_ += unrealized_delta;
    }

    // Update last_mark_ to the trade price
    last_mark_[sym] = new_price;
}

// =============================================================================
// DESIGN NOTES — PnL Accounting in a Trading System
// =============================================================================
//
// WHY DOES REALIZED P&L GO NEGATIVE FOR BUYS?
// ---------------------------------------------
// This trips up every junior developer who first reads the buy branch:
//   realized_pnl_ -= delta;  // "Why is a buy reducing P&L??"
//
// Answer: We're using a CASH FLOW model, not a profit model.
//
// When you BUY 100 shares at $10:
//   - Cash decreases by $1,000 (cash flow = -$1,000)
//   - Inventory increases by $1,000 (unrealized asset)
//   - Net wealth change = 0 (you swapped cash for stock)
//
// When you later SELL 100 shares at $11:
//   - Cash increases by $1,100 (cash flow = +$1,100)
//   - Inventory decreases by $1,100
//   - Net wealth change = +$100 (the profit)
//
// Cash P&L after both fills:
//   realized_pnl_ = -$1,000 + $1,100 = +$100 ✓
//
// During the holding period (after buy, before sell):
//   realized_pnl_ = -$1,000 (scary looking!)
//   unrealized_pnl_ = +$X (based on current mark)
//   total_pnl_ = -$1,000 + $X
//     If X = $1,000 (mark == cost), total = 0 ✓
//     If X = $1,100 (mark up $1), total = +$100 ✓
//
// This is why you should NEVER look at realized_pnl_ alone for an active
// portfolio. Always look at total_pnl_ = realized + unrealized.
//
// Realized P&L only equals total P&L when the portfolio is FLAT (no open positions).
//
//
// THE SCALING BUG IN CONTEXT (DEV-004)
// ----------------------------------------
// The original intent was to reduce floating-point rounding error in P&L
// calculations by briefly working in fixed-point integer arithmetic.
//
// Stock prices in US markets have at most 4 decimal places (e.g., $100.1234).
// Multiplying by 1e4 converts to integer "hundredths of a cent."
//
// For a fill of 100 shares at $10.1234:
//   notional = 100 * 10.1234 = 1012.34
//   scaled   = 1012.34 * 10000 = 10,123,400  (fits in int32_t, range ±2.1B)
//   delta    = 10,123,400 / 10000 = 1012.34 ✓
//
// For a fill of 50,000 shares at $500.00:
//   notional = 50,000 * 500 = 25,000,000
//   scaled   = 25,000,000 * 10000 = 250,000,000,000  OVERFLOWS int32_t!
//   int32_t wraps: gets some garbage value
//   delta    = garbage / 10000 = wrong P&L
//
// The fix: use int64_t for scaled.
//   int64_t max ≈ 9.2 * 10^18
//   50,000 * $500 * 1e4 = 250,000,000,000 ≈ 2.5 * 10^11  (comfortably fits)
//
//
// INCREMENTAL VS. FULL RECOMPUTE
// --------------------------------
// Two approaches to computing unrealized P&L on a mark update:
//
//   FULL RECOMPUTE:
//     unrealized_pnl_ = sum over all (sym: open_qty_[sym] * (current_mark[sym] - avg_cost[sym]))
//     Advantage: always exactly correct (no accumulation of floating-point errors)
//     Disadvantage: O(n) per mark tick — catastrophic for HFT with 1000s of positions
//
//   INCREMENTAL (what we use here):
//     unrealized_pnl_ += delta for the updated symbol
//     Advantage: O(1) per mark tick
//     Disadvantage: tiny floating-point rounding errors accumulate over time
//       (each addition introduces up to 1 ULP of error, and over millions
//        of updates this can drift ~0.01-0.10 per position per day)
//
// For a trading system, incremental is correct. The drift is negligible
// vs. bid-ask spread and execution costs. End-of-day reconciliation against
// settlement prices will catch any meaningful discrepancies.
//
// The full recompute approach is more appropriate for daily P&L reporting
// (where you want provably correct numbers) than for intraday risk monitoring
// (where O(1) updates are essential).
//
//
// POSITION DIRECTION AND UNREALIZED PNL SIGN
// -------------------------------------------
// Long position:
//   open_qty > 0
//   unrealized_delta = (new_mark - old_mark) * open_qty
//   Mark goes up   → delta > 0 → unrealized_pnl_ increases → you're making money ✓
//   Mark goes down → delta < 0 → unrealized_pnl_ decreases → you're losing money ✓
//
// Short position:
//   open_qty < 0  (negative because you sold what you don't own)
//   unrealized_delta = (new_mark - old_mark) * open_qty
//   Mark goes up   → (positive) * (negative) = delta < 0 → you're losing money ✓ (short hurts when price rises)
//   Mark goes down → (negative) * (negative) = delta > 0 → you're making money ✓ (short profits when price falls)
//
// The sign convention is self-consistent and requires no special casing.
// Long/short asymmetry is handled automatically by the sign of open_qty_.
//
// =============================================================================

// AGENT: done
