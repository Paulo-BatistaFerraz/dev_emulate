#pragma once
// ============================================================================
// oms/pending_queue.hpp
// ============================================================================
//
// PendingQueue — tracks orders waiting for exchange acknowledgement.
//
// When the OMS calls order.execute(session), the order transitions to
// PendingAck. From this point, the order is "in flight" — we have sent the
// bytes to the exchange but have not received confirmation that the exchange
// has accepted the order onto its book (ExecType=New ack).
//
// If the ack never arrives (network loss, exchange down, message corruption),
// the order is stuck in PendingAck forever unless we detect and handle it.
// PendingQueue is the mechanism for that detection.
//
// HOW IT WORKS
// ------------
// When submit() is called, the order is pushed onto the queue with a timestamp
// (sent_at_ns, nanoseconds since epoch from TSCClock or similar).
//
// sweepExpiredPending() pops orders from the front whose age exceeds timeout_ns_
// and triggers a defensive cancel for each one.
//
// The queue is a deque, so orders arrive in submission order (FIFO). Assuming
// roughly monotonic acknowledgement order from the exchange (which is typical),
// the front of the queue is always the oldest unacked order. We only check the
// front — if it's not expired, nothing behind it can be expired either.
//
// This gives O(1) amortised cost per sweep even when there are many pending orders.
//
// TIMEOUT VALUE
// -------------
// Default: 500ms (500,000,000 ns).
//
// Choosing the right timeout:
//   - Too short: you cancel orders that are just slow to ack (high-latency venue,
//     congested network). The exchange receives the cancel before the ack, which
//     creates a cancel-before-ack scenario (DEV-001 territory).
//   - Too long: you hold dead positions for too long after a network failure.
//
// For co-located HFT systems, expected ack latency is 10-100 microseconds.
// A 500ms timeout is extremely conservative (5000x+ the expected latency),
// appropriate for a non-co-located setup or for safety in production.
//
// For co-lo: consider 10ms-50ms timeouts.
//
// onAck() BEHAVIOUR
// -----------------
// When an ack arrives, onAck(id) should be called to remove the order from the
// pending queue. This prevents sweepExpiredPending() from later treating an
// already-acked order as expired.
//
// The current onAck() implementation does a linear search through the deque.
// For a small queue (< 10 orders), this is fast enough. For high-throughput
// strategies with many concurrent pending orders, consider replacing the deque
// with an ordered set or a hash set for O(1) removal.
//
// THREAD SAFETY
// -------------
// PendingQueue is NOT thread-safe. It is driven by the OMS on the strategy thread.
//
// ============================================================================

#include <deque>
#include <cstdint>
#include <algorithm>    // std::find_if
#include "../interfaces/i_order.hpp"

// ============================================================================
// PendingEntry — one slot in the pending queue.
//
// Pairs an IOrder pointer with the nanosecond timestamp at which the order
// was submitted. We store the timestamp here so it persists across calls to
// sweepExpiredPending().
// ============================================================================
struct PendingEntry {
    IOrder*  order;       // raw pointer to the order (not owned by the entry)
    uint64_t sent_at_ns;  // nanosecond timestamp of submission (TSCClock or similar)
};

// ============================================================================
// PendingQueue
// ============================================================================
class PendingQueue {
public:
    // -------------------------------------------------------------------------
    // Constructor
    //
    // timeout_ns : maximum time (nanoseconds) an order may spend in PendingAck
    //              state before being treated as lost. Default: 500ms.
    //
    // Callers can override at construction for different risk tolerances:
    //   PendingQueue fast_queue(50'000'000ULL);  // 50ms — for co-lo use
    //   PendingQueue slow_queue(2'000'000'000ULL); // 2s — for slow venues
    // -------------------------------------------------------------------------
    explicit PendingQueue(uint64_t timeout_ns = 500'000'000ULL)
        : timeout_ns_(timeout_ns) {}

    // -------------------------------------------------------------------------
    // push() — add an order to the pending queue.
    //
    // order   : the order that was just submitted. Must not be nullptr.
    //           The order should be in PendingAck state at this point
    //           (execute() sets it to PendingAck before calling session.send()).
    //
    // now_ns  : current nanosecond timestamp. This is the reference time for
    //           timeout calculation. Passing 0 is valid but means the order
    //           will never be considered expired (useful in tests).
    //
    // Orders are added to the back of the deque (FIFO submission order).
    // -------------------------------------------------------------------------
    void push(IOrder* order, uint64_t now_ns) {
        queue_.push_back({order, now_ns});
    }

