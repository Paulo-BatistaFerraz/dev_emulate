#pragma once
// ============================================================================
// oms/orders/limit_order.hpp
// ============================================================================
//
// Command pattern implementation for limit orders.
//
// A limit order instructs the exchange to execute at the specified price OR
// BETTER. "Better" means:
//   - For a buy:  fill price <= limit_price_  (pay no more than the limit)
//   - For a sell: fill price >= limit_price_  (receive no less than the limit)
//
// If the limit price is not available, the order rests on the exchange book
// (as a passive, "maker" order) waiting for a contra-side order to match it.
// Limit orders can live on the book for an extended period — seconds, minutes,
// hours — depending on market conditions.
//
// LIMIT ORDER LIFECYCLE
// ----------------------
//
//   New
//    │
//    │  execute(session) called by OMS
//    ▼
//   PendingAck ──────────────────────────────────────── Rejected
//    │                                                   (terminal)
//    │  ExecType=New ack from exchange
//    ▼
//   Acked ──────────────────────────────────────────── Filled (sweep)
//    │                                                   (terminal)
//    │  ExecType=PartialFill
//    ▼
//   PartialFill ──────────────────────────────────── Filled
//    │                                                 (terminal)
//    │  cancel(session) or cancelReplace()
//    ▼
//   PendingCancel ──► Cancelled  (terminal)
//                 └─► Filled     (race: fill beats cancel)
//
//   Acked → PendingCancel (cancel while fully live)
//   PartialFill → PendingCancel (cancel while partially live)
//
// CANCEL-REPLACE (MODIFY)
// -----------------------
// Unlike market orders, limit orders CAN be cancel-replaced while in Acked or
// PartialFill state. A cancel-replace atomically:
//   1. Cancels the existing order on the book.
//   2. Submits a new order with the updated price/qty, preserving priority if
//      the exchange supports it (NASDAQ OUCH "Replace Order" message does this).
//
// From our model's perspective, a successful replace brings the order back to
// Acked with new parameters. The ExecType=Replaced report triggers:
//   current state → Acked (after replace() is called to update fields).
//
// replace() updates qty_ and limit_price_ in-place. The ClOrdId is preserved
// (or the exchange issues a new one via OrigClOrdId/ClOrdId pair — depends on
// protocol. FIX always issues a new ClOrdId; OUCH reuses the token).
//
// PARTIAL FILLS AND REMAINING QUANTITY
// -------------------------------------
// As fills arrive, filled_qty_ accumulates. remainingQty() = qty_ - filled_qty_.
// When remainingQty() hits zero, the order is Filled (terminal).
//
// After a cancel-replace that increases qty_, filled_qty_ is NOT reset — it
// reflects total execution on the original + replaced legs. This matches FIX
// CumQty (tag 14) semantics.
//
// THREAD SAFETY
// -------------
// Same as MarketOrder: not thread-safe. OMS serialises all mutations.
//
// ============================================================================

#include "../../interfaces/i_order.hpp"
#include "../../interfaces/i_session.hpp"
#include "../../infra/logging/binary_logger.hpp"
#include <cstring>

// ============================================================================
// LimitOrder
// ============================================================================
class LimitOrder final : public IOrder {
public:
    // -------------------------------------------------------------------------
    // Constructor
    //
    // id          : unique ClOrdId assigned by OMS before construction.
    // sym         : hashed symbol integer.
    // qty         : total order quantity (shares/contracts).
    // limit_price : worst acceptable execution price.
    //               For buys:  fill price <= limit_price (pay at most this).
    //               For sells: fill price >= limit_price (receive at least this).
    // is_buy      : true = buy, false = sell.
    //
    // Initial state is always New.
    // -------------------------------------------------------------------------
    LimitOrder(ClOrdId id, Symbol sym, uint32_t qty,
               double limit_price, bool is_buy)
        : id_(id), sym_(sym), qty_(qty), limit_price_(limit_price),
          is_buy_(is_buy), state_(OrderState::New) {}

    // -------------------------------------------------------------------------
    // execute() — Command pattern: submit this order to the venue.
    //
    // Sets state to PendingAck then calls session.send(*this).
    // The session serialises the order (e.g., OUCH "Enter Order", FIX 35=D)
    // and transmits it to the exchange.
    // -------------------------------------------------------------------------
    void execute(ISession& session) override;

    // -------------------------------------------------------------------------
    // cancel() — request cancellation.
    //
    // Valid from Acked and PartialFill states.
    // Sets state to PendingCancel and calls session.cancel(id_).
    // -------------------------------------------------------------------------
    void cancel(ISession& session) override;

    // -------------------------------------------------------------------------
    // serialize() — write to the binary audit log.
    // -------------------------------------------------------------------------
    void serialize(BinaryLogger<>& log) const override;

    // -------------------------------------------------------------------------
    // IOrder accessors
    // -------------------------------------------------------------------------
    [[nodiscard]] ClOrdId    id()     const noexcept override { return id_; }
    [[nodiscard]] Symbol     symbol() const noexcept override { return sym_; }
    [[nodiscard]] OrderState state()  const noexcept override { return state_; }

    // -------------------------------------------------------------------------
    // LimitOrder-specific accessors
    // -------------------------------------------------------------------------

    // The worst acceptable fill price.
    [[nodiscard]] double   limitPrice()    const noexcept { return limit_price_; }

    // Total original (or most recently replaced) quantity.
    [[nodiscard]] uint32_t qty()           const noexcept { return qty_; }

    // Buy (true) or sell (false).
    [[nodiscard]] bool     isBuy()         const noexcept { return is_buy_; }

