// ============================================================================
// oms/execution_report.cpp
// ============================================================================
//
// ExecutionReportHandler implementation.
//
// This is where inbound messages from the exchange are translated into state
// changes on our order objects. It sits at the boundary between the network
// layer (session) and the order management layer (OMS).
//
// FIX EXECUTION REPORT SEMANTICS — DETAILED REFERENCE
// =====================================================
//
// An execution report (FIX MsgType=8) is the exchange's reply to:
//   1. A new order submission     (35=D, New Order Single)
//   2. A cancel request           (35=F, Order Cancel Request)
//   3. A cancel-replace request   (35=G, Order Cancel/Replace Request)
//
// It is also sent unsolicited for:
//   4. A fill/partial fill        (matching engine matched the order)
//   5. An order expiry            (IOC/FOK/Day order not filled by deadline)
//
// KEY FIX FIELDS WE USE
// ----------------------
//
//   Tag 11  ClOrdId    — OUR identifier for the order. We assign this.
//                        The exchange echoes it back so we can look up the
//                        order in our map. This is the PRIMARY lookup key.
//
//   Tag 37  OrderId    — The EXCHANGE's internal identifier for the order.
//                        We don't use this for lookup (we use our ClOrdId).
//                        Useful for debugging or reconciliation.
//
//   Tag 39  OrdStatus  — The order's current status on the exchange.
//                        Example values: 0=New, 1=PFill, 2=Filled, 4=Cancelled.
//                        Note: OrdStatus != ExecType. OrdStatus is the CURRENT
//                        state; ExecType is what HAPPENED to get there.
//
//   Tag 150 ExecType   — What event triggered this report:
//                        '0'=New, '1'=PartialFill, '2'=Fill, '4'=Cancelled,
//                        '5'=Replaced, '8'=Rejected, 'C'=Expired.
//                        We use ExecType as our primary dispatch key because
//                        it's more specific than OrdStatus.
//
//   Tag 31  LastPx     — Price of the LAST fill in this report.
//                        Present and meaningful only when ExecType=1 or 2.
//
//   Tag 32  LastQty    — Quantity of the LAST fill in this report.
//                        Present and meaningful only when ExecType=1 or 2.
//
//   Tag 14  CumQty     — Total quantity filled across all previous reports plus
//                        this one. We use this as a cross-check against our
//                        internal filled_qty_. If they diverge, we have missed
//                        a fill report (gap in the execution stream).
//
//   Tag 151 LeavesQty  — Quantity remaining after this report. Cross-check
//                        against our remainingQty(). Should equal
//                        qty - CumQty.
//
// EXECUTION REPORT HANDLING ARCHITECTURE
// ----------------------------------------
//
//   Session decoder (OUCH/FIX/BOE parser)
//        │
//        │  normalises wire format → ExecutionReport struct
//        ▼
//   ExecutionReportHandler::onReport()
//        │
//        ├─ look up IOrder* in OrderMap by cl_ord_id
//        │
//        ├─ map ExecType → target OrderState (execTypeToState)
//        │
//        ├─ validate transition: StateMachine::validate(current, target)
//        │
//        ├─ dynamic_cast to concrete type (MarketOrder* or LimitOrder*)
//        │
//        ├─ setState(target) — update lifecycle state
//        │
//        └─ if fill: addFill(qty, price), fire FillCallback
//
// WHY dynamic_cast?
// -----------------
// The OrderMap holds IOrder* (polymorphic base). To call type-specific methods
// like addFill(), we must cast to the concrete type. We use dynamic_cast with
// a null-check rather than static_cast because:
//
//   (a) We cannot trust that the correct type was stored — bugs happen.
//   (b) dynamic_cast is safe; static_cast with a wrong type is UB.
//   (c) The performance cost is irrelevant here: execution reports are rare
//       events (one per fill) compared to market data (millions per second).
//
// Alternative: add addFill() to IOrder. We chose not to because:
//   - Not all IOrder subtypes have fills (e.g., a hypothetical RouteOrder).
//   - Adding fill-specific methods to the base interface violates ISP
//     (Interface Segregation Principle).
//   - The dynamic_cast is explicit about the type requirement.
//
// ============================================================================