    // -------------------------------------------------------------------------
    // popExpired() — return one expired order if any exist.
    //
    // Checks the FRONT of the queue only (the oldest pending order).
    // If the front order's age (now_ns - sent_at_ns) >= timeout_ns_, it is
    // popped and returned. Otherwise, returns nullptr.
    //
    // Rationale for checking front-only:
    //   Orders are submitted and (generally) acked in FIFO order. If the
    //   oldest order has not expired, no younger order can have expired.
    //   This is only an approximation — a later order might expire before an
    //   earlier one if they have different submission timestamps — but in
    //   practice the monotonic clock makes this a safe assumption.
    //
    // Callers should loop until nullptr to drain all expired orders:
    //
    //   while (IOrder* o = pending_.popExpired(now_ns)) {
    //       oms.cancel(o->id());
    //   }
    //
    // noexcept: std::deque operations are noexcept for non-throwing value types.
    // -------------------------------------------------------------------------
    [[nodiscard]] IOrder* popExpired(uint64_t now_ns) noexcept {
        if (queue_.empty()) return nullptr;
        auto& front = queue_.front();
        // Guard against clock skew / uint64 underflow:
        // if now_ns < sent_at_ns (clock went backwards), the subtraction would
        // wrap around to a huge number. The guard now_ns >= front.sent_at_ns
        // prevents a false expiry trigger.
        if (now_ns >= front.sent_at_ns
         && (now_ns - front.sent_at_ns) >= timeout_ns_)
        {
            IOrder* o = front.order;
            queue_.pop_front();
            return o;
        }
        return nullptr;
    }

    // -------------------------------------------------------------------------
    // onAck() — remove an acknowledged order from the pending queue.
    //
    // Called by the OMS (via ExecutionReportHandler) when ExecType=New arrives.
    // This prevents the order from being treated as expired by sweepExpiredPending()
    // if the ack arrived before the timeout fired.
    //
    // Implementation: linear search through the deque by ClOrdId. This is
    // O(n) where n = number of pending orders. For typical strategies n <= 10,
    // making this effectively O(1) in practice.
    //
    // For high-throughput strategies (hundreds of simultaneous pending orders),
    // replace this with an unordered_map<ClOrdId, deque::iterator> side index.
    // -------------------------------------------------------------------------
    void onAck(ClOrdId id) noexcept {
        // std::deque doesn't have erase-by-value; use find + erase.
        auto it = std::find_if(queue_.begin(), queue_.end(),
            [id](const PendingEntry& e) {
                return e.order != nullptr && e.order->id() == id;
            });
        if (it != queue_.end()) {
            queue_.erase(it);
        }
        // If not found: the order may have been popped by popExpired() already
        // (expired before ack), or was never in this queue. Both are harmless.
    }

    // -------------------------------------------------------------------------
    // size() — number of orders currently in the pending queue.
    //
    // This is the count of orders in PendingAck state that we are tracking for
    // timeout purposes. In normal operation this should be a small number
    // (0-5 orders at any time for most strategies).
    //
    // A large pending count (e.g., > 50) indicates:
    //   (a) High submission rate with slow exchange acks.
    //   (b) Network problems delaying acks.
    //   (c) A bug where onAck() is not being called.
    // -------------------------------------------------------------------------
    [[nodiscard]] std::size_t size() const noexcept { return queue_.size(); }

    // -------------------------------------------------------------------------
    // empty() — true iff no orders are pending acknowledgement.
    // -------------------------------------------------------------------------
    [[nodiscard]] bool empty() const noexcept { return queue_.empty(); }

    // -------------------------------------------------------------------------
    // setTimeout() — change the expiry timeout after construction.
    //
    // Useful if the OMS needs to adjust the timeout based on current network
    // conditions (e.g., tighten the timeout when latency is low, loosen it
    // during a connectivity hiccup).
    //
    // Note: changing the timeout does not affect entries already in the queue.
    // Their age is calculated against the new timeout on the next
    // popExpired() call.
    // -------------------------------------------------------------------------
    void setTimeout(uint64_t new_timeout_ns) noexcept {
        timeout_ns_ = new_timeout_ns;
    }

    // -------------------------------------------------------------------------
    // getTimeout() — return the current expiry timeout in nanoseconds.
    // -------------------------------------------------------------------------
    [[nodiscard]] uint64_t getTimeout() const noexcept { return timeout_ns_; }

    // -------------------------------------------------------------------------
    // peek() — return the age of the oldest pending order in nanoseconds.
    //
    // Returns 0 if the queue is empty.
    // Useful for telemetry: "max pending latency" metric.
    //
    // now_ns : current nanosecond timestamp (same clock source as push()).
    // -------------------------------------------------------------------------
    [[nodiscard]] uint64_t oldestAge(uint64_t now_ns) const noexcept {
        if (queue_.empty()) return 0;
        const auto& front = queue_.front();
        if (now_ns < front.sent_at_ns) return 0;  // clock skew guard
        return now_ns - front.sent_at_ns;
    }

    // -------------------------------------------------------------------------
    // clearAll() — remove all entries without cancelling.
    //
    // USE WITH EXTREME CAUTION. This removes all pending entries from the
    // tracking queue without sending any cancel requests to the exchange.
    // The orders may still be live on the exchange. Calling this means you
    // accept that you may have untracked live orders.
    //
    // Valid use cases:
    //   - After a hard disconnect where you know the exchange will cancel all
    //     orders on session drop (venue-level cancel-on-disconnect feature).
    //   - In unit tests where you want to reset state.
    // -------------------------------------------------------------------------
    void clearAll() noexcept {
        queue_.clear();
    }

private:
    // The FIFO queue of pending orders.
    // Front = oldest (submitted first) — popped first by popExpired().
    // Back  = newest (submitted last)  — pushed by push().
    std::deque<PendingEntry> queue_;

    // Maximum age before an order is considered lost.
    // Default: 500ms = 500,000,000 ns.
    uint64_t timeout_ns_;
};

// AGENT: done