    // Cumulative quantity filled across all fill reports.
    [[nodiscard]] uint32_t filledQty()     const noexcept { return filled_qty_; }

    // Quantity still waiting to be filled (qty_ - filled_qty_).
    // Returns 0 if qty_ <= filled_qty_ (should never be negative, but guard it).
    [[nodiscard]] uint32_t remainingQty()  const noexcept {
        return qty_ > filled_qty_ ? qty_ - filled_qty_ : 0u;
    }

    // Volume-weighted average fill price (VWAP). 0.0 if no fills yet.
    [[nodiscard]] double   avgFillPrice()  const noexcept { return avg_fill_price_; }

    // True iff the order has reached a terminal state (Filled/Cancelled/Rejected).
    [[nodiscard]] bool isDone() const noexcept {
        return state_ == OrderState::Filled
            || state_ == OrderState::Cancelled
            || state_ == OrderState::Rejected;
    }

    // -------------------------------------------------------------------------
    // Mutators — driven by ExecutionReportHandler after validate() passes.
    //
    // The OMS drives these; strategies must not call them directly.
    // -------------------------------------------------------------------------

    // Directly set the order state. Caller must have called
    // StateMachine::validate(current, new) before invoking this.
    void setState(OrderState s) noexcept { state_ = s; }

    // Cancel-replace: update price and/or quantity in response to an
    // ExecType=Replaced execution report, or when OMS::cancelReplace() is called.
    //
    // new_qty   : new total quantity (may be larger or smaller than original).
    //             Note: new_qty must be > filled_qty_ (can't replace to a qty
    //             already exceeded — exchange will reject it).
    // new_price : new limit price. May be more or less aggressive than original.
    //
    // After replace(), the order returns to Acked state (handled by
    // ExecutionReportHandler mapping ExecType=Replaced → Acked).
    void replace(uint32_t new_qty, double new_price) noexcept {
        qty_         = new_qty;
        limit_price_ = new_price;
        // Note: filled_qty_ is intentionally NOT reset.
        // FIX CumQty (tag 14) accumulates across the life of the order chain.
        // The new remaining qty = new_qty - old_filled_qty.
    }

    // Record a fill against this order. Updates filled_qty_ and recalculates
    // the VWAP. Called by ExecutionReportHandler on ExecType=PartialFill or Fill.
    //
    // qty   : quantity filled in this single report (LastQty, FIX tag 32).
    //         NOT cumulative. The handler tracks cumulative via CumQty (tag 14)
    //         cross-check but the increment here is per-report.
    // price : fill price for this report (LastPx, FIX tag 31).
    //
    // After this call, check remainingQty() to determine if the order is done.
    // The state transition (PartialFill → Filled or PartialFill → PartialFill)
    // is handled by ExecutionReportHandler based on remaining quantity.
    void addFill(uint32_t qty, double price) noexcept {
        filled_qty_ += qty;
        // Incremental VWAP:
        //   new_vwap = (old_vwap * old_filled + price * this_qty) / new_filled
        // The expression (filled_qty_ - qty) recovers old_filled_qty.
        avg_fill_price_ = (avg_fill_price_ * static_cast<double>(filled_qty_ - qty)
                           + price * static_cast<double>(qty))
                          / static_cast<double>(filled_qty_);
    }

private:
    // -----------------------------------------------------------------
    // Order identity — partially mutable (replace() can change qty/price)
    // -----------------------------------------------------------------
    ClOrdId    id_;            // client order ID — our identifier, not the exchange's
    Symbol     sym_;           // hashed symbol
    uint32_t   qty_;           // current total qty (updated by replace())
    double     limit_price_;   // current limit price (updated by replace())
    bool       is_buy_;        // buy or sell — immutable

    // -----------------------------------------------------------------
    // Mutable state
    // -----------------------------------------------------------------
    OrderState state_;                  // current lifecycle state
    uint32_t   filled_qty_     = 0;     // cumulative fills received
    double     avg_fill_price_ = 0.0;   // VWAP of all fills
};

// ============================================================================
// Inline method implementations
// ============================================================================

inline void LimitOrder::execute(ISession& session)
{
    // New → PendingAck before session.send() to ensure correct state even if
    // session triggers a synchronous callback (e.g., in unit test stubs).
    state_ = OrderState::PendingAck;
    session.send(*this);
}

inline void LimitOrder::cancel(ISession& session)
{
    // Only cancel if the order is currently live on the exchange book.
    // Acked: fully live, no fills yet.
    // PartialFill: partially live, some fills received.
    //
    // We do NOT attempt to cancel from PendingAck because:
    //   (a) The exchange doesn't have the order confirmed live yet.
    //   (b) A cancel-before-ack creates a protocol sequencing issue.
    //   (c) DEV-001 would address that scenario if needed.
    if (state_ == OrderState::Acked || state_ == OrderState::PartialFill) {
        state_ = OrderState::PendingCancel;
        session.cancel(id_);
    }
    // If already in PendingCancel, Filled, Cancelled, or Rejected: no-op.
}

inline void LimitOrder::serialize(BinaryLogger<>& log) const
{
#pragma pack(push, 1)
    struct LimitRecord {
        char     tag[4];   // "LMT\0"
        ClOrdId  id;
        Symbol   sym;
        uint32_t qty;
        double   price;
    };
#pragma pack(pop)
    LimitRecord rec{};
    std::memcpy(rec.tag, "LMT", 4);
    rec.id    = id_;
    rec.sym   = sym_;
    rec.qty   = qty_;
    rec.price = limit_price_;
    log.write(&rec, sizeof(rec));
}

// AGENT: done