#include "execution_report.hpp"
#include "state_machine.hpp"
#include "orders/market_order.hpp"
#include "orders/limit_order.hpp"

#include <cstdio>     // fprintf, stderr

// ============================================================================
// execTypeToState() — private helper
//
// Maps ExecType (from the wire) to the target OrderState we want to transition
// the order into.
//
// This mapping reflects the FIX specification:
//
//   ExecType::New       → Acked
//       Exchange confirmed the order is live. FIX OrdStatus=0 (New).
//       We call this "Acked" to distinguish from our internal "New" (pre-send).
//
//   ExecType::PartialFill → PartialFill
//       Some quantity executed, order remains on book.
//       FIX OrdStatus=1.
//
//   ExecType::Fill      → Filled
//       Full quantity executed. Order is done. FIX OrdStatus=2.
//
//   ExecType::Cancelled → Cancelled
//       Cancel confirmed by exchange. FIX OrdStatus=4.
//
//   ExecType::Replaced  → Acked
//       Cancel-replace confirmed. The order is now live again with new params.
//       FIX OrdStatus=0 after replace. We use Acked to mean "live on book".
//
//   ExecType::Rejected  → Rejected
//       Exchange refused the order. Terminal. FIX OrdStatus=8.
//
//   ExecType::Expired   → Cancelled
//       Exchange expired the order (IOC missed, Day order at EOD, etc.).
//       We map Expired → Cancelled because both are "no longer live, by the
//       exchange's decision". The order is terminal. FIX OrdStatus=4.
//
//   ExecType::Unknown   → Rejected (used as sentinel "unhandled")
//       Caller checks for this and logs a warning before using the value.
// ============================================================================
OrderState ExecutionReportHandler::execTypeToState(ExecType et) noexcept
{
    switch (et) {
    case ExecType::New:         return OrderState::Acked;
    case ExecType::PartialFill: return OrderState::PartialFill;
    case ExecType::Fill:        return OrderState::Filled;
    case ExecType::Cancelled:   return OrderState::Cancelled;
    case ExecType::Replaced:    return OrderState::Acked;    // back to live post-replace
    case ExecType::Rejected:    return OrderState::Rejected;
    case ExecType::Expired:     return OrderState::Cancelled; // expired = terminal, same as cancel
    case ExecType::Unknown:     return OrderState::Rejected;  // sentinel — caller checks Unknown first
    default:                    return OrderState::Rejected;  // defensive
    }
}

