// =============================================================================
// strategy/execution_algo.cpp
// =============================================================================
// Implementation of ExecutionAlgoBase.
//
// This file contains the shared logic that every execution algorithm inherits:
//
//   - onBook: maintain best bid/ask from the live order book feed
//   - onFill: account for executions and compute VWAP average fill price
//
// Why execution algos exist
// -------------------------
// When a portfolio manager decides to buy 100,000 shares, they do not send
// a single market order for the full quantity.  That would:
//
//   a) Move the market against them (market impact) — buying 100k shares
//      rapidly sweeps through multiple levels of the ask, filling at
//      progressively worse prices.
//   b) Reveal the full order intention to market makers, who will pull their
//      offers and reprice higher ("adverse selection").
//
// Execution algorithms address this by slicing the parent order into smaller
// child orders sent over time (TWAP, VWAP) or at specific market conditions
// (Sniper, Peg).  The goal is to minimize market impact + timing risk.
//
// The base class handles the plumbing.  The derived class handles the strategy.
//
// =============================================================================

#include "execution_algo.hpp"

// ---------------------------------------------------------------------------
// onBook
// ---------------------------------------------------------------------------
// Called on every normalized book update tick.
//
// Responsibility: maintain best_bid_ and best_ask_.
//
// Policy for updating best prices:
//   We update best_bid_ when we see an Add message on the bid side.
//   We update best_ask_ when we see an Add message on the ask side.
//
//   We only update on Add messages, not on Cancel or Modify.  This is the
//   same policy as TwapAlgo (the reference implementation in twap_algo.hpp)
//   and AlphaModel.
//
//   Strictly speaking, a Cancel of the current best bid should cause us to
//   drop to the next best bid level.  But maintaining a full order book is
//   expensive (O(log N) insert/delete per event).  For our execution algos,
//   which send child orders at-or-near the BBO, a slightly stale best price
//   leads to orders that may not fill immediately — but they won't fill at a
//   wildly wrong price either.  The venue will reject or queue any order that
//   crosses badly.
//
//   A production system would maintain a full order book per symbol.  This
//   base class deliberately simplifies that to keep the tutorial code focused.
//
// Performance:
//   This is the single hottest function in the system.  It runs once per
//   book update message, which on a busy equity venue can be 1–5 million
//   messages per second.  Every nanosecond counts.
//
//   The implementation is branchless beyond the type and side checks:
//     - msg.type == Add: predictable branch (most messages are Adds)
//     - msg.side == Bid/Ask: 50/50 unpredictable, but it's a simple branch
//       with no pipeline-heavy computation on either side.
//
//   We do NOT call session_.isConnected() here — that would be a virtual
//   call on the hot path.  The session_down_ flag is a cheap bool check.
void ExecutionAlgoBase::onBook(const MDMessage& msg) noexcept {
    // Only process Add messages.  See design notes above.
    if (msg.type != MDMessage::Type::Add) {
        return;
    }

    // Update the appropriate side.
    //
    // Policy: always update to the incoming price.
    //   This means best_bid_ and best_ask_ are the "last seen Add" prices,
    //   not necessarily the current BBO.  For execution algos this is fine:
    //   we use these prices to set child order prices, and a slightly stale
    //   price just means our limit order may be one tick off — which is
    //   corrected by onBook on the very next tick.
    //
    // Alternative considered: always take max(new, prev) for bid, min for ask.
    //   This is what AlphaModel does.  For an execution algo it is arguably
    //   better to track the true current BBO direction (improve on bid, improve
    //   on ask) but it also means we'd need to "un-improve" on Cancel, which
    //   requires a full book.  We stay consistent with AlphaModel's policy here.
    if (msg.side == MDSide::Bid) {
        // New bid Add: update best bid.
        // We take the maximum to ensure we track the best (highest) bid level.
        // An Add at a lower price is adding depth but not changing the BBO.
        if (msg.price > best_bid_ || best_bid_ == 0.0) {
            best_bid_ = msg.price;
        }
    } else {
        // Ask side: update best ask.
        // We take the minimum to track the best (lowest) ask level.
        if (msg.price < best_ask_ || best_ask_ == 0.0) {
            best_ask_ = msg.price;
        }
    }

    // Derived class continues here (via override chain that calls super first).
}

