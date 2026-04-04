#pragma once
// =============================================================================
// strategy/execution_algo.hpp
// =============================================================================
// ExecutionAlgoBase: shared base class for all execution algorithms.
//
// Motivation
// ----------
// Every execution algorithm — TWAP, VWAP, Sniper, Peg, POV — shares a common
// set of responsibilities:
//
//   1. Track how much of the parent order has been filled.
//   2. Maintain the current best bid/ask from the market data feed.
//   3. Handle session disconnects gracefully (halt slicing, await reconnect).
//   4. Compute the average fill price for performance attribution (slippage
//      vs TWAP/VWAP benchmark).
//
// Rather than copy-pasting this logic into every concrete algo, we extract it
// into ExecutionAlgoBase.  Each concrete algo derives from this class and
// overrides only onSignal() (where the algo-specific slicing logic lives).
//
// The base class is thin by design.  It holds only state that is genuinely
// common.  Algo-specific state (TWAP: slices_remaining_; VWAP: bucket volumes;
// Sniper: fired_ flag) lives in the derived class.
//
// Relationship to interfaces
// --------------------------
//
//   IExecutionAlgo          (pure interface — interfaces/i_execution_algo.hpp)
//        ▲
//        │  inherits
//   ExecutionAlgoBase       (this file — shared implementation)
//        ▲
//        │  derived
//   TwapAlgo / VwapAlgo / SniperAlgo / PegAlgo ...
//
// The EventLoop holds IExecutionAlgo&.  It never knows about ExecutionAlgoBase
// or any concrete type.  Swapping TWAP for Sniper at runtime = swap the
// IExecutionAlgo reference.  Nothing else changes.
//
// Thread safety
// -------------
// NOT thread-safe.  ExecutionAlgoBase is owned by the strategy thread.
// The EventLoop calls onBook from the market-data receive thread (same as the
// strategy thread in this architecture).  onFill is called by the OMS thread.
// If those are different threads, external synchronization is required.
//
// Performance notes
// -----------------
// onBook runs on the hot path — every book update calls it.  It must be
// branchless and cache-friendly.  The implementation updates best_bid_ and
// best_ask_ with simple comparisons; no dynamic dispatch beyond the virtual
// call from IExecutionAlgo.
//
// onFill runs off-path and can afford a division for the weighted average.
// =============================================================================

#include "../interfaces/i_execution_algo.hpp"
#include "../interfaces/i_session.hpp"
#include <cstdint>

// ---------------------------------------------------------------------------
// ExecutionAlgoBase
// ---------------------------------------------------------------------------
class ExecutionAlgoBase : public IExecutionAlgo {
public:
    // -----------------------------------------------------------------------
    // Construction
    // -----------------------------------------------------------------------

    /// @param session    The venue session used to send/cancel child orders.
    ///                   Must outlive this object.
    /// @param total_qty  Total parent order quantity to execute.  All fills
    ///                   are counted against this until isComplete() returns
    ///                   true.
    ExecutionAlgoBase(ISession& session, uint32_t total_qty)
        : session_(session)
        , total_qty_(total_qty)
    {}

    // Virtual destructor — derived classes may have non-trivial dtors.
    ~ExecutionAlgoBase() override = default;

    // -----------------------------------------------------------------------
    // IExecutionAlgo interface — base implementations
    // -----------------------------------------------------------------------

    /// Update best bid/ask from the book message.
    ///
    /// Derived classes call ExecutionAlgoBase::onBook(msg) first (via super
    /// call) to maintain best_bid_/best_ask_, then add their own logic.
    ///
    /// Only processes Add messages.  Cancel/Modify messages can theoretically
    /// change the BBO but in this simplified model we rely on the next Add to
    /// establish the new BBO.  See alpha_model.cpp for the full rationale.
    void onBook(const MDMessage& msg) noexcept override;

    /// Record a fill event and update the running average fill price.
    ///
    /// avg_fill_px_ is updated as a weighted average:
    ///   new_avg = (old_avg * old_filled + fill_price * fill_qty) / new_filled
    ///
    /// This is the correct way to compute a running average price — never
    /// simply average fill prices, as fills can be different sizes.
    ///
    /// Derived classes call ExecutionAlgoBase::onFill(fill) to update common
    /// state, then may add their own logic (e.g. check if parent is complete).
    void onFill(const FillEvent& fill) override;