// ============================================================================
// onReport() — main execution report processing method.
//
// Called once per inbound execution report message from the exchange.
// Drives state transitions, fill accounting, and fill callbacks.
//
// Error policy: no exceptions. On any error, emit WARN to stderr and return.
// The order's state is NOT modified if any step fails. This ensures we never
// leave an order in a partially updated state.
// ============================================================================
void ExecutionReportHandler::onReport(const ExecutionReport& rpt) noexcept
{
    // ------------------------------------------------------------------
    // Step 1: Look up the order by ClOrdId.
    //
    // If we receive a report for an ID we don't know, it could mean:
    //   (a) We already removed the order from the map (terminal state cleanup).
    //   (b) A duplicate report from the exchange (some venues resend on reconnect).
    //   (c) A corrupt/spoofed message.
    //   (d) A bug in our order submission that failed to insert into the map.
    //
    // In all cases, log and return. We cannot safely process a report for an
    // order we can't find.
    // ------------------------------------------------------------------
    IOrder* order = map_.find(rpt.cl_ord_id);
    if (order == nullptr) {
        // Use %llu for uint64_t (ClOrdId) — portable across MSVC and GCC.
        std::fprintf(stderr,
            "WARN: ExecutionReport for unknown order %llu\n",
            static_cast<unsigned long long>(rpt.cl_ord_id));
        return;
    }

    // ------------------------------------------------------------------
    // Step 2: Handle unknown ExecType before we try to map it.
    //
    // If the session decoder received a wire value it doesn't recognise,
    // it should set exec_type = ExecType::Unknown. We log and bail out
    // rather than applying an incorrect state transition.
    //
    // Note: ExecType::Unknown maps to OrderState::Rejected in execTypeToState(),
    // but we check Unknown explicitly here so the WARN message is more
    // informative ("unknown exec type" vs "illegal transition New → Rejected").
    // ------------------------------------------------------------------
    if (rpt.exec_type == ExecType::Unknown) {
        std::fprintf(stderr,
            "WARN: ExecutionReport with Unknown exec_type for order %llu\n",
            static_cast<unsigned long long>(rpt.cl_ord_id));
        return;
    }

    // ------------------------------------------------------------------
    // Step 3: Map ExecType → target OrderState.
    // ------------------------------------------------------------------
    const OrderState current_state = order->state();
    const OrderState target_state  = execTypeToState(rpt.exec_type);

    // ------------------------------------------------------------------
    // Step 4: Validate the state transition.
    //
    // StateMachine::validate() encodes all legal transitions. If it returns
    // false, this report would push the order into an illegal state — we must
    // not apply it. This can happen legitimately when:
    //
    //   (a) A fill report arrives after the order is already in Filled state
    //       (duplicate fill report from venue on reconnect).
    //   (b) A stale cancel confirm arrives after the order already filled
    //       (PendingCancel → Cancelled is legal, but if it somehow already
    //       transitioned to Filled first due to a race, we'd see Filled → Cancelled
    //       which is illegal).
    //   (c) A bug in our state machine.
    //
    // Special case: PartialFill → PartialFill is a "self-transition".
    // StateMachine::validate() does NOT include it (to keep the table clean —
    // a self-transition means nothing changed). We handle it by checking if
    // from == to and allowing it only for PartialFill (ongoing partial fills).
    // ------------------------------------------------------------------
    if (current_state == target_state && target_state == OrderState::PartialFill) {
        // Self-transition for PartialFill is legal — the order received another
        // partial fill but still has remaining quantity. Fall through to fill logic.
    }
    else if (!StateMachine::validate(current_state, target_state)) {
        std::fprintf(stderr,
            "WARN: illegal transition %s -> %s for order %llu\n",
            StateMachine::toString(current_state),
            StateMachine::toString(target_state),
            static_cast<unsigned long long>(rpt.cl_ord_id));
        return;
    }

    // ------------------------------------------------------------------
    // Step 5: Apply the state transition.
    //
    // We dynamic_cast to the concrete order type to call setState().
    // If both casts fail (neither MarketOrder nor LimitOrder), we fall back
    // to... nothing safe, since IOrder has no setState(). In that case we
    // log a WARN and skip the state update. This should never happen in
    // production because the only concrete types are MarketOrder and LimitOrder.
    //
    // We do NOT call setState() through IOrder because:
    //   (a) setState() is not on the IOrder interface by design.
    //   (b) Adding it would expose mutation to all IOrder consumers (too broad).
    //   (c) The execution report handler is a specific collaborator that is
    //       expected to know about concrete types.
    // ------------------------------------------------------------------
    auto* market = dynamic_cast<MarketOrder*>(order);
    auto* limit  = dynamic_cast<LimitOrder*>(order);

    if (market != nullptr) {
        market->setState(target_state);
    } else if (limit != nullptr) {
        limit->setState(target_state);
    } else {
        // Unknown concrete type — cannot update state safely.
        // This indicates a programming error (new IOrder subtype not registered here).
        std::fprintf(stderr,
            "WARN: ExecutionReportHandler: unrecognised IOrder subtype for order %llu"
            " — setState() not called. Add the type to execution_report.cpp.\n",
            static_cast<unsigned long long>(rpt.cl_ord_id));
        // We do NOT return here — at minimum we should fire the fill callback if
        // this is a fill report, so the strategy knows execution occurred even if
        // we couldn't update our state model. But that risks a stale state being
        // queried later. Conservative choice: return.
        return;
    }

    // ------------------------------------------------------------------
    // Step 6: Handle fill data if this is a fill report.
    //
    // ExecType::PartialFill and ExecType::Fill both carry execution data:
    //   last_qty : quantity executed in THIS report
    //   last_px  : price executed in THIS report
    //
    // We call addFill() on the order to update:
    //   - filled_qty_     (cumulative quantity)
    //   - avg_fill_price_ (VWAP, recalculated incrementally)
    //
    // After adding the fill, we fire the FillCallback to notify the strategy
    // layer. The strategy needs this to:
    //   - Update its position tracking.
    //   - Decide whether to submit follow-up orders.
    //   - Record P&L.
    //
    // We fire the callback AFTER setState() to ensure the order's state is
    // already correct when the strategy queries it from within the callback.
    // ------------------------------------------------------------------
    const bool is_fill = (rpt.exec_type == ExecType::PartialFill
                       || rpt.exec_type == ExecType::Fill);

    if (is_fill && rpt.last_qty > 0) {
        if (market != nullptr) {
            market->addFill(rpt.last_qty, rpt.last_px);
        } else if (limit != nullptr) {
            limit->addFill(rpt.last_qty, rpt.last_px);
        }
        // Fire fill callback if registered.
        if (on_fill_ != nullptr) {
            on_fill_(order->symbol(), rpt.last_qty, rpt.last_px, ctx_);
        }
    }

    // ------------------------------------------------------------------
    // Step 7: Cross-check cumulative quantity (optional, log anomalies).
    //
    // If the exchange reports a cum_qty that disagrees with our internal
    // filled_qty_, we have missed a fill report somewhere. This can happen
    // after a reconnect if the session missed messages during the outage.
    //
    // We log the discrepancy but do NOT try to correct it here. Correction
    // should happen via an order status request (35=H, Order Status Request)
    // which triggers a full reconciliation report.
    // ------------------------------------------------------------------
    if (is_fill && rpt.cum_qty > 0) {
        uint32_t our_filled = 0;
        if (market != nullptr) {
            our_filled = market->filledQty();
        } else if (limit != nullptr) {
            our_filled = limit->filledQty();
        }
        if (our_filled != rpt.cum_qty) {
            std::fprintf(stderr,
                "WARN: fill discrepancy for order %llu: "
                "our filled_qty=%u, exchange CumQty=%u. "
                "Possible missed fill report. Send OrderStatusRequest to reconcile.\n",
                static_cast<unsigned long long>(rpt.cl_ord_id),
                our_filled,
                rpt.cum_qty);
        }
    }
}

