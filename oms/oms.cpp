// ============================================================================
// oms/oms.cpp
// ============================================================================
//
// OMS (Order Management System) — implementation.
//
// This file contains the core order lifecycle logic:
//   - submit()         : risk check → send → track
//   - cancel()         : find → validate → cancel
//   - cancelReplace()  : find → validate → replace
//   - onExecutionReport: delegate to handler
//   - sweepExpiredPending: timeout enforcement
//
// ARCHITECTURE OVERVIEW
// ----------------------
//
//   Strategy
//      │
//      │  submit(order)
//      ▼
//   OMS::submit()
//      │
//      ├─ RiskPipeline::run()  ──► Reject → return 0
//      │
//      ├─ OrderMap::insert()
//      ├─ PendingQueue::push()
//      ├─ order.execute(session_)   ← Command pattern: order sends itself
//      └─ return order.id()
//
//   Exchange/Network Thread
//      │
//      │  session fires callback with ExecutionReport
//      ▼
//   OMS::onExecutionReport()
//      │
//      └─ ExecutionReportHandler::onReport()
//            │
//            ├─ OrderMap::find()
//            ├─ StateMachine::validate()
//            ├─ order.setState()
//            └─ addFill() + FillCallback (if fill)
//
// OWNERSHIP MODEL
// ---------------
// The OMS does NOT own IOrder objects. The caller (typically the strategy or
// an order factory using PoolAllocator) owns them. The OMS holds raw pointers
// for fast lookup. The caller must ensure orders are kept alive until removed
// from the OMS via removeTerminal().
//
// NAMING CONVENTION FOR LOCAL VARIABLES
// --------------------------------------
// local_order  — IOrder* found via order_map_.find()
// local_limit  — LimitOrder* dynamic_cast result
// local_market — MarketOrder* dynamic_cast result
//
// ============================================================================

#include "oms.hpp"
#include "orders/market_order.hpp"
#include "orders/limit_order.hpp"
#include "state_machine.hpp"

#include <cstdio>   // fprintf, stderr

// ============================================================================
// submit()
// ============================================================================
//
// The critical path for order submission. Must be as fast as possible.
//
// Risk check is deliberately first: we never want to touch the network or
// the order map if the risk check fails. The risk pipeline is designed to be
// O(n) in the number of registered checks, each check is O(1). Total overhead
// is typically < 1 microsecond for 3-5 checks.
//
// We call order.execute(session_) AFTER inserting into the map. Why?
// Because execute() calls session_.send(), which may (in some implementations)
// trigger a synchronous callback — e.g., a stub session that immediately fires
// onAck(). If that callback calls onExecutionReport() → OrderMap::find() before
// we insert, we get a WARN. Insert first, then send. The brief window where the
// order is in the map but not yet sent is acceptable (it's in New state).
//
// Returns 0 if risk rejected. The caller should log the rejection reason via
// lastRejectionReason() if needed.
// ============================================================================
ClOrdId OMS::submit(IOrder& order) noexcept
{
    // ------------------------------------------------------------------
    // Step 1: Pre-trade risk check.
    //
    // The risk pipeline runs every registered IRiskCheck in sequence.
    // First non-Pass result short-circuits the chain.
    //
    // RiskResult::Pass     → proceed with submission
    // RiskResult::Reject   → order blocked, increment counter, return 0
    // RiskResult::HardStop → same as Reject, plus the kill switch should
    //                        be armed by the risk check itself. We treat
    //                        it the same as Reject at this level — the
    //                        KillSwitchCheck will block all future submits.
    // ------------------------------------------------------------------
    const RiskResult rr = risk_.run(order, risk_ctx_);
    if (rr != RiskResult::Pass) {
        ++total_rejected_;
        // Log the rejection with the reason from the pipeline.
        // risk_.lastFailure() returns the name of the blocking check.
        std::fprintf(stderr,
            "OMS: order %llu rejected by risk check '%s'\n",
            static_cast<unsigned long long>(order.id()),
            risk_.lastFailure() != nullptr ? risk_.lastFailure() : "unknown");
        return 0;
    }

    // ------------------------------------------------------------------
    // Step 2: Register the order in the map.
    //
    // This must happen before execute() in case the session fires a
    // synchronous callback during send (see architecture note above).
    // ------------------------------------------------------------------
    const ClOrdId id = order.id();
    order_map_.insert(id, &order);

    // ------------------------------------------------------------------
    // Step 3: Push onto the pending queue for timeout tracking.
    //
    // We use a stub timestamp of 0 here. In production, replace 0 with
    // TSCClock::now() or similar nanosecond-resolution clock.
    //
    // The PendingQueue is used by sweepExpiredPending() to detect orders
    // that never received an exchange ack within the configured timeout
    // window (default 500ms). Such orders are presumed lost and cancelled.
    // ------------------------------------------------------------------
    // TODO: pass real timestamp — pending_queue_.push(&order, tsc_clock_.now());
    pending_queue_.push(&order, 0);

    // ------------------------------------------------------------------
    // Step 4: Execute the order — serialise and send to venue.
    //
    // order.execute() is the Command pattern entry point:
    //   1. Transitions state from New → PendingAck.
    //   2. Calls session_.send(*this) — serialises to wire format and
    //      enqueues for transmission.
    //
    // After this call, the order is in PendingAck state and we are
    // waiting for the exchange to send back an ExecType=New ack.
    // ------------------------------------------------------------------
    order.execute(session_);

    // ------------------------------------------------------------------
    // Step 5: Increment submission counter and return.
    // ------------------------------------------------------------------
    ++total_submitted_;
    return id;
}

