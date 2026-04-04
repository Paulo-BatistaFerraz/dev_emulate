// ============================================================================
// oms/state_machine.cpp
// ============================================================================
//
// StateMachine: the single source of truth for legal order lifecycle transitions.
//
// WHY THIS FILE EXISTS
// --------------------
// Every trading system that touches a venue must agree with the exchange on
// the legal sequence of order states. If your internal model diverges from the
// exchange's model, you will mishandle execution reports: you might apply fills
// to orders that are already cancelled, try to cancel orders that are already
// filled, or fail to detect corrupted order state caused by network anomalies.
//
// This file encodes the FIX 4.2/4.4 order state machine as a pure transition
// table. It has two responsibilities and nothing else:
//   1. validate(from, to) — return true iff the transition is legal.
//   2. toString(state)   — human-readable label for logging/debugging.
//
// FIX PROTOCOL BACKGROUND
// -----------------------
// In FIX, an order's lifecycle is tracked via the OrdStatus field (tag 39).
// The exchange communicates state changes back to us via ExecutionReport (8)
// messages that carry an ExecType (tag 150) and a new OrdStatus (tag 39).
//
// The mapping we care about:
//
//   ExecType = 0 (New)           → OrdStatus = 0 (New)        → our Acked
//   ExecType = 1 (PartialFill)   → OrdStatus = 1 (PartialFill)→ our PartialFill
//   ExecType = 2 (Fill)          → OrdStatus = 2 (Filled)     → our Filled
//   ExecType = 4 (Cancelled)     → OrdStatus = 4 (Cancelled)  → our Cancelled
//   ExecType = 5 (Replaced)      → OrdStatus = 0 (New)        → our Acked
//   ExecType = 8 (Rejected)      → OrdStatus = 8 (Rejected)   → our Rejected
//   ExecType = C (Expired)       → OrdStatus = 4 (Cancelled)  → our Cancelled
//
// We use our own OrderState enum (defined in i_order.hpp) rather than raw FIX
// tags. The mapping lives in execution_report.cpp.
//
// OUR STATE DEFINITIONS
// ---------------------
//
//   New           — Order object created in memory, not yet submitted to venue.
//                   The order has a ClOrdId assigned by us but the exchange has
//                   never seen it.
//
//   PendingAck    — We have serialised the order and handed it to ISession::send().
//                   The bytes are in the kernel's send buffer or in flight on the
//                   wire. The exchange has not confirmed receipt yet.
//                   In FIX terms: "Pending New" (OrdStatus = A).
//
//   Acked         — The exchange sent back ExecType=New, confirming the order is
//                   live on its book. In FIX terms: OrdStatus = New (0).
//                   From here the order can receive fills, be cancelled, or be
//                   replaced.
//
//   PartialFill   — One or more partial fills arrived. qty_filled < qty_total.
//                   In FIX terms: OrdStatus = Partially Filled (1).
//                   The order is still live — more fills (or a cancel) can arrive.
//
//   Filled        — The order is completely executed. qty_filled == qty_total.
//                   This is a terminal state; no further transitions are valid.
//
//   PendingCancel — We sent a cancel request (via ISession::cancel()) but the
//                   exchange has not confirmed it yet.
//                   In FIX: OrdStatus = Pending Cancel (6).
//                   IMPORTANT: in this state a Fill can still arrive! The cancel
//                   and the fill may cross in flight. We must handle both.
//
//   Cancelled     — Exchange confirmed the cancel. Terminal state.
//                   In FIX: OrdStatus = Canceled (4).
//
//   Rejected      — Exchange rejected the order (bad symbol, limit violation,
//                   etc.). Terminal state. In FIX: OrdStatus = Rejected (8).
//
// TERMINAL STATES
// ---------------
// Filled, Cancelled, and Rejected are terminal. Once an order reaches any of
// these, no further state change is valid. The OMS should remove the order from
// its active book shortly after reaching a terminal state (after the strategy
// has been notified).
//
// RACE CONDITIONS IN PRODUCTION
// ------------------------------
// The most dangerous race is PendingCancel → Filled. Our cancel request is
// in flight; simultaneously the exchange matches our order. The exchange will
// send us a Fill execution report BEFORE the cancel acknowledgement (because
// the order was matched first). We must accept the Filled transition from
// PendingCancel, not reject it as illegal.
//
// A similar race: PartialFill orders can receive multiple fill reports before
// we request a cancel. We may already have sent the cancel by the time the last
// fill report arrives. Again, PendingCancel → Filled must be legal.
//
// DEV-001 SEED BUG
// ----------------
// The transitions PendingAck → PendingCancel and PendingAck → Cancelled are
// intentionally absent from validate(). In production this would cause cancel-
// replace requests that arrive before the exchange acks the original order to
// be silently dropped.
//
// See the comment directly above validate() for the intern ticket.
//
// ============================================================================

#include "state_machine.hpp"

