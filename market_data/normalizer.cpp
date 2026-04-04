// market_data/normalizer.cpp
//
// Normalizer implementation: ITCH 5.0 wire structs → MDMessage / TradeMessage.
//
// This file contains the translation layer between the NASDAQ TotalView-ITCH 5.0
// protocol and the internal normalized message types used throughout the system.
//
// Key design decisions documented here:
//
//   1. symbol field:
//      We use stock_locate (a 16-bit exchange-assigned locator code) as the
//      symbol identifier in MDMessage. This is a surrogate for the 8-byte
//      ASCII stock symbol (e.g., "AAPL    "). Using stock_locate avoids an
//      expensive string comparison on every message and maps cleanly to
//      array-indexed data structures. The caller must maintain a
//      stock_locate → ticker mapping if human-readable symbols are needed.
//
//   2. timestamp_ns field:
//      ITCH timestamps are nanoseconds since midnight (UTC? Local? The spec
//      says "since midnight" without specifying timezone — in practice it is
//      Eastern Time for NASDAQ). We pass the raw value through unchanged.
//      Any timezone adjustment must happen at the application layer.
//
//   3. price field:
//      ITCH prices are 32-bit unsigned integers with 4 implicit decimal places.
//      itch::toPrice() performs: (double)wire / 10000.0. This is a lossless
//      conversion for all valid ITCH prices (max $429496.7295, well within
//      IEEE 754 double precision).
//
//   4. side field:
//      ITCH uses 'B' for buy (bid) and 'S' for sell (ask). We normalize to
//      MDSide::Bid / MDSide::Ask. Any character other than 'B' is treated as
//      Ask (defensive default). In a healthy feed, only 'B' and 'S' appear.
//
//   5. TradeMessage from OrderExecuted:
//      The OrderExecuted (E) message does not carry a price field. Per ITCH 5.0
//      spec section 4.6.1, the execution price is the order's limit price —
//      but we don't have access to that here (the Normalizer is stateless and
//      doesn't hold the order book). We set price=0.0 as a sentinel value.
//      Downstream consumers that need execution price should:
//        a) Use OrderExecutedPrice (C) messages where available, or
//        b) Correlate with the order tracking in BookBuilder.
//
//   6. aggressor_side for OrderExecuted:
//      The OrderExecuted message tells us which resting order was hit, but not
//      who the aggressor was. We report the side of the resting order. Callers
//      that need true aggressor side must cross-reference with the order book.

#include "normalizer.hpp"
#include "md_message.hpp"
#include "../protocol/itch_messages.hpp"


// ---------------------------------------------------------------------------
// Helper: convert ITCH side char to MDSide enum
// ---------------------------------------------------------------------------
// Centralizing this conversion means:
//   - If ITCH ever adds a new side (it won't, but defensively speaking),
//     there's one place to update.
//   - The conversion semantics are documented once, not N times.
static constexpr MDSide sideFromItch(char c) noexcept {
    // 'B' = buy side = bid. Anything else (including 'S') = ask.
    // We do not assert on unexpected values — noexcept means we can't throw,
    // and crashing the feed for a bad byte is unacceptable.
    return (c == 'B') ? MDSide::Bid : MDSide::Ask;
}


