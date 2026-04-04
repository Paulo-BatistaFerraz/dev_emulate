#pragma once
// ============================================================================
// oms/orders/market_order.hpp
// ============================================================================
//
// Command pattern implementation for market orders.
//
// A market order instructs the exchange to execute at whatever the best
// available price is at the moment the order reaches the matching engine.
// There is no price constraint. The order will fill immediately against
// the contra side of the book at whatever price is posted there.
//
// MARKET ORDER LIFECYCLE
// ----------------------
//
//   New
//    │
//    │  execute(session) called by OMS
//    ▼
//   PendingAck ──────────────────────────────────────── Rejected
//    │                                                    (terminal)
//    │  exchange sends ExecType=New (ack)
//    ▼
//   Acked
//    │
//    │  exchange sends ExecType=Fill
//    ▼
//   Filled  (terminal)
//    │
//    │  OR: cancel() called while Acked
//    ▼
//   PendingCancel ──► Cancelled  (terminal)
//                 └─► Filled     (race: fill beats cancel)
//
// NOTE: market orders cannot be cancel-REPLACED once sent — only cancelled.
// This is because a cancel-replace on a market order is semantically undefined:
// you can change the quantity but not the price (there is no price). In practice
// venues either reject cancel-replace on MKT orders outright or treat it as a
// cancel + new order. We model it as: only cancel() is valid.
//
// If the strategy wants to reduce quantity, it must cancel and resubmit.
//
// THREAD SAFETY
// -------------
// MarketOrder is NOT thread-safe. The OMS serialises all mutations via its
// single-threaded event loop. Do not call setState() or addFill() from
// multiple threads simultaneously.
//
// FILLS AND AVERAGE PRICE
// -----------------------
// A market order typically fills in a single report (ExecType=Fill with full
// quantity). However, on fragmented venues or in fast markets, it may receive
// multiple partial fill reports before the full quantity is executed. We track:
//   - filled_qty_    : cumulative quantity filled so far
//   - avg_fill_price_: volume-weighted average fill price (VWAP of fills)
//
// The VWAP is updated incrementally:
//   new_avg = (old_avg * old_qty + new_price * new_qty) / new_total_qty
//
// This avoids storing every individual fill price.
//
// ============================================================================

#include "../../interfaces/i_order.hpp"
#include "../../interfaces/i_session.hpp"
#include "../../infra/logging/binary_logger.hpp"
#include <cstring>

// ============================================================================
// MarketOrder
// ============================================================================
//
// Concrete IOrder implementation for market orders.
//
// Design choices:
//   - final: no subclassing. Enables devirtualisation in hot paths.
//   - No exceptions: all methods are designed to be noexcept-safe. execute()
//     and cancel() are not marked noexcept because ISession may throw (if
//     implemented badly), but we do not throw ourselves.
//   - setState() is public: the OMS and ExecutionReportHandler need to drive
//     state changes from outside. We trust them to call validate() first.
//   - addFill() is public for the same reason.
//
// ============================================================================
class MarketOrder final : public IOrder {
public:
    // -------------------------------------------------------------------------
    // Constructor
    //
    // id      : unique order identifier assigned by the OMS before construction.
    //           The exchange never assigns our ClOrdId — we do. The exchange
    //           uses its own OrdId (tag 37) which we track separately if needed.
    // sym     : internal symbol integer (hashed from ticker string at startup).
    //           See infra/config/symbol_universe.hpp.
    // qty     : total quantity in shares/contracts.
    // is_buy  : true = Buy side, false = Sell side.
    //
    // Initial state is always New. The order is not in flight until execute()
    // is called.
    // -------------------------------------------------------------------------
    MarketOrder(ClOrdId id, Symbol sym, uint32_t qty, bool is_buy)
        : id_(id), sym_(sym), qty_(qty), is_buy_(is_buy),
          state_(OrderState::New) {}

    // -------------------------------------------------------------------------
    // execute() — Command pattern: the order knows how to submit itself.
    //
    // Sets state to PendingAck and calls session.send(*this). The session
    // serialises the order to the venue's wire format (OUCH, FIX, BOE, etc.)
    // and enqueues it for transmission.
    //
    // Called by OMS::submit() after risk checks pass.
    // Must not be called twice (state guard: only New → PendingAck is valid).
    // -------------------------------------------------------------------------
    void execute(ISession& session) override;

    // -------------------------------------------------------------------------
    // cancel() — request cancellation of this order.
    //
    // Only valid when state is Acked or PartialFill. Silently ignores the
    // request if the order is in any other state (already done, not yet acked,
    // etc.). The OMS checks state before calling, but the guard here is a
    // safety net.
    //
    // Sets state to PendingCancel and calls session.cancel(id_).
    // -------------------------------------------------------------------------
    void cancel(ISession& session) override;

    // -------------------------------------------------------------------------
    // serialize() — write order fields to the binary audit log.
    //
    // Called by the OMS whenever the order's state changes significantly.
    // The BinaryLogger is a lock-free ring buffer; this call is cheap.
    // -------------------------------------------------------------------------
    void serialize(BinaryLogger<>& log) const override;