// ============================================================================
// Encode all legal transitions as a flat switch.
//
// Alternatives considered:
//
//   (a) bool table[NUM_STATES][NUM_STATES] — simple, O(1) lookup, easy to read.
//       Chosen by many HFT shops. Downside: 8×8 = 64 entries, most false.
//       Harder to see which transitions are intentionally missing.
//
//   (b) std::set<std::pair<OrderState,OrderState>> — flexible, terrible cache
//       locality. Rejected.
//
//   (c) switch/case as implemented here — the compiler turns this into a jump
//       table or a series of cmps. The code is self-documenting: every legal
//       transition is a visible `case` label. Missing transitions are obviously
//       absent. Easy for an intern to spot what's missing (hint: look at
//       PendingAck's cases).
//
// The function is noexcept. It must not throw. The OMS hot path calls this on
// every execution report arrival.
// ============================================================================

// INTERN: DEV-001 — cancel-replace on PENDING_NEW orders gets rejected here. Why?
// A cancel-replace can arrive before the exchange acks the original send.
// That transition is missing. Find it, add it, make the test pass.
bool StateMachine::validate(OrderState from, OrderState to) noexcept
{
    // Each outer case represents the current ("from") state.
    // Each inner case lists every valid destination ("to") state.
    // Any combination not listed here returns false.
    switch (from) {

    // -------------------------------------------------------------------------
    // New — order created in memory, not yet sent to venue.
    // The only legal next step is to submit it, which puts it into PendingAck.
    // You cannot fill, cancel, or reject an order that has never been sent.
    // -------------------------------------------------------------------------
    case OrderState::New:
        switch (to) {
        case OrderState::PendingAck:  return true;   // normal submit path
        default:                      return false;
        }

    // -------------------------------------------------------------------------
    // PendingAck — bytes are on the wire; waiting for exchange acknowledgement.
    //
    // Legal exits:
    //   → Acked    : exchange accepted the order onto its book.
    //   → Rejected : exchange refused the order (bad params, limits, etc.).
    //
    // INTENTIONALLY MISSING (DEV-001):
    //   → PendingCancel : cancel-replace sent before ack arrived.
    //   → Cancelled     : cancel confirm arrived before ack (extremely rare but
    //                     possible on some venues that send Cancel-on-Reject).
    //
    // The intern should add those two cases as part of DEV-001.
    // -------------------------------------------------------------------------
    case OrderState::PendingAck:
        switch (to) {
        case OrderState::Acked:       return true;   // exchange accepted → live
        case OrderState::Rejected:    return true;   // exchange refused
        case OrderState::PendingCancel: return true; // cancel the pending order before is is acked(ie. before the exchange acks the order)
        case OrderState::Cancelled: return true; // 
        // NOTE: PendingAck → PendingCancel is intentionally absent — DEV-001
        // NOTE: PendingAck → Cancelled    is intentionally absent — DEV-001
        default:                      return false;
        }

    // -------------------------------------------------------------------------
    // Acked — order is live on the exchange book.
    //
    // This is the most active state. Three things can happen:
    //   → PartialFill   : some quantity executed, order remains open.
    //   → Filled        : full quantity executed in one shot (sweeping the book).
    //   → PendingCancel : we sent a cancel request; awaiting confirmation.
    // -------------------------------------------------------------------------
    case OrderState::Acked:
        switch (to) {
        case OrderState::PartialFill:   return true;  // partial execution
        case OrderState::Filled:        return true;  // full execution in one shot
        case OrderState::PendingCancel: return true;  // cancel request sent
        default:                        return false;
        }

    // -------------------------------------------------------------------------
    // PartialFill — partially executed, order still live on exchange book.
    //
    //   → Filled        : remaining quantity executed, order done.
    //   → PendingCancel : cancel request sent on partially-filled order.
    //
    // Note: PartialFill → PartialFill is intentionally omitted because each
    // fill report that doesn't complete the order keeps state as PartialFill —
    // that's a self-transition and is handled by the caller (execution_report.cpp)
    // which simply does not call validate() for self-transitions on fills.
    // If you want to permit explicit PartialFill→PartialFill here you may add it;
    // it has no negative effect and makes the intent explicit.
    // -------------------------------------------------------------------------
    case OrderState::PartialFill:
        switch (to) {
        case OrderState::Filled:        return true;  // remainder executed
        case OrderState::PendingCancel: return true;  // cancel on partial fill
        default:                        return false;
        }

    // -------------------------------------------------------------------------
    // PendingCancel — cancel request in flight; exchange has not confirmed yet.
    //
    //   → Cancelled : exchange confirmed the cancel. Clean terminal exit.
    //   → Filled    : RACE CONDITION — our cancel and a fill crossed in flight.
    //                 The exchange matched the order before it saw our cancel.
    //                 We must accept this. The fill report arrives first; the
    //                 cancel confirm is discarded (or arrives as "too late").
    //
    // If we rejected PendingCancel → Filled we would log a spurious WARN on
    // every cancel that races a fill — very common in volatile markets.
    // -------------------------------------------------------------------------
    case OrderState::PendingCancel:
        switch (to) {
        case OrderState::Cancelled: return true;  // clean cancel confirm
        case OrderState::Filled:    return true;  // fill beat the cancel
        default:                    return false;
        }

    // -------------------------------------------------------------------------
    // Terminal states — no further transitions permitted.
    // Once an order is in any terminal state, the exchange will never send
    // another execution report referencing it (by design). If we receive one,
    // it is either a replay, a bug, or a venue firmware quirk that we handle
    // by logging a WARN in execution_report.cpp.
    // -------------------------------------------------------------------------
    case OrderState::Filled:
        return false;   // terminal — fully executed, nothing left to do

    case OrderState::Cancelled:
        return false;   // terminal — confirmed cancel

    case OrderState::Rejected:
        return false;   // terminal — exchange refused

    // -------------------------------------------------------------------------
    // Defensive default: if a new enum value is added to OrderState and this
    // switch is not updated, the compiler will warn (with -Wswitch) and we will
    // return false, which is the safe conservative choice.
    // -------------------------------------------------------------------------
    default:
        return false;
    }
}