    /// Mark the session as down.  Derived classes override and call super.
    /// When session is down, the algo should halt all slicing — do not send
    /// new child orders into a session that will reject them.
    void onSessionDown() override { session_down_ = true; }

    // -----------------------------------------------------------------------
    // Quantity accessors
    // -----------------------------------------------------------------------

    /// Total parent order quantity (set at construction, never changes).
    [[nodiscard]] uint32_t totalQty() const noexcept { return total_qty_; }

    /// Quantity filled so far across all child orders.
    [[nodiscard]] uint32_t filledQty() const noexcept { return filled_qty_; }

    /// Quantity remaining to fill.  Returns 0 if already complete (filled ≥
    /// total) rather than underflowing to a huge uint32.
    [[nodiscard]] uint32_t remainingQty() const noexcept {
        return total_qty_ > filled_qty_ ? total_qty_ - filled_qty_ : 0u;
    }

    /// Returns true if the parent order is fully filled.
    /// Derived classes should check isComplete() before sending any new child
    /// orders.
    [[nodiscard]] bool isComplete() const noexcept {
        return filled_qty_ >= total_qty_;
    }

    // -----------------------------------------------------------------------
    // Session state
    // -----------------------------------------------------------------------

    /// Returns true if the session is currently down (set by onSessionDown).
    /// Reset to false when the session reconnects.
    [[nodiscard]] bool isSessionDown() const noexcept { return session_down_; }

    /// Called by the SessionManager when the session comes back up.
    /// Resets the session_down_ flag so slicing can resume.
    void onSessionUp() noexcept { session_down_ = false; }

    // -----------------------------------------------------------------------
    // Price accessors
    // -----------------------------------------------------------------------

    /// Best bid price from the most recent Add message on the bid side.
    /// 0.0 if no bid has been seen yet.
    [[nodiscard]] double bestBid() const noexcept { return best_bid_; }

    /// Best ask price from the most recent Add message on the ask side.
    /// 0.0 if no ask has been seen yet.
    [[nodiscard]] double bestAsk() const noexcept { return best_ask_; }

    /// Mid-price: (best_bid + best_ask) / 2.
    /// Returns 0.0 if either side is unknown.
    [[nodiscard]] double midPrice() const noexcept {
        if (best_bid_ <= 0.0 || best_ask_ <= 0.0) return 0.0;
        return (best_bid_ + best_ask_) / 2.0;
    }

    /// Volume-weighted average fill price across all fills received so far.
    /// Returns 0.0 if no fills have been received.
    ///
    /// Used for slippage calculation:
    ///   slippage = avg_fill_px_ - arrival_mid_px  (for buy orders)
    ///   slippage = arrival_mid_px - avg_fill_px_  (for sell orders)
    [[nodiscard]] double avgFillPrice() const noexcept { return avg_fill_px_; }

    /// Returns the bid-ask spread in absolute price terms.
    /// Returns 0.0 if either side is unknown.
    [[nodiscard]] double spread() const noexcept {
        if (best_bid_ <= 0.0 || best_ask_ <= 0.0) return 0.0;
        return best_ask_ - best_bid_;
    }

    /// Returns the bid-ask spread in basis points:
    ///   spread_bps = (ask - bid) / mid * 10000
    /// Returns 0.0 if mid is 0 or either side is unknown.
    [[nodiscard]] double spreadBps() const noexcept {
        const double mid = midPrice();
        if (mid <= 0.0) return 0.0;
        return (best_ask_ - best_bid_) / mid * 10000.0;
    }

protected:
    // -----------------------------------------------------------------------
    // Protected members — accessible to derived classes
    // -----------------------------------------------------------------------
    // Convention: all derived-class access goes through these fields directly
    // (not through accessors) for performance on the hot path.  Accessors are
    // provided for external callers.

    ISession& session_;           // venue proxy (send child orders via this)

    uint32_t  total_qty_;         // parent order total quantity
    uint32_t  filled_qty_  = 0;   // quantity filled so far
    double    best_bid_    = 0.0; // most recent best bid price
    double    best_ask_    = 0.0; // most recent best ask price
    double    avg_fill_px_ = 0.0; // volume-weighted average fill price
    bool      session_down_ = false; // true when session is disconnected
};

// AGENT: done
