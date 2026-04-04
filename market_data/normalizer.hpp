// market_data/normalizer.hpp
//
// Normalizer: translates venue-specific ITCH 5.0 wire structs into the
// internal normalized MDMessage / TradeMessage types.
//
// Architecture note:
//   Everything downstream of the Normalizer sees only MDMessage or TradeMessage.
//   It never sees an itch::AddOrder, itch::Trade, etc. This is the abstraction
//   boundary between "wire format" and "business logic."
//
//   Adding support for a new venue (e.g., CBOE PITCH, NYSE Pillar) means:
//     1. Adding a new struct in protocol/ for the wire format
//     2. Adding a new Normalizer subclass (or overload set)
//     3. BookBuilder, Dispatcher, Conflator — all unchanged
//
// Thread safety:
//   Normalizer methods are const and stateless. They are safe to call from
//   multiple threads simultaneously without synchronization. Each call
//   produces a new MDMessage by value — no shared mutable state.
//
// Error handling:
//   All methods are noexcept. Invalid inputs (unknown side chars, zero prices,
//   etc.) produce a best-effort MDMessage with sensible defaults. The caller
//   is responsible for validating that the resulting message makes sense for
//   the application's purposes.

#pragma once
#include "md_message.hpp"
#include "../protocol/itch_messages.hpp"
#include <vector>

class Normalizer {
public:
    // Normalize an ITCH AddOrder (A) message into an MDMessage.
    // Produces MDMessage::Type::Add with price, qty, order_id populated.
    [[nodiscard]] MDMessage normalize(const itch::AddOrder& m) const noexcept;

    // Normalize an ITCH OrderCancel (X) message into an MDMessage.
    // Produces MDMessage::Type::Cancel with cancelled_shares as qty.
    [[nodiscard]] MDMessage normalize(const itch::OrderCancel& m) const noexcept;

    // Normalize an ITCH OrderDelete (D) message into an MDMessage.
    // Produces MDMessage::Type::Cancel with qty=0 (full deletion, no qty field).
    [[nodiscard]] MDMessage normalize(const itch::OrderDelete& m) const noexcept;

    // Normalize an ITCH OrderReplace (U) message into an MDMessage.
    // Produces MDMessage::Type::Modify with new order_id, price, qty.
    [[nodiscard]] MDMessage normalize(const itch::OrderReplace& m) const noexcept;

    // Normalize an ITCH Trade (P) message into a TradeMessage.
    // This is a non-cross trade print. Price and qty are provided by the message.
    [[nodiscard]] TradeMessage normalizeTrade(const itch::Trade& m) const noexcept;

    // Normalize an ITCH OrderExecuted (E) message into a TradeMessage.
    // Note: this message type does NOT carry a price — the execution is assumed
    // to occur at the order's limit price, which we may not know here.
    // price is set to 0.0 as a sentinel — caller must resolve from book if needed.
    [[nodiscard]] TradeMessage normalizeTrade(const itch::OrderExecuted& m) const noexcept;
};

// AGENT: done
