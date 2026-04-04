// market_data/book_builder.cpp
//
// BookBuilder: incremental order book maintenance from raw ITCH 5.0 messages.
//
// Design notes:
//   - One BookBuilder instance per symbol. The caller (BookBuilderMap) is
//     responsible for routing messages to the correct builder.
//   - All mutation methods are noexcept. We are on the hot path. There is no
//     acceptable reason to throw here. If something is corrupt, we defend and
//     move on — do NOT let a bad packet bring down the feed.
//   - The Book itself is a fixed-size price-level array (MAX_LEVELS = 10).
//     Anything beyond 10 levels is dropped. Real strategies only care about
//     the top of book anyway — deep levels are noise at our tick rate.
//
// Order tracking data structure:
//   We maintain orders_ : map<uint64_t, OrderEntry>
//   This lets us handle Cancel/Delete/Replace/Execute correctly:
//   we need to know the side and price of an order to find its price level.
//   Without this map, an OrderDelete message with only an order_ref would
//   require scanning every price level, which is O(10) but semantically wrong
//   (we'd have no way to look it up if we hadn't stored it).
//
// DEV-006 note (see below): std::map vs std::unordered_map is a deliberate
// placeholder. Profile before changing. See INTERN comment below.

#include "book_builder.hpp"
#include "book.hpp"
#include "md_message.hpp"
#include "../protocol/itch_messages.hpp"

#include <algorithm>   // std::copy_backward
#include <array>
#include <cstdint>
#include <map>         // DEV-006: intentional — see INTERN comment below
#include <cstring>     // std::memset


// ---------------------------------------------------------------------------
// Internal order tracking structure
// ---------------------------------------------------------------------------
// Each resting order lives in this struct until it is fully cancelled,
// deleted, or executed. We need side + price to locate the correct price
// level in the book. qty is needed to know how much to subtract on execute.

struct OrderEntry {
    MDSide   side;   // Bid or Ask — determines which half of the book to touch
    double   price;  // Double from itch::toPrice(). Used as level key.
    uint32_t qty;    // Remaining shares on this order
};

// INTERN: DEV-006 — why is this not unordered? Profile before changing.
//
// Short answer: during development, std::map's sorted iteration is useful for
// debugging (orders come out in order_ref order, which is monotonically
// increasing from the exchange). In production at 10M+ messages/second the
// O(log N) lookup vs O(1) amortised will matter. But:
//
//   1. We have not profiled under realistic load yet.
//   2. std::unordered_map has worst-case O(N) with a bad hash; std::map is
//      strictly O(log N) — predictable latency matters for a trading system.
//   3. A flat open-addressed hash map (e.g. absl::flat_hash_map) is likely
//      the correct answer once we have numbers, not std::unordered_map.
//   4. Only change this after you have a benchmark. "Obviously faster" is not
//      a benchmark. Measure, then act.
//
// For now: std::map. Correctness > performance until we have numbers.

static std::map<uint64_t, OrderEntry> orders_;  // INTENTIONAL: DEV-006 perf bug


// ---------------------------------------------------------------------------
// Internal helpers — not exposed in the header
// ---------------------------------------------------------------------------

// findLevel: linear scan for a price level matching `price`.
// Returns MAX_LEVELS as a sentinel "not found" value.
//
// Why linear scan and not binary search?
//   MAX_LEVELS is 10. Binary search on 10 elements is not faster in practice
//   due to branch misprediction overhead. The linear scan has predictable
//   memory access patterns and typically completes in 1-3 iterations
//   (top-of-book prices are the most frequently updated and sit at index 0).
//
// Floating-point equality note:
//   ITCH prices are always integer multiples of 0.0001. Two prices derived
//   from the same wire integer will always compare exactly equal as doubles.
//   Epsilon comparison is NOT needed here — and would be wrong, since it
//   could match adjacent price levels.
static std::size_t findLevel(
    const std::array<PriceLevel, MAX_LEVELS>& levels,
    double price) noexcept
{
    for (std::size_t i = 0; i < MAX_LEVELS; ++i) {
        // Densely packed: first empty slot means no more active levels.
        if (levels[i].empty()) {
            break;
        }
        if (levels[i].price == price) {
            return i;
        }
    }
    return MAX_LEVELS;  // sentinel: not found
}


// countActiveLevels: count non-empty price levels starting from index 0.
// The levels array is always kept dense (no holes), so we stop at first empty.
static std::size_t countActiveLevels(
    const std::array<PriceLevel, MAX_LEVELS>& levels) noexcept
{
    std::size_t count = 0;
    while (count < MAX_LEVELS && !levels[count].empty()) {
        ++count;
    }
    return count;
}


