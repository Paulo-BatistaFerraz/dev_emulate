#pragma once
// ============================================================================
// oms/oms.hpp
// ============================================================================
//
// OMS — Order Management System.
//
// The OMS is the central coordinator of the order lifecycle. It owns:
//   - The order book (OrderMap): all live orders, keyed by ClOrdId.
//   - The pending queue (PendingQueue): orders awaiting exchange acknowledgement.
//   - The execution report handler (ExecutionReportHandler): processes inbound
//     execution reports from the exchange and drives state transitions.
//
// It references (but does not own):
//   - ISession: the venue proxy — handles wire serialisation and transmission.
//   - RiskPipeline: pre-trade risk check chain. Must pass before submit.
//   - RiskContext: mutable context for risk checks (positions, notionals, etc.).
//
// CORE RESPONSIBILITIES
// ---------------------
//
//   submit(order):
//       1. Run the RiskPipeline. If any check rejects, return 0 (no send).
//       2. Insert the order into the OrderMap.
//       3. Push the order onto the PendingQueue (for timeout tracking).
//       4. Call order.execute(session_) — the order serialises itself and sends.
//       5. Increment counters. Return the ClOrdId.
//
//   cancel(id):
//       1. Find the order by ClOrdId.
//       2. Verify the order is in a cancellable state (Acked or PartialFill).
//       3. Call order.cancel(session_) — sets state to PendingCancel, sends cancel.
//       4. Return true on success.
//
//   cancelReplace(id, new_price, new_qty):
//       1. Find the order — must be a LimitOrder (market orders can't be replaced).
//       2. Verify state is Acked or PartialFill.
//       3. Call session_.cancelReplace() — sends the cancel-replace wire message.
//       4. Set order state to PendingCancel (awaiting exchange confirmation).
//       5. Return true on success.
//
//   onExecutionReport(rpt):
//       Delegate directly to exec_handler_.onReport(rpt).
//       Called by the session on the network receive path.
//
// THREAD MODEL
// ------------
// The OMS is single-threaded. It is designed for the "strategy event loop"
// pattern where all order mutations happen on one thread:
//
//   Strategy thread:
//     - Calls submit(), cancel(), cancelReplace()
//     - Calls onExecutionReport() (relayed from session callback)
//
// If the session fires callbacks from a separate network thread, the caller
// must serialise or use an MPSC queue to relay reports to the strategy thread.
// The OMS does NOT provide internal locking — that is the caller's contract.
//
// See strategy/event_loop.hpp for the recommended integration pattern.
//
// COUNTER FIELDS
// --------------
// total_submitted_ : count of orders that passed risk and were sent to venue.
// total_rejected_  : count of orders killed by the risk pipeline (not sent).
//
// These are plain uint64_t counters (not atomic) because the OMS is single-
// threaded. If you move to a multi-threaded design, make them atomic or move
// them to a separate telemetry struct.
//
// NEXT_ID GENERATION
// -------------------
// next_id_ is atomic<ClOrdId> so that a strategy running on a different thread
// can read the counter without a race. In the single-threaded model this is
// unnecessary but harmless overhead.
//
// ============================================================================

#include "order_map.hpp"
#include "pending_queue.hpp"
#include "execution_report.hpp"
#include "state_machine.hpp"
#include "../interfaces/i_session.hpp"
#include "../interfaces/i_risk_check.hpp"
#include "../risk/risk_pipeline.hpp"
#include <atomic>
#include <cstdint>

// ============================================================================
// OMS — Order Management System
// ============================================================================
class OMS {
public:
    // -------------------------------------------------------------------------
    // Constructor
    //
    // session  : venue proxy. OMS calls send/cancel/cancelReplace on it.
    //            Must outlive the OMS.
    // risk     : pre-trade risk check pipeline. Called on every submit().
    //            Must outlive the OMS.
    // risk_ctx : mutable risk context (positions, notionals, kill-switch state).
    //            Caller updates this after each fill/position change.
    //            Must outlive the OMS.
    //
    // The OMS does not own any of these — they are references/handles. Lifetime
    // management is the caller's (typically main() or a session manager object).
    // -------------------------------------------------------------------------
    OMS(ISession& session, RiskPipeline& risk, RiskContext& risk_ctx)
        : session_(session)
        , risk_(risk)
        , risk_ctx_(risk_ctx)
        , exec_handler_(order_map_)
        , next_id_(1)  // ClOrdId 0 is reserved as "invalid"
        , total_submitted_(0)
        , total_rejected_(0)
    {}

