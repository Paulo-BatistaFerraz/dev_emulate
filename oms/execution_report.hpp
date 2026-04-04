#pragma once
// ============================================================================
// oms/execution_report.hpp
// ============================================================================
//
// ExecutionReport: the inbound message type that conveys all order lifecycle
// events from the exchange to our OMS.
//
// In FIX protocol, execution reports (MsgType=8) are the primary mechanism
// by which the exchange communicates the result of every order action:
//   - New order accepted (ack)
//   - New order rejected
//   - Partial fill
//   - Full fill
//   - Cancel confirmed
//   - Cancel-replace confirmed
//   - Expired (IOC/FOK/Day orders killed by the exchange)
//
// This header defines:
//   1. ExecType enum — mirrors FIX tag 150 values we care about.
//   2. ExecutionReport struct — the normalised inbound message.
//   3. ExecutionReportHandler class — processes reports and updates order state.
//
// DESIGN: WHY A SINGLE onReport() METHOD?
// ----------------------------------------
// The original stub had separate methods: onAck(), onFill(), onCancel(),
// onReject(). That works but has two problems:
//
//   (a) The session decoder must switch on ExecType and call the right method.
//       Now the decoder switches AND the handler switches — two switch statements
//       for one message. Fragile: adding a new ExecType requires updating both.
//
//   (b) It hides the ExecType from the handler, making it impossible to log
//       the full FIX message semantics (e.g., "Replaced" vs "Cancelled").
//
// The new design: the decoder creates an ExecutionReport (cheap struct copy)
// and calls onReport() once. The handler owns all logic. The decoder is thin.
//
// FILL CALLBACK
// -------------
// The FillCallback fires when ExecType is PartialFill or Fill. It notifies
// the strategy layer of an execution. The callback is a plain function pointer
// for zero-overhead dispatch on the hot path. No std::function, no lambda
// capture overhead.
//
// ============================================================================

#include "../interfaces/i_order.hpp"
#include "order_map.hpp"

// ============================================================================
// ExecType — normalised execution report type.
//
// Mirrors FIX tag 150 (ExecType). We only define the values we handle.
// Unknown values from the wire are mapped to ExecType::Unknown and logged.
//
// FIX 4.2/4.4 tag 150 reference:
//   '0' = New
//   '1' = PartialFill
//   '2' = Fill
//   '4' = Cancelled
//   '5' = Replaced
//   '8' = Rejected
//   'C' = Expired
// ============================================================================
enum class ExecType : uint8_t {
    New,          // FIX '0' — order accepted, now live on book
    PartialFill,  // FIX '1' — partial execution, order still live
    Fill,         // FIX '2' — full execution, order done
    Cancelled,    // FIX '4' — cancel confirmed
    Replaced,     // FIX '5' — cancel-replace confirmed, order live with new params
    Rejected,     // FIX '8' — exchange rejected the order
    Expired,      // FIX 'C' — exchange expired the order (IOC/Day kill)
    Unknown       // anything else — logged and ignored
};

// ============================================================================
// ExecutionReport — the normalised inbound execution message.
//
// Created by the session decoder (e.g., NasdaqOuchSession, NyseFIXSession)
// and passed to ExecutionReportHandler::onReport().
//
// Fields:
//   cl_ord_id  : our ClOrdId (FIX tag 11). Identifies the order in our map.
//   exec_type  : what happened (see ExecType enum above).
//   last_qty   : quantity executed in THIS report (FIX tag 32, LastQty).
//                0 if no execution (e.g., for New or Cancelled reports).
//   last_px    : execution price for THIS report (FIX tag 31, LastPx).
//                0.0 if no execution.
//   cum_qty    : total cumulative quantity filled (FIX tag 14, CumQty).
//                Used as a cross-check against our internal filled_qty_.
//   leaves_qty : quantity remaining unfilled (FIX tag 151, LeavesQty).
//                Also a cross-check.
//
// We intentionally keep this struct small. Do not add string fields here —
// use a separate struct for human-readable reject text if needed.
// ============================================================================
struct ExecutionReport {
    ClOrdId  cl_ord_id  = 0;
    ExecType exec_type  = ExecType::Unknown;
    uint32_t last_qty   = 0;     // quantity in THIS fill report
    double   last_px    = 0.0;   // price  in THIS fill report
    uint32_t cum_qty    = 0;     // cumulative qty (cross-check)
    uint32_t leaves_qty = 0;     // remaining qty  (cross-check)
};

