#pragma once
// =============================================================================
// risk/pnl_calculator.hpp
// =============================================================================
//
// System-wide aggregated P&L tracking.
//
// Relationship to PositionTracker
// --------------------------------
// PositionTracker tracks positions per-symbol, computes per-symbol P&L.
// PnlCalculator aggregates across ALL symbols into a single portfolio P&L.
//
// They serve different purposes:
//   PositionTracker:  "What's my net in AAPL? What's my AAPL P&L?"
//   PnlCalculator:    "What's my total portfolio P&L right now?"
//
// In this architecture, both are updated from the same two event streams:
//   1. Fill events  (from OMS)
//   2. Market data  (from Dispatcher, via IMarketDataListener)
//
// KNOWN BUG — DEV-004
// --------------------
// The onFill() implementation uses int32_t for an intermediate scaling step.
// int32_t max ≈ 2,147,483,647 (~2.1 billion).
//
// At 50,000 shares * $500 price * 1e4 scale factor:
//   50,000 * 500 * 10,000 = 250,000,000,000 → OVERFLOWS int32_t
//
// The fix is to change the intermediate to int64_t.
// See: tests/risk/test_pnl_calculator.cpp::LargePositionDoesNotOverflow
//
// Why this bug is subtle:
//   - The overflow is SILENT on most platforms (undefined behavior, but
//     in practice wraps around on x86 two's complement).
//   - Small orders (typical unit test sizes) never trigger it.
//   - The resulting P&L drifts in unpredictable directions — sometimes
//     appearing to profit on losing trades.
//   - Only manifests in production with large institutional order sizes.
//
// =============================================================================
#include "../interfaces/i_market_data_listener.hpp"
#include <unordered_map>
#include <cstdint>

class PnlCalculator : public IMarketDataListener {
public:
    // -------------------------------------------------------------------------
    // Called by OMS on each fill.
    //
    // qty      : absolute fill quantity (always positive)
    // price    : execution price
    // is_buy   : true for buy fills, false for sell fills
    //
    // NOTE: Contains intentional DEV-004 overflow bug in the scaling path.
    //       See implementation in pnl_calculator.cpp for details.
    //
    // Realized P&L accounting:
    //   - A buy fill COSTS money  → realized_pnl_ -= (qty * price)
    //   - A sell fill EARNS money → realized_pnl_ += (qty * price)
    //
    // This "cash flow" model means:
    //   realized_pnl_ = sum of all sell proceeds - sum of all buy costs
    //
    // Flat portfolio → realized_pnl_ should equal total locked-in P&L.
    // Open portfolio → realized_pnl_ is negative (cash spent on inventory).
    //   Add unrealized_pnl_ to get total economic P&L.
    //
    // -------------------------------------------------------------------------
    void onFill(uint32_t symbol, double qty, double price, bool is_buy) noexcept;

    // -------------------------------------------------------------------------
    // Portfolio-level P&L accessors.
    //
    // realizedPnl():   Cash P&L from fills (buy costs subtracted, sell proceeds added).
    //                  This is a running total across all symbols and fills.
    //
    // unrealizedPnl(): Mark-to-market P&L on open positions.
    //                  Updated by onBook() and onTrade() as prices move.
    //
    // totalPnl():      Economic P&L = realized + unrealized.
    //                  This is the number that matters for risk limits.
    // -------------------------------------------------------------------------
    [[nodiscard]] double realizedPnl()   const noexcept { return realized_pnl_; }
    [[nodiscard]] double unrealizedPnl() const noexcept { return unrealized_pnl_; }
    [[nodiscard]] double totalPnl()      const noexcept { return realized_pnl_ + unrealized_pnl_; }

    // -------------------------------------------------------------------------
    // IMarketDataListener callbacks.
    //
    // Both update unrealized_pnl_ based on the price move from last_mark_.
    // The delta method avoids needing to iterate all open_qty_ entries:
    //
    //   unrealized_delta = (new_price - last_mark_[symbol]) * open_qty_[symbol]
    //   unrealized_pnl_ += unrealized_delta
    //   last_mark_[symbol] = new_price
    //
    // This works because unrealized_pnl_ is initialized to 0 on the first
    // fill (when open_qty_ is set), so the first mark update will compute
    //   delta = (first_mark - fill_price) * qty
    // which is the correct unrealized P&L from the initial fill.
    //
    // Caution: If you skip mark updates for a symbol (e.g., because it went
    // dark), unrealized_pnl_ for that symbol stays at its last known value.
    // -------------------------------------------------------------------------
    void onBook (const MDMessage&   msg) noexcept override;
    void onTrade(const TradeMessage& msg) noexcept override;

private:
    // -------------------------------------------------------------------------
    // Running P&L accumulators (portfolio-wide).
    //
    // realized_pnl_:
    //   Sum of (sell proceeds - buy costs) across all fills.
    //   For a flat book: equals total locked-in P&L.
    //   For an open book: partially negative (open positions cost cash).
    //
    // unrealized_pnl_:
    //   Mark-to-market value of open inventory above/below cost.
    //   Updated incrementally on every mark tick.
    //   Can be positive (open profit) or negative (open loss).
    // -------------------------------------------------------------------------
    double realized_pnl_   = 0.0;
    double unrealized_pnl_ = 0.0;

    // -------------------------------------------------------------------------
    // Per-symbol state for incremental mark-to-market.
    //
    // last_mark_[symbol]:
    //   The price at which unrealized_pnl_ was last computed for this symbol.
    //   Initialized to the fill price on first fill.
    //   Updated to the new price on every book/trade event.
    //
    // open_qty_[symbol]:
    //   Signed net quantity (positive = long, negative = short).
    //   Initialized to +qty on buy fills, -qty on sell fills.
    //   Used to compute unrealized P&L delta on each price move.
    //
    // These maps are the private state that was missing from the original stub.
    // They are intentionally NOT tracked by PositionTracker to keep the two
    // classes fully independent — PnlCalculator is a portfolio-level concern,
    // PositionTracker is a per-symbol concern.
    // -------------------------------------------------------------------------
    std::unordered_map<uint32_t, double> last_mark_;  // symbol → last mark price
    std::unordered_map<uint32_t, double> open_qty_;   // symbol → signed net qty
};

// AGENT: done