// ============================================================================
// Legacy helpers — backward compat wrappers that delegate to onReport().
//
// These synthesise an ExecutionReport from individual parameters and call
// onReport(). This allows existing call sites (session decoder code written
// against the old interface) to continue working without modification.
//
// New code should call onReport() directly with a fully populated
// ExecutionReport struct. The legacy helpers will eventually be removed once
// all session decoders are updated.
// ============================================================================

void ExecutionReportHandler::onAck(ClOrdId id) noexcept
{
    ExecutionReport rpt;
    rpt.cl_ord_id = id;
    rpt.exec_type = ExecType::New;
    // No fill data for an ack.
    onReport(rpt);
}

void ExecutionReportHandler::onFill(ClOrdId id, uint32_t qty, double price) noexcept
{
    // We don't know whether this is a partial or full fill without knowing
    // the order's total qty. We use PartialFill here and let the state machine
    // decide: if the fill completes the order, the caller should use onReport()
    // with ExecType::Fill directly. This is a limitation of the legacy interface.
    //
    // Production note: prefer onReport() with a fully populated ExecutionReport.
    ExecutionReport rpt;
    rpt.cl_ord_id = id;
    rpt.exec_type = ExecType::PartialFill;
    rpt.last_qty  = qty;
    rpt.last_px   = price;
    rpt.cum_qty   = qty;  // we don't know cum_qty here — caller must use onReport() for accuracy
    onReport(rpt);
}