    // -------------------------------------------------------------------------
    // submit() — submit a new order through the risk pipeline.
    //
    // The caller constructs an IOrder (e.g., MarketOrder, LimitOrder) on the
    // OMS's pool allocator and passes a pointer here. The OMS takes ownership
    // in the sense that it tracks the order until terminal state.
    //
    // Steps:
    //   1. Run RiskPipeline::run(order, risk_ctx_).
    //      - If result == Reject: increment total_rejected_, return 0.
    //      - If result == HardStop: arm kill switch, increment rejected, return 0.
    //   2. Assign ClOrdId (already set on order by caller, or assigned here —
    //      see note below).
    //   3. Insert into order_map_.
    //   4. Push onto pending_queue_ for timeout tracking.
    //   5. Call order.execute(session_).
    //   6. Increment total_submitted_.
    //   7. Return order.id().
    //
    // Returns: the ClOrdId of the submitted order, or 0 if risk rejected.
    //
    // Note on ClOrdId assignment:
    //   The current design assumes the caller already set the ClOrdId on the
    //   order object before calling submit(). The OMS uses order.id() to
    //   register it. An alternative design is to have submit() assign next_id_
    //   and write it back — but that requires a setId() on IOrder, which
    //   couples the interface to OMS internals. We avoid that.
    //
    //   If you need the OMS to assign IDs, provide an allocateId() method and
    //   call it in the order constructor.
    // -------------------------------------------------------------------------
    [[nodiscard]] ClOrdId submit(IOrder& order) noexcept;

    // -------------------------------------------------------------------------
    // cancel() — cancel an existing live order.
    //
    // Looks up the order by id. Verifies it is in Acked or PartialFill state.
    // Calls order.cancel(session_) which:
    //   - Transitions state to PendingCancel.
    //   - Calls session_.cancel(id) to send the cancel request to the venue.
    //
    // Returns false if:
    //   - Order not found in the map.
    //   - Order is not in a cancellable state (already Filled, Cancelled,
    //     Rejected, PendingCancel, or still in PendingAck/New).
    //
    // Note: cancelling from PendingAck (before the exchange acks the order)
    // is intentionally not supported here. See DEV-001 in state_machine.cpp.
    // -------------------------------------------------------------------------
    [[nodiscard]] bool cancel(ClOrdId id) noexcept;

    // -------------------------------------------------------------------------
    // cancelReplace() — cancel and replace a live limit order.
    //
    // Only valid for LimitOrder objects. A cancel-replace:
    //   1. Sends a cancel-replace message to the exchange
    //      (NASDAQ OUCH: Replace Order; FIX: 35=G Order Cancel/Replace).
    //   2. Sets the order's state to PendingCancel (awaiting exchange confirm).
    //   3. When the exchange replies with ExecType=Replaced, onExecutionReport()
    //      transitions the order back to Acked and calls replace() to update
    //      the order's price and qty fields.
    //
    // Returns false if:
    //   - Order not found.
    //   - Order is not a LimitOrder (market orders cannot be replaced).
    //   - Order is not in Acked or PartialFill state.
    //
    // new_price : the new limit price for the replacement order.
    // new_qty   : the new total quantity. Must be > current filled_qty_.
    //             (Cannot reduce qty below what's already been filled — exchange
    //             will reject such a request.)
    // -------------------------------------------------------------------------
    [[nodiscard]] bool cancelReplace(ClOrdId id,
                                     double   new_price,
                                     uint32_t new_qty) noexcept;