// ============================================================================
// cancel()
// ============================================================================
//
// Request cancellation of a live order.
//
// We verify the order is in a cancellable state before calling cancel().
// This is belt-and-suspenders: the order's own cancel() method also guards
// against invalid states. We check here so we can return false (and the
// caller can log a meaningful error) rather than silently ignoring the
// request.
//
// Cancellable states:
//   Acked       → PendingCancel (fully live, no fills yet)
//   PartialFill → PendingCancel (partially live)
//
// NOT cancellable:
//   New           → order was never sent (should not be in the map)
//   PendingAck    → not yet acked; cancel-before-ack creates sequence issues
//                   (see DEV-001 in state_machine.cpp)
//   PendingCancel → cancel already in flight
//   Filled        → terminal, nothing to cancel
//   Cancelled     → terminal, already done
//   Rejected      → terminal, exchange already refused
// ============================================================================
bool OMS::cancel(ClOrdId id) noexcept
{
    // ------------------------------------------------------------------
    // Step 1: Find the order.
    // ------------------------------------------------------------------
    IOrder* order = order_map_.find(id);
    if (order == nullptr) {
        std::fprintf(stderr,
            "OMS::cancel: order %llu not found in map\n",
            static_cast<unsigned long long>(id));
        return false;
    }

    // ------------------------------------------------------------------
    // Step 2: Verify the order is in a live, cancellable state.
    //
    // We use StateMachine::validate() as the authoritative check.
    // PendingCancel is the target state for a cancel operation.
    // ------------------------------------------------------------------
    const OrderState current = order->state();
    if (!StateMachine::validate(current, OrderState::PendingCancel)) {
        std::fprintf(stderr,
            "OMS::cancel: order %llu is in state %s — not cancellable\n",
            static_cast<unsigned long long>(id),
            StateMachine::toString(current));
        return false;
    }

    // ------------------------------------------------------------------
    // Step 3: Delegate to the order's cancel() method.
    //
    // The order's cancel() implementation will:
    //   (a) Set its internal state to PendingCancel.
    //   (b) Call session_.cancel(id) to send the cancel request to venue.
    //
    // We have already verified the state is valid, but the order's own
    // guard is still in place as a safety net (belt-and-suspenders).
    // ------------------------------------------------------------------
    order->cancel(session_);
    return true;
}