void ExecutionReportHandler::onCancel(ClOrdId id) noexcept
{
    ExecutionReport rpt;
    rpt.cl_ord_id = id;
    rpt.exec_type = ExecType::Cancelled;
    onReport(rpt);
}

void ExecutionReportHandler::onReject(ClOrdId id, char /*reason*/) noexcept
{
    // The reason char (FIX tag 58 or 103) is not used here — we log only the
    // transition. Future work: store the reason in the order for strategy
    // introspection. For now, reason is consumed by the session decoder's log.
    ExecutionReport rpt;
    rpt.cl_ord_id = id;
    rpt.exec_type = ExecType::Rejected;
    onReport(rpt);
}

// ============================================================================
// DESIGN NOTES: why not switch on ExecType in the session decoder?
// ============================================================================
//
// Older architectures put a switch(exec_type) in the session decoder:
//
//   switch (fix_exec_type) {
//   case '0': handler.onAck(cl_ord_id); break;
//   case '2': handler.onFill(cl_ord_id, last_qty, last_px); break;
//   ...
//   }
//
// That works but distributes the ExecType dispatch logic across two layers
// (decoder and handler). When a new ExecType is added (e.g., ExecType='G'
// for Trade Correction), you must update both files.
//
// The new design: the decoder simply builds an ExecutionReport struct and calls
// onReport(). ALL ExecType logic lives in execution_report.cpp. The decoder is
// a dumb struct builder; the handler is where the domain knowledge lives.
//
// This follows the "parser combinator" pattern: parse into a normalised AST,
// then interpret the AST separately. The session layer is the parser; the
// execution report handler is the interpreter.
//
// ============================================================================
//
// PRODUCTION GOTCHAS
// ------------------
//
// (1) DUPLICATE REPORTS ON RECONNECT
//     Many venues replay recent execution reports when you reconnect after a
//     session drop. You will receive "old" reports for orders that are already
//     in terminal state. StateMachine::validate() will return false for these
//     (e.g., Filled → Filled), and we'll emit WARN. This is expected behaviour.
//     Consider adding a "suppress_terminal_warns" flag if the WARNs are noisy.
//
// (2) SPLIT FILLS
//     A single market order sweeping multiple price levels generates multiple
//     partial fill reports in rapid succession. Each one must increment filled_qty_
//     correctly. Our addFill() is NOT idempotent — do NOT call it twice for the
//     same fill event. The exchange guarantees each fill report is unique within
//     a session. After reconnect, see (1).
//
// (3) CANCEL-REPLACE RACE
//     A cancel-replace request generates TWO reports:
//       (a) ExecType=Cancelled for the original order.
//       (b) ExecType=New for the replacement (same ClOrdId in OUCH; new ClOrdId
//           in FIX via OrigClOrdId chaining).
//     In FIX, the replacement gets a new ClOrdId. The session decoder must
//     update the OMS's ClOrdId mapping. This is handled in OMS::cancelReplace().
//
// (4) REJECT OF CANCEL REQUEST
//     A cancel request (35=F) can itself be rejected by the exchange if the order
//     is already gone (already filled or cancelled before cancel reached it).
//     FIX sends ExecType=8 (Rejected) with OrdStatus reflecting the current state.
//     We don't model this explicitly — the order's current state will already be
//     terminal, so any transition to Rejected will be "illegal" per our machine.
//     This is correct behaviour: we log a WARN and the order remains in its
//     terminal state.
//
// ============================================================================

// AGENT: done