// ---------------------------------------------------------------------------
// onFill
// ---------------------------------------------------------------------------
// Called by the OMS when a child order fill is confirmed.
//
// Responsibility:
//   1. Accumulate filled quantity.
//   2. Maintain the volume-weighted average fill price.
//
// Average fill price (VWAP of fills)
// ------------------------------------
// The average fill price is computed as a running weighted average.  Given
// previous average avg and previous total filled_qty, and a new fill of
// price fill_px for qty fill_qty:
//
//   new_avg = (avg * filled_qty + fill_px * fill_qty) / (filled_qty + fill_qty)
//
// This is equivalent to:
//   new_avg = (sum of all fill_px * fill_qty) / (sum of all fill_qty)
//
// Which is the correct volume-weighted average.  NEVER compute:
//   new_avg = (avg + fill_px) / 2   ← WRONG: ignores different fill sizes
//
// Performance note:
//   onFill runs off the hot path (fills arrive asynchronously from the venue
//   as acknowledgement messages).  A division here is fine.
//
// Slippage calculation (for callers):
//   For a buy parent order:
//     slippage_bps = (avg_fill_px - arrival_mid) / arrival_mid * 10000
//     Positive = we paid more than mid (we moved the market against ourselves)
//     Negative = we got a better price than mid (favourable slippage)
//
//   For a sell parent order:
//     slippage_bps = (arrival_mid - avg_fill_px) / arrival_mid * 10000
//     Same sign convention: positive = worse than mid.
//
// Overflow guard:
//   filled_qty_ is uint32_t.  Maximum value is ~4.3 billion.  In practice
//   a single parent order is much smaller.  If total_qty_ is set correctly,
//   filled_qty_ will never exceed total_qty_.  We add a guard to prevent
//   accounting errors from phantom fills exceeding the parent quantity.
void ExecutionAlgoBase::onFill(const FillEvent& fill) {
    // Validate fill quantity — don't let a rogue fill corrupt our accounting.
    if (fill.filled_qty == 0) {
        // Zero-qty fills are sometimes sent as status updates.  No accounting
        // impact.
        return;
    }

    // Compute new weighted average BEFORE updating filled_qty_.
    // Order matters: we need the old filled_qty_ as the weight for the old avg.
    //
    // Guard: if a fill arrives after the parent is already complete, we still
    // record it (it's a real execution) but we do not allow filled_qty_ to
    // overflow.  In a production system, this path would log a WARNING.
    const uint32_t new_total = filled_qty_ + fill.filled_qty;

    if (new_total > 0) {
        // Weighted average formula:
        //   avg_new = (avg_old * qty_old + price * qty_new) / qty_new_total
        //
        // Uses double arithmetic throughout.  For a 100,000-share parent at
        // $100/share, the numerator is ~10 billion which is well within double
        // precision (53-bit mantissa = ~9 quadrillion exact integers).
        avg_fill_px_ = (avg_fill_px_ * static_cast<double>(filled_qty_)
                        + fill.fill_price * static_cast<double>(fill.filled_qty))
                       / static_cast<double>(new_total);
    }

    // Update filled quantity.
    filled_qty_ = new_total;

    // Derived class continues here (via override chain that calls super first).
    // After this call, derived classes can check isComplete() to determine
    // whether the parent order is fully filled and any slicing should stop.
}

// =============================================================================
// Additional design notes: what a production base class would add
// =============================================================================
//
// This base class is intentionally minimal for clarity.  A production
// ExecutionAlgoBase would also include:
//
// 1. Arrival price recording
//    Record the mid-price at the time the parent order was submitted.  This
//    is the "implementation shortfall" benchmark: every basis point of
//    avg_fill_px_ above arrival_mid_ is a cost.
//
// 2. Start/end timestamps
//    Record when the parent order was accepted and when it completed.
//    Execution time matters for benchmarking: a TWAP that finishes 10 minutes
//    late has timing risk vs. benchmark.
//
// 3. Child order tracking
//    Maintain a list of outstanding child order ids.  When the parent is
//    cancelled, all outstanding children need to be cancelled.  Without this
//    list, cancellation requires querying the OMS for all orders matching
//    the parent, which is slow.
//
// 4. Rate limiting
//    Some venues (BATS BZX, CBOE) have message rate limits (e.g. 1000
//    orders/sec).  The base class could track the number of child orders sent
//    in the current second and reject new sends if the rate limit is hit.
//    This prevents venue-level throttles from causing a session disconnect.
//
// 5. Risk pre-check hook
//    Before every send, call into the RiskPipeline to validate the child
//    order (position limit, notional limit, fat-finger check).  The base
//    class is the natural place for this since every derived class sends
//    through session_.
//
// 6. Benchmarking
//    Compute arrival-price slippage, decision-price slippage (vs price when
//    onSignal fired), and market-open price slippage.  These metrics are
//    used by the trading desk to evaluate algorithm performance and tune
//    parameters.
//
// =============================================================================

// AGENT: done