// ============================================================================
// cancelReplace()
// ============================================================================
//
// Send a cancel-replace (modify) request for an existing live limit order.
//
// A cancel-replace atomically replaces an order on the exchange book with new
// price and/or quantity parameters. On NASDAQ OUCH, this is the "Replace Order"
// message. On FIX, this is MsgType=G (Order Cancel/Replace Request).
//
// Restrictions:
//   - Only LimitOrder objects can be replaced. MarketOrder has no price to
//     replace, and in practice venues reject market order replace requests.
//   - The order must be Acked or PartialFill (live on the book).
//   - new_qty must be > filled_qty (can't replace to a qty already consumed).
//
// State transition:
//   After calling cancelReplace(), the order enters PendingCancel state.
//   When the exchange responds with ExecType=Replaced, onExecutionReport()
//   transitions the order to Acked and calls replace(new_qty, new_price)
//   to update the order's fields.
//
//   If the exchange responds with ExecType=Rejected (replace request refused),
//   the order returns to Acked (the original order is still live).
//   NOTE: we don't handle that case explicitly here — the execution report
//   handler will receive the reject and apply the transition. The OMS's cancel
//   request is speculative; the exchange is the authority.
//
// Returns false if:
//   - Order not found.
//   - Order is not a LimitOrder.
//   - Order is not in Acked or PartialFill state.
//   - new_qty <= current filled_qty (would over-commit a replace).
// ============================================================================
bool OMS::cancelReplace(ClOrdId  id,
                         double   new_price,
                         uint32_t new_qty) noexcept
{
    // ------------------------------------------------------------------
    // Step 1: Find the order.
    // ------------------------------------------------------------------
    IOrder* order = order_map_.find(id);
    if (order == nullptr) {
        std::fprintf(stderr,
            "OMS::cancelReplace: order %llu not found\n",
            static_cast<unsigned long long>(id));
        return false;
    }

    // ------------------------------------------------------------------
    // Step 2: Verify this is a LimitOrder.
    //
    // dynamic_cast to LimitOrder* will return nullptr if it's a MarketOrder
    // or any other type. We reject replace requests for non-limit orders.
    // ------------------------------------------------------------------
    auto* limit = dynamic_cast<LimitOrder*>(order);
    if (limit == nullptr) {
        std::fprintf(stderr,
            "OMS::cancelReplace: order %llu is not a LimitOrder — "
            "cancel-replace not supported for this order type\n",
            static_cast<unsigned long long>(id));
        return false;
    }

    // ------------------------------------------------------------------
    // Step 3: Verify the order is in a replaceable state.
    //
    // PendingCancel is the target state for cancel-replace (same as cancel).
    // StateMachine::validate() encodes the legal transitions.
    // ------------------------------------------------------------------
    const OrderState current = order->state();
    if (!StateMachine::validate(current, OrderState::PendingCancel)) {
        std::fprintf(stderr,
            "OMS::cancelReplace: order %llu in state %s — "
            "not replaceable from this state\n",
            static_cast<unsigned long long>(id),
            StateMachine::toString(current));
        return false;
    }

    // ------------------------------------------------------------------
    // Step 4: Validate the new quantity.
    //
    // The exchange will reject a replace request where new_qty <= filled_qty
    // (you can't shrink the order below what's already been executed).
    // We catch this early to avoid a wasteful round trip to the exchange.
    // ------------------------------------------------------------------
    if (new_qty <= limit->filledQty()) {
        std::fprintf(stderr,
            "OMS::cancelReplace: order %llu — new_qty %u <= filled_qty %u, "
            "exchange would reject this. Aborting replace.\n",
            static_cast<unsigned long long>(id),
            new_qty,
            limit->filledQty());
        return false;
    }

    // ------------------------------------------------------------------
    // Step 5: Transition state to PendingCancel.
    //
    // We set the state directly (setState) rather than calling cancel()
    // because cancel() would call session_.cancel() which sends a plain
    // cancel message — not a cancel-replace. We need the more specific
    // session_.cancelReplace() call below.
    // ------------------------------------------------------------------
    limit->setState(OrderState::PendingCancel);

    // ------------------------------------------------------------------
    // Step 6: Send the cancel-replace request to the venue.
    //
    // session_.cancelReplace() serialises and sends the appropriate wire
    // message (OUCH Replace Order, or FIX 35=G). The exchange will respond
    // with ExecType=Replaced (success) or ExecType=Rejected (failure).
    //
    // We also pre-emptively call limit->replace() to update the order fields.
    // This is slightly optimistic — we assume the replace succeeds. If the
    // exchange rejects it, the execution report handler will see an unexpected
    // state and log a WARN. A more conservative design would store the pending
    // new_price/new_qty and only apply them on ExecType=Replaced.
    //
    // Production note: use the conservative design in live trading systems.
    // The optimistic design here is intentional for the emulator/test context.
    // ------------------------------------------------------------------
    limit->replace(new_qty, new_price);
    session_.cancelReplace(id, new_price, new_qty);

    return true;
}

