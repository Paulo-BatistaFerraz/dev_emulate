#pragma once
// ============================================================================
// connectivity/nasdaq/itch_parser.hpp
// ============================================================================
// NASDAQ TotalView-ITCH 5.0 stream parser.
//
// ITCH 5.0 overview:
//   - Delivered via MoldUDP64 (UDP multicast) on NASDAQ market data feeds.
//   - Each MoldUDP64 packet contains one or more ITCH messages.
//   - Messages are NOT framed individually inside the MoldUDP64 payload;
//     each message is identified by its first byte (the message type).
//   - All multi-byte integers are big-endian on the wire.
//   - This parser operates on a single de-framed ITCH message at a time
//     (MoldUDP64Receiver strips the outer framing and calls us per message).
//
// Supported message types:
//   'S' — SystemEvent        (market open/close/halt/resume)
//   'A' — AddOrder           (a new order entered the visible book)
//   'F' — AddOrderMPID       (AddOrder with market participant attribution)
//   'E' — OrderExecuted      (an existing order was fully or partially filled)
//   'C' — OrderExecutedPrice (fill at a price different from the order price)
//   'X' — OrderCancel        (shares cancelled from an existing order)
//   'D' — OrderDelete        (entire order removed from the book)
//   'U' — OrderReplace       (order modified: new ref, new qty, new price)
//   'P' — Trade              (non-cross trade)
//   'Q' — CrossTrade         (opening/closing/halt cross)
//
// Parser design:
//   - Stateless: parse() operates on a single message buffer, no reassembly.
//   - Callback-based: one typed std::function per message type.
//   - Byte-swap all numeric fields before calling callbacks; callers work
//     in host byte order exclusively.
//   - Returns bytes consumed (sizeof of the struct) or 0 if the buffer is
//     too short (caller should wait for more data / request retransmit).
//   - Tracks a parsedCount() counter for monitoring.
//
// Usage:
//   ItchParser parser;
//   parser.setOnAddOrder([](const itch::AddOrder& msg) {
//       double price = itch::toPrice(msg.price);
//       // update order book...
//   });
//   // from MoldUDP64Receiver callback:
//   parser.parse(payload_ptr, payload_len);
// ============================================================================

#include "../../protocol/itch_messages.hpp"
#include <functional>
#include <cstdint>
#include <cstddef>

// ============================================================================
// ItchParser
// ============================================================================
// Stateless single-message ITCH 5.0 parser with typed dispatch callbacks.
//
// This replaces the previous version that depended on Dispatcher/Normalizer.
// Callers compose this with a Normalizer if they want MDMessage output; or
// use the typed ITCH callbacks directly for book-building.
// ============================================================================
class ItchParser {
public:
    // =========================================================================
    // Callback type aliases
    // =========================================================================
    // Each callback receives a fully byte-swapped struct (host byte order).
    // Callbacks are std::function — heap-allocated closures are fine here
    // because they are set once at startup, not on the hot path.
    // =========================================================================

    // AddOrderCb — fired for 'A' (AddOrder) messages.
    // msg.order_ref, msg.shares, msg.price are all in host byte order.
    // msg.stock is 8-byte ASCII, space-padded, NOT null-terminated.
    using AddOrderCb    = std::function<void(const itch::AddOrder&)>;

    // ExecutedCb — fired for 'E' (OrderExecuted) messages.
    // Use msg.order_ref to look up the resting order in the book.
    using ExecutedCb    = std::function<void(const itch::OrderExecuted&)>;

    // CancelCb — fired for 'X' (OrderCancel) messages.
    // Reduces the visible quantity of msg.order_ref by msg.cancelled_shares.
    using CancelCb      = std::function<void(const itch::OrderCancel&)>;

    // DeleteCb — fired for 'D' (OrderDelete) messages.
    // Removes msg.order_ref from the book entirely.
    using DeleteCb      = std::function<void(const itch::OrderDelete&)>;

    // ReplaceCb — fired for 'U' (OrderReplace) messages.
    // Remove original_order_ref; add new_order_ref with new qty/price.
    using ReplaceCb     = std::function<void(const itch::OrderReplace&)>;

