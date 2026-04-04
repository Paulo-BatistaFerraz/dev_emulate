#pragma once
// =============================================================================
// risk/position_tracker.hpp
// =============================================================================
//
// Real-time net position per symbol.
// Subscribes to the Dispatcher as an IMarketDataListener for price updates.
// Updated by OMS on fills — not by market data directly.
//
// Key invariants:
//   - net_qty > 0  → long position
//   - net_qty < 0  → short position
//   - net_qty == 0 → flat (no open risk)
//
//   - avg_cost reflects the VWAP of all open lots in the current direction.
//     It resets to fill_price on a direction flip, and to 0.0 when flat.
//
//   - mark_price is the last known market price from book or trade feed.
//     It is used for unrealized P&L and notional exposure calculations.
//     Falls back to avg_cost when no market data has arrived yet.
//
//   - realized_pnl accumulates across the lifetime of the tracker for this symbol.
//     It is NEVER negative-adjusted — losses are just negative numbers.
//     Call reset() to zero it (e.g., for end-of-day reset in simulation).
//
// =============================================================================
#include <unordered_map>
#include <vector>
#include "../interfaces/i_market_data_listener.hpp"
#include "../interfaces/i_order.hpp"

class PositionTracker : public IMarketDataListener {
public:
    // -------------------------------------------------------------------------
    // Called by OMS on fill event.
    //
    // signed_qty convention:
    //   +N = buy fill of N shares
    //   -N = sell fill of N shares
    //
    // fill_price must be > 0. Zero/negative prices are silently ignored
    // to prevent corrupting the cost basis.
    //
    // This is on the hot path — O(1) amortized hash lookup + arithmetic.
    // -------------------------------------------------------------------------
    void onFill(Symbol sym, int32_t signed_qty, double fill_price) noexcept;

    // -------------------------------------------------------------------------
    // Query the current net position for a symbol.
    // Returns 0.0 if the symbol has never been traded.
    // -------------------------------------------------------------------------
    [[nodiscard]] double netPosition(Symbol sym) const noexcept {
        auto it = positions_.find(sym);
        return it != positions_.end() ? it->second.net_qty : 0.0;
    }

    // -------------------------------------------------------------------------
    // Dollar notional exposure: |net_qty| * mark_price (or avg_cost if no mark).
    // Used by PositionCheck and risk dashboards.
    // -------------------------------------------------------------------------
    [[nodiscard]] double notionalExposure(Symbol sym) const noexcept;

    // -------------------------------------------------------------------------
    // P&L accessors
    //
    // unrealizedPnl: floating P&L based on (mark_price - avg_cost) * net_qty
    //   This fluctuates on every mark update and is NOT locked in.
    //
    // realizedPnl:   locked-in P&L from closed/reduced positions.
    //   This is permanent until an explicit reset().
    // -------------------------------------------------------------------------
    [[nodiscard]] double unrealizedPnl(Symbol sym) const noexcept;
    [[nodiscard]] double realizedPnl(Symbol sym)   const noexcept;

    // -------------------------------------------------------------------------
    // Reset a single symbol's position record to zero.
    // Used for end-of-day reset, simulation teardown, or reconciliation.
    //
    // WARNING: Discards realized P&L history for this symbol.
    //          Flush to persistent storage before calling in production.
    // -------------------------------------------------------------------------
    void reset(Symbol sym) noexcept;

    // -------------------------------------------------------------------------
    // Returns a vector of all symbols with a non-zero net position.
    // O(n) scan — do NOT call on the hot path.
    // Useful for end-of-day flattening, position dumps, reconciliation.
    // -------------------------------------------------------------------------
    [[nodiscard]] std::vector<Symbol> openPositions() const noexcept;

    // -------------------------------------------------------------------------
    // IMarketDataListener — used to update mark prices for unrealized P&L.
    //
    // onBook:  updates mark_price on Add events (new price level posted)
    // onTrade: updates mark_price on every trade (last sale price)
    //
    // These run on the market data thread. In this architecture the event
    // loop serializes all calls, so no locking is needed.
    // -------------------------------------------------------------------------
    void onBook (const MDMessage&   msg) noexcept override;
    void onTrade(const TradeMessage& msg) noexcept override;

private:
    // -------------------------------------------------------------------------
    // Per-symbol position record.
    //
    // All fields default to 0.0 via aggregate initialization.
    // The tracker relies on operator[] creating default-initialized entries.
    // -------------------------------------------------------------------------
    struct Position {
        double net_qty      = 0.0;   // Signed: +long, -short, 0=flat
        double avg_cost     = 0.0;   // VWAP of open lots in current direction
        double mark_price   = 0.0;   // Last known market price (book or trade)
        double realized_pnl = 0.0;   // Locked-in P&L from closes/reductions
    };

    // -------------------------------------------------------------------------
    // Symbol → Position map.
    //
    // unordered_map gives O(1) amortized lookup by numeric symbol ID.
    // Symbol (uint32_t) has a trivial hash, so collision risk is low.
    //
    // We never erase entries (even after a full close) because:
    //   (a) The realized_pnl history lives here.
    //   (b) Avoiding erase simplifies the hot path (no need to check for
    //       post-zero-qty cleanup).
    //   (c) The number of distinct symbols in a session is bounded (~10k max
    //       for a typical US equity trading session).
    // -------------------------------------------------------------------------
    std::unordered_map<Symbol, Position> positions_;
};

// AGENT: done