// insertLevel: insert a price level (or accumulate qty if price exists).
//
// Post-condition maintained after this call:
//   - If descending=true (bids):  levels[0] has the highest price.
//   - If descending=false (asks): levels[0] has the lowest price.
//   - The array is densely packed from index 0 (no holes between active levels).
//   - If the array is already at MAX_LEVELS and the new price would be inserted
//     beyond index MAX_LEVELS-1, it is silently dropped (outside our depth).
//
// Algorithm:
//   1. If price already exists, add qty and return. O(N).
//   2. Find insertion index to maintain sort order. O(N).
//   3. If full and insert index == MAX_LEVELS, drop silently. O(1).
//   4. Shift elements right from insertion index, insert new level. O(N).
static void insertLevel(
    std::array<PriceLevel, MAX_LEVELS>& levels,
    double price, uint32_t qty,
    bool descending) noexcept
{
    // ------------------------------------------------------------------
    // Step 1: Check if this price level already exists.
    // If so, just accumulate qty and order count.
    // ------------------------------------------------------------------
    const std::size_t existing = findLevel(levels, price);
    if (existing < MAX_LEVELS) {
        // Price level already tracked — aggregate.
        levels[existing].qty    += qty;
        levels[existing].orders += 1;
        return;
    }

    // ------------------------------------------------------------------
    // Step 2: Find the insertion index to maintain sort invariant.
    // ------------------------------------------------------------------
    const std::size_t active = countActiveLevels(levels);

    std::size_t insert_at = active;  // default: append after last active level
    for (std::size_t i = 0; i < active; ++i) {
        if (descending) {
            // Bids (descending): insert before the first level with a lower price.
            // This places the new level in the correct position so that higher
            // prices appear earlier in the array.
            if (price > levels[i].price) {
                insert_at = i;
                break;
            }
        } else {
            // Asks (ascending): insert before the first level with a higher price.
            // This places the new level so that lower prices (better asks) appear
            // earlier in the array.
            if (price < levels[i].price) {
                insert_at = i;
                break;
            }
        }
    }

    // ------------------------------------------------------------------
    // Step 3: If the array is full and the insertion point is at or beyond
    // MAX_LEVELS, the new price is worse than everything we track. Drop it.
    // This is intentional — we only track the top MAX_LEVELS price levels.
    // ------------------------------------------------------------------
    if (active >= MAX_LEVELS) {
        if (insert_at >= MAX_LEVELS) {
            // New price is outside our depth window. Silently drop.
            return;
        }
        // The array is full but the new price displaces the worst tracked level.
        // The element at MAX_LEVELS-1 will be overwritten — it's the worst level
        // in our window and is being pushed out by a better price.
        // (We shift from MAX_LEVELS-2 down to insert_at, evicting index MAX_LEVELS-1.)
    }

    // ------------------------------------------------------------------
    // Step 4: Shift elements right to open a slot at insert_at.
    // The element at the end (either MAX_LEVELS-1 if full, or `active` if
    // not full) gets overwritten — if full, the worst level is evicted.
    // ------------------------------------------------------------------
    const std::size_t shift_end = (active < MAX_LEVELS) ? active : MAX_LEVELS - 1;

    // Shift backwards from shift_end down to insert_at+1.
    // We must go backwards to avoid clobbering data we haven't moved yet.
    for (std::size_t i = shift_end; i > insert_at; --i) {
        levels[i] = levels[i - 1];
    }

    // ------------------------------------------------------------------
    // Step 5: Write the new price level at insert_at.
    // ------------------------------------------------------------------
    levels[insert_at].price  = price;
    levels[insert_at].qty    = qty;
    levels[insert_at].orders = 1;
}