    // -------------------------------------------------------------------------
    // IOrder accessors — identity and state
    // -------------------------------------------------------------------------
    [[nodiscard]] ClOrdId    id()     const noexcept override { return id_; }
    [[nodiscard]] Symbol     symbol() const noexcept override { return sym_; }
    [[nodiscard]] OrderState state()  const noexcept override { return state_; }

    // -------------------------------------------------------------------------
    // MarketOrder-specific accessors
    // -------------------------------------------------------------------------

    // Total order quantity (original, not remaining).
    [[nodiscard]] uint32_t qty()    const noexcept { return qty_; }

    // True if this is a buy order, false if sell.
    [[nodiscard]] bool     isBuy()  const noexcept { return is_buy_; }

    // Quantity filled so far (0 if no fills received yet).
    [[nodiscard]] uint32_t filledQty() const noexcept { return filled_qty_; }

    // Remaining quantity not yet filled.
    [[nodiscard]] uint32_t remainingQty() const noexcept {
        return qty_ > filled_qty_ ? qty_ - filled_qty_ : 0u;
    }

    // Volume-weighted average fill price. 0.0 if no fills received.
    [[nodiscard]] double avgFillPrice() const noexcept { return avg_fill_price_; }

    // True if the order has reached a terminal state and no further
    // execution reports are expected from the exchange.
    [[nodiscard]] bool isDone() const noexcept {
        return state_ == OrderState::Filled
            || state_ == OrderState::Cancelled
            || state_ == OrderState::Rejected;
    }

    // -------------------------------------------------------------------------
    // Mutators — called by ExecutionReportHandler after validate() succeeds.
    //
    // The OMS drives these; strategies must not call them directly.
    // -------------------------------------------------------------------------

    // Set the order state directly. Caller must have validated the transition
    // via StateMachine::validate(current, new) before calling this.
    void setState(OrderState s) noexcept { state_ = s; }

    // Record a fill. Updates filled_qty_ and recalculates the VWAP.
    //
    // qty   : quantity filled in this report (NOT cumulative — this is the
    //         ExecType=PartialFill or ExecType=Fill LastQty field, FIX tag 32).
    // price : fill price for this report (LastPx, FIX tag 31).
    //
    // VWAP formula (incremental):
    //   new_avg = (old_avg * old_filled + price * qty) / new_filled
    //
    // Note: filled_qty_ is incremented first, then used in the denominator.
    // The expression `(filled_qty_ - qty)` recovers the old filled quantity.
    void addFill(uint32_t qty, double price) noexcept {
        filled_qty_ += qty;
        // Incremental VWAP — avoids storing each fill individually.
        // filled_qty_ - qty == old_filled_qty before this fill.
        avg_fill_price_ = (avg_fill_price_ * static_cast<double>(filled_qty_ - qty)
                           + price * static_cast<double>(qty))
                          / static_cast<double>(filled_qty_);
    }

private:
    // -----------------------------------------------------------------
    // Order identity — immutable after construction
    // -----------------------------------------------------------------
    ClOrdId    id_;       // our assigned client order ID
    Symbol     sym_;      // hashed symbol integer
    uint32_t   qty_;      // total order quantity (shares/contracts)
    bool       is_buy_;   // true = buy, false = sell

    // -----------------------------------------------------------------
    // Mutable state — driven by execution reports from the exchange
    // -----------------------------------------------------------------
    OrderState state_;                 // current lifecycle state
    uint32_t   filled_qty_    = 0;     // cumulative filled quantity
    double     avg_fill_price_ = 0.0;  // VWAP of all fills received
};

// ============================================================================
// Inline method implementations
// ============================================================================

inline void MarketOrder::execute(ISession& session)
{
    // Transition: New → PendingAck.
    // We set the state BEFORE calling session.send() so that if send()
    // somehow triggers a synchronous callback (unlikely but possible in
    // test doubles), the state is already correct.
    state_ = OrderState::PendingAck;
    session.send(*this);
}

inline void MarketOrder::cancel(ISession& session)
{
    // Guard: only cancel if the order is in a live, cancellable state.
    // Acked and PartialFill are the only live states for a market order.
    // We do NOT cancel if state is PendingAck because:
    //   (a) the exchange hasn't confirmed the order is live yet.
    //   (b) sending a cancel before the ack creates a sequencing hazard.
    //   (c) DEV-001 would fix that — for now, we guard it out.
    if (state_ == OrderState::Acked || state_ == OrderState::PartialFill) {
        state_ = OrderState::PendingCancel;
        session.cancel(id_);
    }
    // Silent no-op otherwise. The OMS logs the failed cancel attempt.
}

inline void MarketOrder::serialize(BinaryLogger<>& log) const
{
#pragma pack(push, 1)
    struct MktRecord {
        char     tag[4];   // "MKT\0"
        ClOrdId  id;
        Symbol   sym;
        uint32_t qty;
    };
#pragma pack(pop)
    MktRecord rec{};
    std::memcpy(rec.tag, "MKT", 4);
    rec.id  = id_;
    rec.sym = sym_;
    rec.qty = qty_;
    log.write(&rec, sizeof(rec));
}

// AGENT: done