    // -------------------------------------------------------------------------
    // onExecutionReport() — process an inbound execution report.
    //
    // Called by the session layer when an execution report message arrives from
    // the venue. Delegates directly to exec_handler_.onReport().
    //
    // This method is the single entry point for all inbound order events.
    // The session decoder normalises the wire format into an ExecutionReport
    // struct before calling this.
    // -------------------------------------------------------------------------
    void onExecutionReport(const ExecutionReport& rpt) noexcept;

    // -------------------------------------------------------------------------
    // Register a fill callback.
    //
    // The callback is forwarded to the ExecutionReportHandler. It fires when
    // any fill (partial or full) arrives. The strategy uses this to update
    // its position model and P&L tracker.
    //
    // Must be called before the first onExecutionReport() if fill notifications
    // are needed. Calling it after orders are live is safe but may miss fills
    // received before registration.
    // -------------------------------------------------------------------------
    void setFillCallback(ExecutionReportHandler::FillCallback cb, void* ctx) noexcept;

    // -------------------------------------------------------------------------
    // Accessors — read-only inspection of OMS state.
    // -------------------------------------------------------------------------

    // Look up an order by ClOrdId. Returns nullptr if not found.
    // The pointer is valid until the order is removed from the map.
    [[nodiscard]] IOrder* find(ClOrdId id) const noexcept {
        return order_map_.find(id);
    }

    // Number of orders currently tracked (submitted, not yet terminal + removed).
    [[nodiscard]] std::size_t openOrderCount() const noexcept {
        return order_map_.size();
    }

    // Total orders that passed risk and were sent to the venue.
    [[nodiscard]] uint64_t totalSubmitted() const noexcept {
        return total_submitted_;
    }

    // Total orders blocked by the risk pipeline (never sent to venue).
    [[nodiscard]] uint64_t totalRejected() const noexcept {
        return total_rejected_;
    }

    // The name of the last risk check that caused a rejection.
    // Returns nullptr if no rejection has occurred.
    [[nodiscard]] const char* lastRejectionReason() const noexcept {
        return risk_.lastFailure();
    }

    // Number of orders in the PendingAck queue (sent but not yet acked).
    [[nodiscard]] std::size_t pendingCount() const noexcept {
        return pending_queue_.size();
    }

    // -------------------------------------------------------------------------
    // sweepExpiredPending() — scan the pending queue for timed-out orders.
    //
    // Call this periodically (e.g., from the strategy's heartbeat timer).
    // Returns the number of orders that were expired and cancel-requested.
    //
    // now_ns : current time in nanoseconds (use TSCClock::now() or similar).
    // -------------------------------------------------------------------------
    uint32_t sweepExpiredPending(uint64_t now_ns) noexcept;

    // -------------------------------------------------------------------------
    // removeTerminal() — remove a completed order from the order map.
    //
    // Call this after the strategy has processed a terminal execution report
    // (Filled, Cancelled, or Rejected). This frees the slot in the order map.
    //
    // Note: the OMS does NOT automatically remove terminal orders because the
    // strategy may want to query the order's final state after it terminates.
    // The strategy must call this explicitly.
    //
    // Returns true if the order was found and removed, false otherwise.
    // -------------------------------------------------------------------------
    [[nodiscard]] bool removeTerminal(ClOrdId id) noexcept;

private:
    // -----------------------------------------------------------------
    // References to external dependencies (not owned)
    // -----------------------------------------------------------------
    ISession&     session_;     // venue proxy — sends/cancels on the wire
    RiskPipeline& risk_;        // pre-trade risk check chain
    RiskContext&  risk_ctx_;    // mutable risk context (positions, limits)

    // -----------------------------------------------------------------
    // Owned state
    // -----------------------------------------------------------------
    OrderMap                 order_map_;      // ClOrdId → IOrder* lookup
    PendingQueue             pending_queue_;  // orders in PendingAck, for timeout
    ExecutionReportHandler   exec_handler_;   // processes inbound exec reports

    // Monotonically increasing ClOrdId generator.
    // Starts at 1 — ClOrdId 0 is reserved as the "invalid/null" sentinel.
    std::atomic<ClOrdId>     next_id_;

    // Simple counters for telemetry/monitoring.
    uint64_t total_submitted_ = 0;
    uint64_t total_rejected_  = 0;
};

// AGENT: done