// ============================================================================
// toString() — returns a human-readable label for each OrderState.
//
// Used in:
//   - WARN log lines in execution_report.cpp:
//       "illegal transition %s -> %s for order %llu"
//   - Debug dump utilities
//   - Unit test output
//
// We return const char* (string literal) rather than std::string to avoid
// any allocation on the hot path. String literals have static storage duration
// and are safe to return from noexcept functions.
//
// The returned pointer is valid for the lifetime of the process. Callers must
// not free() it.
// ============================================================================
const char* StateMachine::toString(OrderState state) noexcept
{
    switch (state) {
    case OrderState::New:           return "New";
    case OrderState::PendingAck:    return "PendingAck";
    case OrderState::Acked:         return "Acked";
    case OrderState::PartialFill:   return "PartialFill";
    case OrderState::Filled:        return "Filled";
    case OrderState::PendingCancel: return "PendingCancel";
    case OrderState::Cancelled:     return "Cancelled";
    case OrderState::Rejected:      return "Rejected";
    default:                        return "Unknown";
    }
}

// ============================================================================
// DESIGN NOTES: why not a table?
// ============================================================================
//
// A 2D bool array would look like this:
//
//     // Rows = from-state, Cols = to-state
//     // N=New PA=PendingAck A=Acked PF=PartialFill F=Filled PC=PendingCancel C=Cancelled R=Rejected
//     //                  N      PA     A      PF     F      PC     C      R
//     bool table[8][8] = {
//     /* New          */ {false, true,  false, false, false, false, false, false},
//     /* PendingAck   */ {false, false, true,  false, false, false, false, true },
//     /* Acked        */ {false, false, false, true,  true,  true,  false, false},
//     /* PartialFill  */ {false, false, false, false, true,  true,  false, false},
//     /* Filled       */ {false, false, false, false, false, false, false, false},
//     /* PendingCancel*/ {false, false, false, false, true,  false, true,  false},
//     /* Cancelled    */ {false, false, false, false, false, false, false, false},
//     /* Rejected     */ {false, false, false, false, false, false, false, false},
//     };
//
// That table is correct for the CURRENT set of transitions, but:
//   - Adding enum values requires updating both the table and the enum, which
//     are in separate files. Easy to miss one.
//   - The table format makes the DEV-001 missing transitions easy to overlook
//     (a false in a sea of falses is invisible).
//   - A switch/case with explicit labels makes missing cases compile-time
//     visible when -Wswitch-enum is enabled.
//
// In production code, the table approach wins if you measure a hot-path
// bottleneck here (cache-line, branch prediction). For order lifecycle
// transitions (microsecond timescales, not nanosecond), clarity wins.
//
// ============================================================================
//
// TESTING CHECKLIST (for whoever writes the unit tests)
// -------------------------------------------------------
// Green path:
//   [ ] New → PendingAck
//   [ ] PendingAck → Acked
//   [ ] PendingAck → Rejected
//   [ ] Acked → PartialFill
//   [ ] Acked → Filled
//   [ ] Acked → PendingCancel
//   [ ] PartialFill → Filled
//   [ ] PartialFill → PendingCancel
//   [ ] PendingCancel → Cancelled
//   [ ] PendingCancel → Filled   (race condition path — must be green)
//
// Red path (must all return false):
//   [ ] New → Filled             (can't fill what was never sent)
//   [ ] New → Cancelled          (can't cancel what was never sent)
//   [ ] PendingAck → PendingCancel  (DEV-001: this should be RED until fixed)
//   [ ] PendingAck → Cancelled      (DEV-001: this should be RED until fixed)
//   [ ] Filled → anything
//   [ ] Cancelled → anything
//   [ ] Rejected → anything
//   [ ] PendingCancel → Acked    (can't un-cancel)
//   [ ] PendingCancel → PartialFill (stale fill after cancel — debatable; we
//                                    choose false to flag as suspicious)
//
// ============================================================================

// AGENT: done