// removeQtyFromLevel: subtract qty from an existing price level.
// If the level reaches zero qty, it is removed and remaining levels shift left
// to maintain the dense packing invariant.
//
// Returns:
//   true  - found the price level and updated it successfully
//   false - price level not found (feed gap, double-delete, etc.)
static bool removeQtyFromLevel(
    std::array<PriceLevel, MAX_LEVELS>& levels,
    double price,
    uint32_t qty) noexcept
{
    const std::size_t idx = findLevel(levels, price);
    if (idx >= MAX_LEVELS) {
        // Price level not found. This can legitimately happen on:
        //   1. Feed gap: we missed the original Add message for this order
        //   2. Double-delete: exchange sent two cancels for the same order
        //   3. Snapshot replay: we're replaying against an incomplete state
        //   4. (Rare) floating-point comparison failure — shouldn't occur here
        //      since prices are always derived from the same integer wire values
        // In all cases: safe to return false. Caller decides how to handle.
        return false;
    }

    // ------------------------------------------------------------------
    // Partial or full removal.
    // ------------------------------------------------------------------
    if (qty >= levels[idx].qty) {
        // Full removal: the entire level is consumed.
        // Zero it out, then compact the array leftward.

        // Shift all levels after idx one position to the left.
        // This maintains the dense-packed invariant.
        for (std::size_t i = idx; i + 1 < MAX_LEVELS; ++i) {
            levels[i] = levels[i + 1];
            // Stop early once we've moved the last active element.
            // Checking levels[i].empty() AFTER the copy: if the slot we just
            // copied in is empty, we've filled the gap and there's nothing more
            // to shift.
            if (levels[i].empty()) {
                break;
            }
        }

        // Clear the last slot. After shifting, the original last active element
        // now appears at position (active-2) and (active-1) — the latter is
        // stale. We need to zero it.
        // Find the new last active position and clear the slot after it.
        const std::size_t new_active = countActiveLevels(levels);
        if (new_active < MAX_LEVELS) {
            levels[new_active] = PriceLevel{};
        }

    } else {
        // Partial removal: qty < levels[idx].qty
        levels[idx].qty -= qty;

        // Decrement order count (informational; clamp at 0).
        // Note: we don't know if this was the last order at this level —
        // a single price level can aggregate multiple orders. The order
        // count is a hint, not an exact count, in this implementation.
        // A full implementation would track order count via the Add/Delete
        // sequence. For now, decrement with clamp.
        if (levels[idx].orders > 0) {
            levels[idx].orders -= 1;
        }
    }

    return true;
}


// ---------------------------------------------------------------------------
// BookBuilder method implementations
// ---------------------------------------------------------------------------

void BookBuilder::onAdd(const itch::AddOrder& msg) noexcept {
    // ------------------------------------------------------------------
    // Guard: zero shares is a no-op. The exchange shouldn't send this,
    // but we never trust the wire.
    // ------------------------------------------------------------------
    if (msg.shares == 0) {
        return;
    }

    // ------------------------------------------------------------------
    // Convert ITCH fixed-point price to double.
    // ITCH 5.0 spec section 3.2: price is a 32-bit unsigned integer
    // representing the price * 10,000. So $10.00 is wire value 100000.
    // itch::toPrice() divides by 10000.0.
    // ------------------------------------------------------------------
    const double price = itch::toPrice(msg.price);

    // ------------------------------------------------------------------
    // Determine side. ITCH uses char 'B' for buy (bid) and 'S' for sell.
    // Any value other than 'B' is treated as Ask (sell side).
    // ------------------------------------------------------------------
    const MDSide side = (msg.side == 'B') ? MDSide::Bid : MDSide::Ask;

    // ------------------------------------------------------------------
    // Record in the order tracking map. If order_ref already exists
    // (exchange re-used an ID without a delete — this is a protocol
    // violation per ITCH 5.0 spec section 4.2), we overwrite it.
    // In production code: log this as a warning metric.
    // ------------------------------------------------------------------
    orders_[msg.order_ref] = OrderEntry{ side, price, msg.shares };

    // ------------------------------------------------------------------
    // Insert the price level into the appropriate side of the book.
    // insertLevel handles both the "new price level" and "existing price
    // level" cases — it will aggregate qty if the level already exists.
    // ------------------------------------------------------------------
    if (side == MDSide::Bid) {
        // Bids: descending order (best bid = highest price at index 0)
        insertLevel(book_.bids, price, msg.shares, /*descending=*/true);
    } else {
        // Asks: ascending order (best ask = lowest price at index 0)
        insertLevel(book_.asks, price, msg.shares, /*descending=*/false);
    }

    // ------------------------------------------------------------------
    // Update book timestamp.
    // ITCH timestamp is nanoseconds since midnight per the spec.
    // We store it as-is. Callers that need wall-clock time must add
    // the trading day's midnight epoch offset themselves.
    // ------------------------------------------------------------------
    book_.last_update_ns = msg.timestamp;
}