// ============================================================================
// onExecutionReport()
// ============================================================================
//
// Entry point for all inbound execution reports from the exchange.
//
// This is the simplest method in the OMS — it's a pure delegation to the
// ExecutionReportHandler. The reason for the indirection:
//   (a) The OMS owns the handler — callers should talk to the OMS, not the handler.
//   (b) In the future, the OMS can add pre/post processing around the delegation
//       (e.g., update risk context after a fill, fire strategy callbacks, etc.)
//       without changing the OMS's public interface.
// ============================================================================
void OMS::onExecutionReport(const ExecutionReport& rpt) noexcept
{
    exec_handler_.onReport(rpt);
}

// ============================================================================
// setFillCallback()
// ============================================================================
//
// Register the fill notification callback and its opaque context pointer.
//
// This must be called before the OMS begins processing execution reports if
// fill notifications are needed. The most natural place to call it is during
// OMS initialisation, right after constructing the OMS.
//
// The callback fires once per fill report received from the exchange. It is
// called synchronously from within onExecutionReport() / onReport(), so it
// runs on the same thread as onExecutionReport(). The callback must be fast
// and non-blocking.
//
// Implementation note: we reconstruct the ExecutionReportHandler with the
// callback. This is safe because the handler holds no long-lived state beyond
// the reference to order_map_ (which is unchanged). An alternative design is
// to provide a setter on ExecutionReportHandler directly.
// ============================================================================
void OMS::setFillCallback(ExecutionReportHandler::FillCallback cb, void* ctx) noexcept
{
    // Update callback in-place. ExecutionReportHandler has a reference member
    // (map_) which deletes copy/move assignment — use setCallback() instead.
    exec_handler_.setCallback(cb, ctx);
}

// ============================================================================
// sweepExpiredPending()
// ============================================================================
//
// Scan the PendingQueue for orders that have not been acknowledged within the
// configured timeout window (default 500ms from PendingQueue constructor).
//
// If an order times out in PendingAck state, something has gone wrong:
//   (a) The network link dropped after we sent but before the ack arrived.
//   (b) The exchange received the order but the ack message was lost.
//   (c) The exchange is overloaded and ack is delayed (unusual but possible).
//
// In any case, we attempt to cancel the order defensively. If the exchange
// did receive it (case b/c), the cancel will succeed. If it didn't (case a),
// the cancel will be rejected (no such order) but that's harmless.
//
// Returns the number of orders expired and cancel-requested in this sweep.
//
// Call this from the strategy heartbeat timer, typically every 100ms.
// Passing now_ns=0 (stub) means no orders will expire — useful for tests
// where timing is not relevant.
// ============================================================================
uint32_t OMS::sweepExpiredPending(uint64_t now_ns) noexcept
{
    uint32_t expired_count = 0;

    // Pop all expired orders from the pending queue. popExpired() returns
    // one at a time (front of the deque); call in a loop until nullptr.
    while (IOrder* expired = pending_queue_.popExpired(now_ns)) {
        std::fprintf(stderr,
            "OMS::sweepExpiredPending: order %llu timed out in PendingAck state. "
            "Sending defensive cancel.\n",
            static_cast<unsigned long long>(expired->id()));

        // Attempt a defensive cancel. This may fail if the order is already
        // in a terminal state (e.g., arrived fill just before the sweep),
        // which is fine — we just log the failed attempt and move on.
        if (!cancel(expired->id())) {
            std::fprintf(stderr,
                "OMS::sweepExpiredPending: defensive cancel for order %llu failed "
                "(may already be terminal).\n",
                static_cast<unsigned long long>(expired->id()));
        }
        ++expired_count;
    }
    return expired_count;
}