// ---------------------------------------------------------------------------
// Normalizer::normalize(AddOrder)
// ---------------------------------------------------------------------------
// ITCH message type: 'A' (Add Order — No MPID)
// Also applies conceptually to 'F' (Add Order — MPID Attribution), though
// AddOrderMPID is a separate struct. If needed, add an overload for that.
//
// Wire fields used:
//   stock_locate → symbol (see design note 1 above)
//   timestamp    → timestamp_ns
//   order_ref    → order_id
//   side         → side (B/S → Bid/Ask)
//   price        → price (fixed-point conversion)
//   shares       → qty
//
// Fields not used:
//   tracking_number — ITCH tracking, not useful for order book logic
//   stock[8]        — ASCII symbol; stock_locate is used instead (faster)
MDMessage Normalizer::normalize(const itch::AddOrder& m) const noexcept {
    MDMessage out{};

    // Symbol: use stock_locate as the fast integer key for this symbol.
    // All downstream components key on this uint32_t.
    out.symbol = static_cast<uint32_t>(m.stock_locate);

    // Timestamp: pass through ITCH nanosecond timestamp unchanged.
    out.timestamp_ns = m.timestamp;

    // Message type: this is a new order entering the book.
    out.type = MDMessage::Type::Add;

    // Side: 'B' = bid (buy), anything else = ask (sell).
    out.side = sideFromItch(m.side);

    // Price: ITCH fixed-point → double.
    // itch::toPrice() = (double)wire / 10000.0
    out.price = itch::toPrice(m.price);

    // Quantity: shares on this order.
    out.qty = m.shares;

    // Order ID: the exchange-assigned order reference number.
    // This is the key used by subsequent Cancel/Delete/Execute messages.
    out.order_id = m.order_ref;

    return out;
}


// ---------------------------------------------------------------------------
// Normalizer::normalize(OrderCancel)
// ---------------------------------------------------------------------------
// ITCH message type: 'X' (Order Cancel)
//
// Partial cancellation: cancelled_shares <= original shares.
// The order remains live after this message if cancelled < original.
//
// Wire fields used:
//   stock_locate    → symbol
//   timestamp       → timestamp_ns
//   order_ref       → order_id
//   cancelled_shares → qty (the amount being cancelled, NOT remaining qty)
//
// Note on qty semantics:
//   In an MDMessage with type=Cancel, qty represents the NUMBER OF SHARES
//   BEING CANCELLED, not the remaining qty. This is consistent with the
//   ITCH wire semantics. Downstream (BookBuilder) subtracts this qty from
//   the order's remaining qty.
MDMessage Normalizer::normalize(const itch::OrderCancel& m) const noexcept {
    MDMessage out{};

    out.symbol       = static_cast<uint32_t>(m.stock_locate);
    out.timestamp_ns = m.timestamp;
    out.type         = MDMessage::Type::Cancel;

    // Side: for a cancel, we don't know the side from this message alone.
    // The downstream BookBuilder knows the side (it tracks order→side mapping).
    // We set a default here; BookBuilder will look up the actual side.
    // This is acceptable because the Normalizer is stateless and cannot
    // cross-reference with order state.
    out.side = MDSide::Bid;  // Default; BookBuilder corrects via order map

    // Price: not provided in OrderCancel. Set to 0.0.
    // BookBuilder resolves the price from its order tracking map.
    out.price = 0.0;

    // qty = cancelled_shares (the amount being removed from this order).
    out.qty = m.cancelled_shares;

    // order_id identifies WHICH order is being partially cancelled.
    out.order_id = m.order_ref;

    return out;
}


// ---------------------------------------------------------------------------
// Normalizer::normalize(OrderDelete)
// ---------------------------------------------------------------------------
// ITCH message type: 'D' (Order Delete)
//
// Full unconditional deletion. No qty field — the entire remaining quantity
// is removed. This is different from Cancel, which is partial.
//
// Wire fields used:
//   stock_locate → symbol
//   timestamp    → timestamp_ns
//   order_ref    → order_id
//
// qty = 0 is our sentinel for "delete the entire remaining qty."
// The BookBuilder handles this by looking up the order's remaining qty
// from its internal tracking map.
MDMessage Normalizer::normalize(const itch::OrderDelete& m) const noexcept {
    MDMessage out{};

    out.symbol       = static_cast<uint32_t>(m.stock_locate);
    out.timestamp_ns = m.timestamp;
    out.type         = MDMessage::Type::Cancel;  // Delete is a Cancel subtype

    // Side unknown at this layer. See OrderCancel note above.
    out.side = MDSide::Bid;  // Default; BookBuilder corrects via order map

    // Price unknown at this layer.
    out.price = 0.0;

    // qty = 0 signals "full deletion" as opposed to partial cancel.
    // BookBuilder distinguishes: if qty==0 and type==Cancel, it's a full delete.
    // If qty > 0 and type==Cancel, it's a partial cancel.
    out.qty = 0;

    out.order_id = m.order_ref;

    return out;
}


