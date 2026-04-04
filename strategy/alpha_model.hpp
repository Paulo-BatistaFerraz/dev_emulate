#pragma once
// =============================================================================
// strategy/alpha_model.hpp
// =============================================================================
// AlphaModel: translates raw market data into actionable trading signals.
//
// Philosophy
// ----------
// The alpha model sits at the heart of any systematic strategy.  Its job is
// to extract a statistical edge from the market microstructure and express
// that edge as a Signal with a direction and a strength.  The execution algo
// then decides *how* to act on that signal; the alpha model only decides *what*
// the signal is.
//
// This implementation uses two simple microstructure signals:
//
//   1. Mid-price momentum
//      ─────────────────
//      The mid-price is the average of the best bid and best ask:
//        mid = (best_bid + best_ask) / 2
//      If the mid-price moves up by more than `momentum_threshold` (expressed
//      as a fraction of the previous mid), we fire a BuyAlpha signal.  The
//      threshold is typically set to 1–5 basis points (1bp = 0.0001) to filter
//      out noise while catching genuine directional moves.
//
//      Strength is scaled linearly: strength = |delta| / momentum_threshold,
//      clamped to [0, 1].  A 2x-threshold move gives strength 1.0 (clamp).
//
//   2. Spread compression
//      ──────────────────
//      The bid-ask spread is the cost of crossing the market.  When the spread
//      compresses below `spread_threshold` *and* there is concurrent momentum,
//      liquidity is cheap and price is moving — ideal conditions to take.
//      We upgrade the normal BuyAlpha/SellAlpha to UrgentBuy/UrgentSell.
//
//      Why urgent?  A tight spread is a transient phenomenon.  A large order on
//      the other side of the book, a news event, or an HFT algo repricing can
//      widen the spread in microseconds.  Urgent signals bypass the normal
//      slicing logic and send the full order immediately (Sniper behaviour).
//
// Per-symbol state
// ----------------
// The model tracks one SymbolState per instrument.  State is stored in an
// unordered_map keyed on the uint32 symbol id.  Memory is allocated on the
// first onBook() call for each symbol — no pre-registration required.
//
// Thread safety
// -------------
// NOT thread-safe.  The alpha model must be owned exclusively by the
// market-data receive thread.  The EventLoop, which is an IMarketDataListener,
// owns a reference to AlphaModel and calls onBook/onTrade from the hot path.
//
// Configuration
// -------------
// Thresholds can be tuned at runtime via setters without restarting.  In a
// production system these would be loaded from a config file and updated via
// a control channel.  For this emulator they are set in the constructor and
// can be overridden via the setters.
//
// Extending the model
// -------------------
// To add a new signal type:
//   1. Add a new case to the onBook() switch (or add an onTrade() branch).
//   2. Compute the signal and push it to history_.
//   3. Optionally export it via a dedicated accessor.
//
// To add a multi-symbol composite signal (cross-asset momentum, correlation
// pairs trading, etc.) you would extend SymbolState to include cross-symbol
// terms and compute the composite after updating both symbols.
// =============================================================================

#include "signal.hpp"
#include "../market_data/md_message.hpp"
#include <unordered_map>
#include <cmath>
#include <algorithm>

// ---------------------------------------------------------------------------
// AlphaModel
// ---------------------------------------------------------------------------
class AlphaModel {
public:
    // -----------------------------------------------------------------------
    // Construction
    // -----------------------------------------------------------------------

    /// Construct with configurable thresholds.
    ///
    /// @param momentum_threshold  Fractional mid-price move required to fire a
    ///                            directional signal.  Default 0.0002 = 2bps.
    ///                            Typical range: 1bp (noisy, high-frequency)
    ///                            to 10bp (conservative, less frequent).
    ///
    /// @param spread_threshold    Fractional spread (as fraction of mid) below
    ///                            which we upgrade to an urgent signal.
    ///                            Default 0.0001 = 1bp.  Must be tight enough
    ///                            to be meaningful but not so tight it never
    ///                            fires.  For liquid equities 0.5–2bp is typical.
    explicit AlphaModel(double momentum_threshold = 0.0002,
                        double spread_threshold   = 0.0001)
        : momentum_threshold_(momentum_threshold)
        , spread_threshold_(spread_threshold)
    {}

    // -----------------------------------------------------------------------
    // Hot-path entry points
    // -----------------------------------------------------------------------