// ============================================================================
// ExecutionReportHandler
// ============================================================================
//
// Processes inbound execution reports and drives order state transitions.
//
// Responsibilities:
//   1. Look up the order by ClOrdId in the OrderMap.
//   2. Map ExecType → target OrderState.
//   3. Validate the transition via StateMachine::validate().
//   4. Update the order's state (and fill data if applicable).
//   5. Fire the FillCallback if the report contains an execution.
//
// The handler is owned by OMS and is not shared. It holds a reference to the
// OrderMap — the OMS owns the map and guarantees it outlives the handler.
//
// THREAD SAFETY: onReport() is called from the session callback thread (network
// receive path). The OMS must ensure this doesn't race with order submission.
// In this design, the OMS is single-threaded and processes callbacks inline.
// ============================================================================
class ExecutionReportHandler {
public:
    // FillCallback fires when a fill (partial or full) arrives.
    //
    // symbol  : the order's symbol (from the order object, not the fix message)
    // qty     : quantity filled in THIS report (last_qty)
    // price   : fill price for this report (last_px)
    // ctx     : opaque pointer passed through to the caller (strategy context)
    //
    // The callback must be noexcept. If it throws, the OMS state is undefined.
    using FillCallback = void(*)(Symbol symbol, uint32_t qty, double price, void* ctx);

    // -------------------------------------------------------------------------
    // Constructor
    //
    // order_map : reference to the OMS's order lookup map.
    // on_fill   : callback invoked when a fill arrives. May be nullptr if the
    //             caller doesn't need fill notifications (e.g., in tests).
    // ctx       : opaque context pointer forwarded to on_fill.
    // -------------------------------------------------------------------------
    ExecutionReportHandler(OrderMap& order_map,
                           FillCallback on_fill = nullptr,
                           void* ctx = nullptr)
        : map_(order_map), on_fill_(on_fill), ctx_(ctx) {}

    // -------------------------------------------------------------------------
    // setCallback() — update the fill callback without reconstructing the handler.
    //
    // Called by OMS::setFillCallback(). ExecutionReportHandler holds a reference
    // member (map_) which makes copy/move assignment deleted. Instead of
    // reconstructing the whole handler, just update the two mutable fields.
    // -------------------------------------------------------------------------
    void setCallback(FillCallback cb, void* ctx) noexcept { on_fill_ = cb; ctx_ = ctx; }

    // -------------------------------------------------------------------------
    // onReport() — process one inbound execution report.
    //
    // Called by the session decoder after deserialising an execution report
    // message from the venue's wire format.
    //
    // Error handling (no exceptions):
    //   - Unknown ClOrdId       → WARN to stderr, return.
    //   - Unknown ExecType      → WARN to stderr, return.
    //   - Invalid state transition → WARN to stderr, return (order unchanged).
    //   - cast failure           → WARN to stderr, return (state still set).
    // -------------------------------------------------------------------------
    void onReport(const ExecutionReport& rpt) noexcept;

    // -------------------------------------------------------------------------
    // Legacy helpers — kept for backward compatibility with existing call sites.
    // These delegate to onReport() with a synthesised ExecutionReport.
    // -------------------------------------------------------------------------
    void onAck   (ClOrdId id) noexcept;
    void onFill  (ClOrdId id, uint32_t qty, double price) noexcept;
    void onCancel(ClOrdId id) noexcept;
    void onReject(ClOrdId id, char reason) noexcept;

private:
    OrderMap&    map_;       // reference to OMS order book
    FillCallback on_fill_;   // strategy fill notification callback (may be nullptr)
    void*        ctx_;       // opaque context forwarded to on_fill_

    // Map an ExecType to the target OrderState.
    // Returns Rejected as a sentinel for unknown ExecTypes (handled in onReport).
    static OrderState execTypeToState(ExecType et) noexcept;
};

// AGENT: done