// ---------------------------------------------------------------------------
// Normalizer::normalize(OrderReplace)
// ---------------------------------------------------------------------------
// ITCH message type: 'U' (Order Replace)
//
// Atomic cancel + resubmit. The original order is deleted and a new order
// is inserted at a new price/qty. Side is inherited from the original order.
//
// Wire fields used:
//   stock_locate       → symbol
//   timestamp          → timestamp_ns
//   original_order_ref → (not in MDMessage directly — BookBuilder uses it)
//   new_order_ref      → order_id
//   shares             → qty (new order quantity)
//   price              → price (new order price, fixed-point)
//
// We use new_order_ref as order_id because that's the ID that will be
// referenced in subsequent Cancel/Delete/Execute messages for this order.
// The original_order_ref is no longer valid after this message.
//
// Note: MDMessage doesn't have a field for "original_order_ref."
// BookBuilder needs to know the original ref to look up and remove the
// old price level. We pack this information in a different way:
// type=Modify + order_id=new_order_ref is sufficient for BookBuilder if it
// also gets told what to delete. However, since BookBuilder has direct access
// to the itch::OrderReplace struct (it calls onReplace() directly), the
// Normalizer's output is supplementary here — mainly for downstream consumers
// that only see MDMessage.
MDMessage Normalizer::normalize(const itch::OrderReplace& m) const noexcept {
    MDMessage out{};

    out.symbol       = static_cast<uint32_t>(m.stock_locate);
    out.timestamp_ns = m.timestamp;
    out.type         = MDMessage::Type::Modify;

    // Side: inherited from original order, which we cannot determine here
    // (Normalizer is stateless). Default to Bid; BookBuilder knows the true side.
    out.side = MDSide::Bid;  // Default; actual side determined by BookBuilder

    // New price from the replace message.
    out.price = itch::toPrice(m.price);

    // New quantity from the replace message.
    out.qty = m.shares;

    // order_id = new_order_ref (the ID that will be used going forward).
    // Consumers that need to correlate with the original order should
    // track this transition in their own order state.
    out.order_id = m.new_order_ref;

    return out;
}


// ---------------------------------------------------------------------------
// Normalizer::normalizeTrade(Trade)
// ---------------------------------------------------------------------------
// ITCH message type: 'P' (Trade — Non-Cross)
//
// A non-cross trade print. This message reports that a trade occurred,
// identified by an order_ref (the resting order that was hit). Price and
// quantity are explicit in the message.
//
// Wire fields used:
//   stock_locate → symbol
//   timestamp    → timestamp_ns
//   price        → price (fixed-point conversion)
//   shares       → qty
//   side         → aggressor_side ('B' = aggressive buy, 'S' = aggressive sell)
//
// Note on aggressor_side:
//   In the Trade (P) message, the side field indicates the side of the
//   AGGRESSOR (the market order that crossed the spread). This is different
//   from the side of the resting order being hit.
//   - side='B' means a buy order was the aggressor → it hit the ask side
//   - side='S' means a sell order was the aggressor → it hit the bid side
//   We store the aggressor's side directly, consistent with industry convention
//   for trade reporting.
TradeMessage Normalizer::normalizeTrade(const itch::Trade& m) const noexcept {
    TradeMessage out{};

    // Symbol: use stock_locate as fast integer key.
    out.symbol = static_cast<uint32_t>(m.stock_locate);

    // Timestamp: ITCH nanoseconds since midnight.
    out.timestamp_ns = m.timestamp;

    // Price: fixed-point ITCH → double.
    out.price = itch::toPrice(m.price);

    // Quantity: number of shares traded.
    out.qty = m.shares;

    // Aggressor side: who crossed the spread.
    // 'B' = buy aggressor (active buyer hitting the ask).
    // 'S' = sell aggressor (active seller hitting the bid).
    out.aggressor_side = sideFromItch(m.side);

    return out;
}