    /// Process a book update message and return the resulting signal.
    ///
    /// Called on every Add/Cancel/Modify message from the Dispatcher.
    /// Must be noexcept — we are on the hot path.
    ///
    /// Returns Signal{None} if:
    ///   - msg.type is not Add (Cancels don't update the mid in this model)
    ///   - The symbol has no previous mid to compare against (first tick)
    ///   - Momentum is below threshold and spread is not compressed
    ///
    /// The returned signal is also pushed into the internal SignalHistory so
    /// that callers can query history_.
    [[nodiscard]] Signal onBook(const MDMessage& msg) noexcept;

    /// Process a trade message.
    ///
    /// Trade prints confirm that a price level was crossed — they don't update
    /// the quote (that comes separately via Add messages).  We update
    /// prev_trade in the symbol state for use by composite signals (not yet
    /// implemented) and return a None signal.
    ///
    /// In a more sophisticated model, trade prints would contribute to:
    ///   - Volume estimation (VWAP denominator)
    ///   - Order-flow imbalance (buy-initiated vs sell-initiated trades)
    ///   - Tick rule signing (no quote update → sign trades by price direction)
    [[nodiscard]] Signal onTrade(const TradeMessage& msg) noexcept;

    // -----------------------------------------------------------------------
    // Configuration
    // -----------------------------------------------------------------------

    /// Update the momentum threshold at runtime (e.g. from a config reload).
    void setMomentumThreshold(double t) noexcept { momentum_threshold_ = t; }

    /// Update the spread compression threshold at runtime.
    void setSpreadThreshold(double t) noexcept { spread_threshold_ = t; }

    [[nodiscard]] double momentumThreshold() const noexcept { return momentum_threshold_; }
    [[nodiscard]] double spreadThreshold()   const noexcept { return spread_threshold_; }

    // -----------------------------------------------------------------------
    // Accessors
    // -----------------------------------------------------------------------

    /// Returns the signal history ring buffer (read-only).
    /// Used by the execution algo to check signal persistence before sizing.
    [[nodiscard]] const SignalHistory<>& history() const noexcept { return history_; }

    /// Returns the number of symbols currently being tracked.
    [[nodiscard]] std::size_t trackedSymbols() const noexcept { return states_.size(); }

    /// Resets all per-symbol state and the signal history.
    /// Call this on session reconnect to avoid stale state from the
    /// previous session causing erroneous signals at reconnect time.
    void reset() noexcept {
        states_.clear();
        history_.reset();
    }

private:
    // -----------------------------------------------------------------------
    // Per-symbol state
    // -----------------------------------------------------------------------
    // Captured as a plain struct rather than spread across multiple maps.
    // Locality of reference: all fields for one symbol sit together in the
    // same cache line (or two).  The unordered_map lookup is a single pointer
    // chase after the hash — acceptable for O(1) amortized.

    struct SymbolState {
        double   prev_mid   = 0.0;   // mid-price from the previous Add tick
        double   prev_bid   = 0.0;   // best bid from the previous Add tick
        double   prev_ask   = 0.0;   // best ask from the previous Add tick
        double   prev_trade = 0.0;   // last trade price (from TradeMessage)
        uint64_t last_ts    = 0;     // timestamp of the last update (ns)
    };

    // -----------------------------------------------------------------------
    // Configuration
    // -----------------------------------------------------------------------
    double momentum_threshold_;   // fractional mid move to fire signal
    double spread_threshold_;     // fractional spread to upgrade to urgent

    // -----------------------------------------------------------------------
    // State
    // -----------------------------------------------------------------------
    std::unordered_map<uint32_t, SymbolState> states_;   // per-symbol state
    SignalHistory<> history_;                             // recent signal log

    // -----------------------------------------------------------------------
    // Private helpers
    // -----------------------------------------------------------------------

    /// Compute the normalised momentum for a symbol given the new mid-price.
    ///
    /// Returns (new_mid - prev_mid) / prev_mid if prev_mid > 0, else 0.
    /// As a side effect, updates state.prev_mid to new_mid.
    ///
    /// Normalising by prev_mid converts an absolute price delta into a
    /// fractional return, which is comparable across instruments with different
    /// price levels (e.g. $5 stock vs $500 stock).
    [[nodiscard]] double computeMomentum(SymbolState& state, double new_mid) noexcept;

    /// Compute the fractional bid-ask spread.
    /// Returns (ask - bid) / mid, or 0 if mid == 0.
    /// Expressed as a fraction (not basis points) to be directly comparable
    /// with spread_threshold_.
    [[nodiscard]] static double computeSpread(double bid, double ask) noexcept;

    /// Clamp a value to [lo, hi].
    [[nodiscard]] static double clamp(double v, double lo, double hi) noexcept {
        return v < lo ? lo : (v > hi ? hi : v);
    }
};

// AGENT: done