void BookBuilder::onCancel(const itch::OrderCancel& msg) noexcept {
    // ------------------------------------------------------------------
    // OrderCancel (X): partial cancellation.
    // cancelled_shares <= original remaining qty.
    // The order remains live after this message if cancelled_shares
    // is less than the remaining order qty.
    // ------------------------------------------------------------------

    // Look up the order in our tracking map.
    auto it = orders_.find(msg.order_ref);
    if (it == orders_.end()) {
        // Unknown order. Can happen legitimately during feed gaps:
        // we may have missed the Add message that created this order.
        // Safe to ignore — we can't update a level we never created.
        return;
    }

    OrderEntry& entry = it->second;

    // Guard: cancelled_shares must not exceed remaining qty.
    // Clamp defensively. In a healthy feed this should never trigger.
    const uint32_t cancel_qty = (msg.cancelled_shares <= entry.qty)
                                    ? msg.cancelled_shares
                                    : entry.qty;

    // Remove the cancelled qty from the book price level.
    if (entry.side == MDSide::Bid) {
        removeQtyFromLevel(book_.bids, entry.price, cancel_qty);
    } else {
        removeQtyFromLevel(book_.asks, entry.price, cancel_qty);
    }

    // Update the order's remaining qty.
    entry.qty -= cancel_qty;

    // If fully cancelled (remaining qty is zero), remove from tracking map.
    // This frees memory and keeps the map size proportional to live orders.
    if (entry.qty == 0) {
        orders_.erase(it);
    }

    book_.last_update_ns = msg.timestamp;
}


void BookBuilder::onDelete(const itch::OrderDelete& msg) noexcept {
    // ------------------------------------------------------------------
    // OrderDelete (D): full unconditional removal of an order.
    // No qty field — the entire remaining qty is removed.
    //
    // This is different from OrderCancel:
    //   - Cancel: partial reduction, order may survive
    //   - Delete: full removal, order is gone after this message
    //
    // Both Cancel and Delete can reduce a price level to zero, at which
    // point the level itself is removed from the book.
    // ------------------------------------------------------------------

    auto it = orders_.find(msg.order_ref);
    if (it == orders_.end()) {
        // Unknown order. Feed gap or already deleted. Safe to ignore.
        return;
    }

    const OrderEntry& entry = it->second;

    // Remove the entire remaining qty from the book price level.
    if (entry.side == MDSide::Bid) {
        removeQtyFromLevel(book_.bids, entry.price, entry.qty);
    } else {
        removeQtyFromLevel(book_.asks, entry.price, entry.qty);
    }

    // Remove from order tracking map.
    orders_.erase(it);

    book_.last_update_ns = msg.timestamp;
}


void BookBuilder::onReplace(const itch::OrderReplace& msg) noexcept {
    // ------------------------------------------------------------------
    // OrderReplace (U): atomic cancel-and-resubmit at a new price/qty.
    //
    // Semantics per ITCH 5.0 spec section 4.5:
    //   1. The original order (original_order_ref) is deleted.
    //   2. A new order (new_order_ref) is created with the specified
    //      shares and price.
    //   3. The side is inherited from the original order — it cannot
    //      change on a replace.
    //
    // This is effectively onDelete(original) + onAdd(new), but we handle
    // it atomically to avoid any intermediate inconsistent book state.
    // ------------------------------------------------------------------

    auto it = orders_.find(msg.original_order_ref);
    if (it == orders_.end()) {
        // Unknown original order. We cannot:
        //   a) Remove its qty from the book (we don't know which level)
        //   b) Determine the side of the new order
        // Without (b), we cannot insert the new order either.
        // This is an unrecoverable state for this order ref.
        // In production: log as a gap metric and discard the replace.
        return;
    }

    // Save original entry details before erasing.
    const MDSide side      = it->second.side;
    const double old_price = it->second.price;
    const uint32_t old_qty = it->second.qty;

    // ------------------------------------------------------------------
    // Step 1: Remove the original order from the book.
    // ------------------------------------------------------------------
    if (side == MDSide::Bid) {
        removeQtyFromLevel(book_.bids, old_price, old_qty);
    } else {
        removeQtyFromLevel(book_.asks, old_price, old_qty);
    }

    // Erase original order from tracking map.
    orders_.erase(it);

    // ------------------------------------------------------------------
    // Step 2: Guard against zero-share replacement.
    // A replace with 0 shares is functionally equivalent to a delete.
    // The original was already removed above, so we're done.
    // ------------------------------------------------------------------
    if (msg.shares == 0) {
        book_.last_update_ns = msg.timestamp;
        return;
    }

    // ------------------------------------------------------------------
    // Step 3: Insert the new order.
    // ------------------------------------------------------------------
    const double new_price = itch::toPrice(msg.price);

    // Add new order to tracking map.
    // Note: if new_order_ref collides with an existing order (exchange bug),
    // we overwrite the existing entry. This is the same defensive behavior
    // as in onAdd.
    orders_[msg.new_order_ref] = OrderEntry{ side, new_price, msg.shares };

    // Insert new price level into book.
    if (side == MDSide::Bid) {
        insertLevel(book_.bids, new_price, msg.shares, /*descending=*/true);
    } else {
        insertLevel(book_.asks, new_price, msg.shares, /*descending=*/false);
    }

    book_.last_update_ns = msg.timestamp;
}