// ---------------------------------------------------------------------------
// Normalizer::normalizeTrade(OrderExecuted)
// ---------------------------------------------------------------------------
// ITCH message type: 'E' (Order Executed)
//
// This message type reports that a resting limit order was partially or fully
// executed by an incoming order. Unlike Trade (P), it does NOT carry the
// execution price explicitly.
//
// Per ITCH 5.0 spec, section 4.6.1:
//   "The execution price is the displayed price of the order at the time
//    of execution." — i.e., the order's limit price.
//
// Since Normalizer is stateless, we cannot look up the order's limit price here.
// We set price = 0.0 as a sentinel. Downstream consumers have two options:
//   a) Use the order book (BookBuilder) to look up the order's price
//   b) Ignore OrderExecuted price and use only Trade (P) messages for fills
//
// Wire fields used:
//   stock_locate    → symbol
//   timestamp       → timestamp_ns
//   order_ref       → (not in TradeMessage — informational only)
//   executed_shares → qty
//
// Fields NOT available in this message:
//   price           → set to 0.0 (sentinel — must be resolved elsewhere)
//   side            → set to Bid (default — actual side unknown without order lookup)
//
// If precise execution price is required, use OrderExecutedPrice (C) messages
// instead — they carry the execution price explicitly.
TradeMessage Normalizer::normalizeTrade(const itch::OrderExecuted& m) const noexcept {
    TradeMessage out{};

    // Symbol: stock_locate as integer key.
    out.symbol = static_cast<uint32_t>(m.stock_locate);

    // Timestamp: ITCH nanoseconds since midnight.
    out.timestamp_ns = m.timestamp;

    // Price: not available in OrderExecuted (E) message type.
    // Sentinel value 0.0 signals "unknown" to downstream.
    // Do NOT interpret as zero price — no valid equity trades at $0.00.
    out.price = 0.0;

    // Quantity: number of shares executed against this resting order.
    out.qty = m.executed_shares;

    // Aggressor side: unknown from this message alone.
    // The OrderExecuted message tells us which resting order was hit,
    // but not the direction of the incoming aggressor order.
    // Default to Bid; consumers needing true aggressor side should
    // cross-reference with trade routing logic or ITCH Trade (P) messages.
    out.aggressor_side = MDSide::Bid;  // Default sentinel — actual side unknown

    return out;
}


// ---------------------------------------------------------------------------
// Implementation notes for future maintainers
// ---------------------------------------------------------------------------
//
// Q: Why is Normalizer stateless?
// A: Stateless = thread-safe by construction. Multiple feed threads can share
//    one Normalizer instance without any locking. State belongs in BookBuilder.
//
// Q: Why use stock_locate instead of parsing stock[8] for symbol?
// A: stock_locate is a 16-bit integer lookup — O(1) array index.
//    Parsing "AAPL    " (8 bytes, space-padded, not null-terminated) requires
//    string operations and then a hash map lookup to get to a numeric key.
//    At 10M messages/second, every nanosecond counts.
//    The downside: stock_locate is session-specific. A new trading session
//    may assign different locator values. This is handled by a symbol directory
//    message at session start (not shown here — that's in the feed parser).
//
// Q: Why default side to Bid for Cancel/Delete/Replace/OrderExecuted?
// A: These ITCH messages don't carry a side field. The Normalizer cannot
//    know the side without maintaining order state. BookBuilder has that state
//    and corrects it in its handlers. The "default Bid" in the MDMessage
//    output of normalize() is basically a placeholder that should never
//    be used directly — always let BookBuilder be the source of truth for
//    side-sensitive book mutations.
//
// Q: Why is normalizeTrade(OrderExecuted) producing price=0.0?
// A: See detailed note above OrderExecuted implementation. Short version:
//    ITCH 'E' message has no price field. price=0.0 is our sentinel.
//    If this causes issues downstream, switch to ITCH 'C' (OrderExecutedPrice)
//    which does carry the execution price.

// AGENT: done