// ============================================================================
// removeTerminal()
// ============================================================================
//
// Remove a completed (terminal state) order from the order map.
//
// The OMS does not auto-remove terminal orders because the strategy may need
// to query the final state (e.g., to verify a fill price, or to confirm a
// cancel before submitting a replacement). The strategy calls this explicitly
// when it is done with the order object.
//
// IMPORTANT: after calling this, any previously obtained IOrder* pointers to
// the order become dangling if the order was allocated on the pool allocator and
// the pool reclaims the slot. Do not store IOrder* beyond the lifetime of the
// order.
//
// Only removes orders in terminal states (Filled, Cancelled, Rejected).
// Returns false if:
//   - Order not found.
//   - Order is NOT in a terminal state (still live — protect against accidental
//     removal of live orders which would cause the OMS to lose track of them).
// ============================================================================
bool OMS::removeTerminal(ClOrdId id) noexcept
{
    IOrder* order = order_map_.find(id);
    if (order == nullptr) {
        return false;
    }

    const OrderState st = order->state();
    if (st != OrderState::Filled
     && st != OrderState::Cancelled
     && st != OrderState::Rejected) {
        std::fprintf(stderr,
            "OMS::removeTerminal: order %llu is in state %s — "
            "not in a terminal state, refusing to remove.\n",
            static_cast<unsigned long long>(id),
            StateMachine::toString(st));
        return false;
    }

    order_map_.remove(id);
    return true;
}

// ============================================================================
// DESIGN NOTES: the OMS and the strategy event loop
// ============================================================================
//
// The recommended integration pattern is the single-threaded event loop in
// strategy/event_loop.hpp. It works as follows:
//
//   1. The session's receive handler pushes execution reports onto an MPSC queue
//      (or SPSC if there is exactly one session).
//
//   2. The event loop polls the queue alongside market data. When an execution
//      report is dequeued, it calls oms.onExecutionReport(rpt).
//
//   3. The strategy runs all order logic (submit, cancel, cancelReplace) from
//      within the event loop, on the same thread. No locking needed.
//
// This gives us:
//   - Single-threaded order state — no concurrent modification of OrderMap.
//   - Deterministic processing order (market data and order events are
//     interleaved in wall-clock arrival order).
//   - Easy unit testing (drive the event loop from a test fixture).
//
// ANTI-PATTERNS TO AVOID
// ----------------------
//
//   (a) Calling oms.submit() from one thread and oms.onExecutionReport() from
//       another without a lock. This creates a race on order_map_. Use the
//       MPSC relay pattern instead.
//
//   (b) Holding an IOrder* after calling removeTerminal(). If the pool allocator
//       reclaims the slot, the pointer is dangling. Use the id (ClOrdId) as the
//       stable identifier and look up the order only when needed.
//
//   (c) Calling cancel() in a tight loop when the exchange doesn't respond.
//       The PendingCancel state prevents double-cancels, but flooding the venue
//       with cancel requests violates exchange rules and may cause throttling.
//       Use sweepExpiredPending() with a reasonable interval (100ms-1s).
//
// ============================================================================

// AGENT: done