void BookBuilder::onExecute(const itch::OrderExecuted& msg) noexcept {
    // ------------------------------------------------------------------
    // OrderExecuted (E): a trade occurred against this resting order.
    // executed_shares are removed from the order's remaining qty.
    //
    // Per ITCH 5.0 spec section 4.6: this message does NOT carry the
    // execution price (that's in OrderExecutedPrice 'C'). The assumption
    // is that execution occurs at the order's limit price.
    //
    // After full execution (remaining qty = 0), the order is removed
    // from both the book and the tracking map.
    // ------------------------------------------------------------------

    auto it = orders_.find(msg.order_ref);
    if (it == orders_.end()) {
        // Unknown order — feed gap or already fully executed. Ignore.
        return;
    }

    OrderEntry& entry = it->second;

    // Clamp executed shares to remaining qty (defensive).
    // A healthy feed should never send executed_shares > remaining,
    // but we clamp rather than underflow.
    const uint32_t exec_qty = (msg.executed_shares <= entry.qty)
                                  ? msg.executed_shares
                                  : entry.qty;

    // Remove executed qty from the book price level.
    if (entry.side == MDSide::Bid) {
        removeQtyFromLevel(book_.bids, entry.price, exec_qty);
    } else {
        removeQtyFromLevel(book_.asks, entry.price, exec_qty);
    }

    // Update remaining order qty.
    entry.qty -= exec_qty;

    if (entry.qty == 0) {
        // Fully executed — purge from tracking map.
        orders_.erase(it);
    }

    book_.last_update_ns = msg.timestamp;
}


MDMessage BookBuilder::toMDMessage() const noexcept {
    // ------------------------------------------------------------------
    // Produce a normalized MDMessage snapshot for downstream dispatch.
    //
    // We report the current best bid as the representative update.
    // Type is Modify: this is not a new order addition — it is a book
    // state update after an incremental change.
    //
    // order_id = 0: this is a book-level snapshot, not an order-level
    // event. Downstream consumers that need order-level detail should
    // use the book() accessor or subscribe to the raw MDMessage stream
    // produced by the Normalizer.
    //
    // Design note: some implementations produce one MDMessage per side
    // (bid update + ask update). We currently only produce a single
    // message representing the best bid. If ask-side updates are
    // needed downstream, extend this method or add a toAskMessage().
    // ------------------------------------------------------------------

    MDMessage out{};
    out.symbol       = book_.symbol;
    out.timestamp_ns = book_.last_update_ns;
    out.type         = MDMessage::Type::Modify;
    out.side         = MDSide::Bid;
    out.price        = book_.bestBid();
    out.qty          = book_.bids[0].qty;
    out.order_id     = 0;  // Not applicable for aggregate book-level updates

    return out;
}


// ---------------------------------------------------------------------------
// Performance notes and improvement roadmap
// ---------------------------------------------------------------------------
//
// Current performance characteristics (estimated, not measured):
//   onAdd:     ~150 ns  (map insert O(log N) + insertLevel O(10))
//   onCancel:  ~100 ns  (map find O(log N) + removeQtyFromLevel O(10))
//   onDelete:  ~120 ns  (map find O(log N) + erase O(log N) + removeQtyFromLevel)
//   onReplace: ~250 ns  (2x map ops + 2x level ops)
//   onExecute: ~100 ns  (map find O(log N) + removeQtyFromLevel O(10))
//
// Target for production (NASDAQ TotalView full feed ~10M msgs/sec):
//   All methods < 500 ns to stay ahead of the feed.
//   With DEV-006 resolved (flat hash map), estimate 60-80 ns per op.
//
// Known improvement candidates (ranked by expected impact):
//   1. DEV-006: map → absl::flat_hash_map or custom open-addressed map
//      Estimated savings: 30-50 ns per lookup (cache miss elimination)
//   2. insertLevel / removeQtyFromLevel: SIMD comparison across 10 doubles
//      Estimated savings: 10-20 ns (SSE/AVX comparison of 4-8 doubles at once)
//   3. Separate BookBuilder instances per symbol running on different cores
//      (already supported by design — BookBuilderMap should shard by symbol)
//   4. Pre-allocated OrderEntry pool to avoid allocator contention
//      (relevant only when map is replaced; current map does its own alloc)
//
// RULE: Do not implement any of the above without profiling data.
//       perf > assumption always. Get the numbers first.

// AGENT: done