    // TradeCb — fired for 'P' (Trade) messages.
    // Non-cross, non-book trade print.  May not correspond to a resting order.
    using TradeCb       = std::function<void(const itch::Trade&)>;

    // SystemEventCb — fired for 'S' (SystemEvent) messages.
    // event_code: 'O'=session start, 'C'=session end, 'A'=halt, 'R'=resume,
    //             'B'=short-sale restriction activated, 'E'=short-sale resumed.
    using SystemEventCb = std::function<void(const itch::SystemEvent&)>;

    // =========================================================================
    // parse() — process one ITCH message from a buffer
    // =========================================================================
    // buf  — pointer to the first byte of the ITCH message (the msg_type byte).
    //        This is the per-message payload after MoldUDP64 framing is stripped.
    // len  — number of valid bytes in buf.
    //
    // Returns:
    //   > 0  — bytes consumed (== sizeof of the parsed struct).
    //          Caller should advance buf by this amount and call parse() again
    //          if there are more bytes (chained messages in one MoldUDP64 slot).
    //   0    — incomplete: len < required size for this message type.
    //          Caller should request retransmission or buffer more data.
    //
    // Side effects:
    //   - The corresponding on_* callback is invoked with a byte-swapped copy.
    //   - parsed_count_ is incremented by 1 on success.
    //   - Unknown message types are silently skipped (returns sizeof = 1 to
    //     advance past the msg_type byte — we cannot determine the full length
    //     of unknown types, so we return 0 and let the caller decide).
    //
    // Invariants:
    //   - Does NOT modify the input buffer.
    //   - Callbacks are NOT called if len < required (returns 0 early).
    // =========================================================================
    [[nodiscard]] std::size_t parse(const uint8_t* buf, std::size_t len) noexcept;

    // =========================================================================
    // Callback setters
    // =========================================================================
    void setOnAddOrder   (AddOrderCb    cb) noexcept { on_add_    = std::move(cb); }
    void setOnExecuted   (ExecutedCb    cb) noexcept { on_exec_   = std::move(cb); }
    void setOnCancel     (CancelCb      cb) noexcept { on_cancel_ = std::move(cb); }
    void setOnDelete     (DeleteCb      cb) noexcept { on_delete_ = std::move(cb); }
    void setOnReplace    (ReplaceCb     cb) noexcept { on_replace_= std::move(cb); }
    void setOnTrade      (TradeCb       cb) noexcept { on_trade_  = std::move(cb); }
    void setOnSystemEvent(SystemEventCb cb) noexcept { on_sys_    = std::move(cb); }

    // parsedCount() — total number of messages successfully dispatched.
    [[nodiscard]] uint64_t parsedCount() const noexcept { return parsed_count_; }

    // resetCount() — reset the counter (for test isolation).
    void resetCount() noexcept { parsed_count_ = 0; }

private:
    // =========================================================================
    // Per-type dispatch helpers — called from parse() after size check.
    // Each reads from raw bytes into a host-order struct, then fires callback.
    // =========================================================================
    void dispatchSystemEvent(const uint8_t* buf) noexcept;
    void dispatchAddOrder   (const uint8_t* buf) noexcept;
    void dispatchOrderExec  (const uint8_t* buf) noexcept;
    void dispatchOrderCancel(const uint8_t* buf) noexcept;
    void dispatchOrderDelete(const uint8_t* buf) noexcept;
    void dispatchOrderReplace(const uint8_t* buf) noexcept;
    void dispatchTrade      (const uint8_t* buf) noexcept;

    // =========================================================================
    // Callbacks
    // =========================================================================
    AddOrderCb    on_add_;
    ExecutedCb    on_exec_;
    CancelCb      on_cancel_;
    DeleteCb      on_delete_;
    ReplaceCb     on_replace_;
    TradeCb       on_trade_;
    SystemEventCb on_sys_;

    // =========================================================================
    // Statistics
    // =========================================================================
    uint64_t parsed_count_ = 0;
};

// AGENT: done
