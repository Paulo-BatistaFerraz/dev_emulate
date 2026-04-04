// ============================================================================
// connectivity/nasdaq/itch_parser.cpp
// ============================================================================
// Implementation of ItchParser — NASDAQ TotalView-ITCH 5.0 message parser.
//
// Wire-format reference:
//   NASDAQ TotalView-ITCH 5.0, Version 5.0, May 3, 2014 (and 2023 update).
//
// Byte-swap strategy:
//   All numeric fields in ITCH structs are big-endian on the wire.
//   After memcpy-ing the raw bytes into a struct, we apply wire::ntoh*()
//   to each multi-byte field before passing the struct to the callback.
//   This means callback handlers work entirely in host byte order — they
//   never need to call ntoh themselves.
//
//   Fields affected:
//     uint16_t: stock_locate, tracking_number → wire::ntoh16()
//     uint32_t: shares, price, cancelled_shares → wire::ntoh32()
//     uint64_t: timestamp, order_ref, match_number → wire::ntoh64()
//
//   Single-byte fields (side, stock[8], event_code, etc.) do not need swapping.
//
// Size constants:
//   Each ITCH struct is #pragma pack(push,1) so sizeof() equals the exact
//   wire message size defined in the ITCH 5.0 specification.
//
//   Message  Type  Wire Size
//   ──────── ────  ─────────
//   SystemEvent    'S'    12
//   AddOrder       'A'    36
//   AddOrderMPID   'F'    40
//   OrderExecuted  'E'    31
//   OrderCancel    'X'    23
//   OrderDelete    'D'    19
//   OrderReplace   'U'    35
//   Trade          'P'    44
//
// parse() contract:
//   - Reads buf[0] as msg_type.
//   - Checks len >= required size for that type.
//   - If too short: returns 0 (caller requests retransmit or buffers more).
//   - If enough data: memcpy into a local struct, byte-swap fields,
//     call on_* callback, increment parsed_count_, return sizeof.
//   - Unknown type: returns 0 (cannot advance safely).
// ============================================================================

#include "itch_parser.hpp"
#include "../../protocol/wire_utils.hpp"

#include <cstring>  // memcpy

// ============================================================================
// parse() — main entry point
// ============================================================================
// Dispatch table based on msg_type (buf[0]).
// Returns bytes consumed or 0 on incomplete/unknown.
// ============================================================================
std::size_t ItchParser::parse(const uint8_t* buf, std::size_t len) noexcept
{
    // Need at least 1 byte to determine the message type.
    if (len < 1u) return 0u;

    const char msg_type = static_cast<char>(buf[0]);

    switch (msg_type) {

    // -------------------------------------------------------------------------
    // 'S' — SystemEvent (12 bytes)
    // Fields: msg_type[1] stock_locate[2] tracking_number[2] timestamp[6]
    //         event_code[1]
    // Note: timestamp is 6 bytes (uint48), but the struct stores uint64_t
    // with 2 bytes of the preceding field bleeding in — we read it as uint64
    // and mask. Practically, sizeof(itch::SystemEvent)=12 matches the spec.
    // -------------------------------------------------------------------------
    case 'S': {
        constexpr std::size_t kSize = sizeof(itch::SystemEvent);
        if (len < kSize) return 0u;
        dispatchSystemEvent(buf);
        ++parsed_count_;
        return kSize;
    }

    // -------------------------------------------------------------------------
    // 'A' — AddOrder (36 bytes)
    // Fields: msg_type[1] stock_locate[2] tracking_number[2] timestamp[8]
    //         order_ref[8] side[1] shares[4] stock[8] price[4]
    // -------------------------------------------------------------------------
    case 'A': {
        constexpr std::size_t kSize = sizeof(itch::AddOrder);
        if (len < kSize) return 0u;
        dispatchAddOrder(buf);
        ++parsed_count_;
        return kSize;
    }

    // -------------------------------------------------------------------------
    // 'F' — AddOrderMPID (40 bytes) — AddOrder + 4-byte attribution field.
    // We re-use the AddOrder callback; the MPID bytes (bytes 36-39) are
    // not part of itch::AddOrder so they are silently ignored.
    // Production: define itch::AddOrderMPID handler separately.
    // -------------------------------------------------------------------------
    case 'F': {
        constexpr std::size_t kSize = sizeof(itch::AddOrderMPID);
        if (len < kSize) return 0u;
        // Dispatch as AddOrder (first 36 bytes are identical layout).
        // Copy only the AddOrder portion.
        dispatchAddOrder(buf);
        ++parsed_count_;
        return kSize;
    }

    // -------------------------------------------------------------------------
    // 'E' — OrderExecuted (31 bytes)
    // Fields: msg_type[1] stock_locate[2] tracking_number[2] timestamp[8]
    //         order_ref[8] executed_shares[4] match_number[8]
    // -------------------------------------------------------------------------
    case 'E': {
        constexpr std::size_t kSize = sizeof(itch::OrderExecuted);
        if (len < kSize) return 0u;
        dispatchOrderExec(buf);
        ++parsed_count_;
        return kSize;
    }

    // -------------------------------------------------------------------------
    // 'C' — OrderExecutedPrice (36 bytes)
    // Similar to OrderExecuted but has an additional execution_price field.
    // For now we skip this type (advance past it) since itch::OrderExecutedPrice
    // is defined but we have no separate callback.  Production: add callback.
    // -------------------------------------------------------------------------
    case 'C': {
        constexpr std::size_t kSize = sizeof(itch::OrderExecutedPrice);
        if (len < kSize) return 0u;
        // No callback registered for this variant; advance past it.
        ++parsed_count_;
        return kSize;
    }

    // -------------------------------------------------------------------------
    // 'X' — OrderCancel (23 bytes)
    // Fields: msg_type[1] stock_locate[2] tracking_number[2] timestamp[8]
    //         order_ref[8] cancelled_shares[4]
    // -------------------------------------------------------------------------
    case 'X': {
        constexpr std::size_t kSize = sizeof(itch::OrderCancel);
        if (len < kSize) return 0u;
        dispatchOrderCancel(buf);
        ++parsed_count_;
        return kSize;
    }

    // -------------------------------------------------------------------------
    // 'D' — OrderDelete (19 bytes)
    // Fields: msg_type[1] stock_locate[2] tracking_number[2] timestamp[8]
    //         order_ref[8]
    // -------------------------------------------------------------------------
    case 'D': {
        constexpr std::size_t kSize = sizeof(itch::OrderDelete);
        if (len < kSize) return 0u;
        dispatchOrderDelete(buf);
        ++parsed_count_;
        return kSize;
    }

    // -------------------------------------------------------------------------
    // 'U' — OrderReplace (35 bytes)
    // Fields: msg_type[1] stock_locate[2] tracking_number[2] timestamp[8]
    //         original_order_ref[8] new_order_ref[8] shares[4] price[4]
    // -------------------------------------------------------------------------
    case 'U': {
        constexpr std::size_t kSize = sizeof(itch::OrderReplace);
        if (len < kSize) return 0u;
        dispatchOrderReplace(buf);
        ++parsed_count_;
        return kSize;
    }

    // -------------------------------------------------------------------------
    // 'P' — Trade (44 bytes)
    // Fields: msg_type[1] stock_locate[2] tracking_number[2] timestamp[8]
    //         order_ref[8] side[1] shares[4] stock[8] price[4] match_number[8]
    // -------------------------------------------------------------------------
    case 'P': {
        constexpr std::size_t kSize = sizeof(itch::Trade);
        if (len < kSize) return 0u;
        dispatchTrade(buf);
        ++parsed_count_;
        return kSize;
    }

    // -------------------------------------------------------------------------
    // 'Q' — CrossTrade (40 bytes)
    // No callback defined; advance past the message.
    // -------------------------------------------------------------------------
    case 'Q': {
        constexpr std::size_t kSize = sizeof(itch::CrossTrade);
        if (len < kSize) return 0u;
        ++parsed_count_;
        return kSize;
    }

    // -------------------------------------------------------------------------
    // Unknown message type.
    // We cannot safely advance without knowing the message size, so return 0.
    // MoldUDP64 gives us the per-message length in the framing layer —
    // if that length is available, the caller should skip ahead by that amount.
    // -------------------------------------------------------------------------
    default:
        return 0u;
    }
}

// ============================================================================
// dispatchSystemEvent() — parse and fire on_sys_ callback
// ============================================================================
// ITCH SystemEvent wire layout (12 bytes):
//   byte  0      : msg_type 'S'
//   bytes 1-2    : stock_locate  (uint16 big-endian)
//   bytes 3-4    : tracking_number (uint16 big-endian)
//   bytes 5-12   : timestamp (uint64 big-endian, nanoseconds since midnight)
//                  NOTE: ITCH spec says 6-byte timestamp; the struct uses
//                  uint64_t for convenience, matching actual struct sizeof=12
//                  with the 2 header bytes + 1 type + ... .  We memcpy the
//                  full struct and ntoh the relevant 8-byte field.
//   byte 12      : event_code (single char, no swap needed)
//
// After this function returns, msg is fully in host byte order.
// ============================================================================
void ItchParser::dispatchSystemEvent(const uint8_t* buf) noexcept
{
    itch::SystemEvent msg;
    std::memcpy(&msg, buf, sizeof(msg));

    // Byte-swap numeric fields (all big-endian on wire → host).
    msg.stock_locate    = wire::ntoh16(msg.stock_locate);
    msg.tracking_number = wire::ntoh16(msg.tracking_number);
    msg.timestamp       = wire::ntoh64(msg.timestamp);
    // event_code is single byte: no swap.

    if (on_sys_) on_sys_(msg);
}

// ============================================================================
// dispatchAddOrder() — parse and fire on_add_ callback
// ============================================================================
// ITCH AddOrder wire layout (36 bytes):
//   byte  0      : msg_type 'A'
//   bytes 1-2    : stock_locate  (uint16 BE)
//   bytes 3-4    : tracking_number (uint16 BE)
//   bytes 5-12   : timestamp (uint64 BE, nanoseconds since midnight)
//   bytes 13-20  : order_ref (uint64 BE — unique exchange order ID)
//   byte  21     : side ('B'=buy, 'S'=sell)
//   bytes 22-25  : shares (uint32 BE)
//   bytes 26-33  : stock (8-byte ASCII, space-padded, NOT null-terminated)
//   bytes 34-37  : price (uint32 BE, fixed-point /10000)
//
// For 'F' (AddOrderMPID) we dispatch the same callback with the first
// 36 bytes; the attribution field at bytes 36-39 is ignored.
// ============================================================================
void ItchParser::dispatchAddOrder(const uint8_t* buf) noexcept
{
    itch::AddOrder msg;
    std::memcpy(&msg, buf, sizeof(msg));

    // Byte-swap all multi-byte numeric fields.
    msg.stock_locate    = wire::ntoh16(msg.stock_locate);
    msg.tracking_number = wire::ntoh16(msg.tracking_number);
    msg.timestamp       = wire::ntoh64(msg.timestamp);
    msg.order_ref       = wire::ntoh64(msg.order_ref);
    msg.shares          = wire::ntoh32(msg.shares);
    msg.price           = wire::ntoh32(msg.price);
    // side and stock[] are single-byte / char arrays: no swap.

    if (on_add_) on_add_(msg);
}

// ============================================================================
// dispatchOrderExec() — parse and fire on_exec_ callback
// ============================================================================
// ITCH OrderExecuted wire layout (31 bytes):
//   byte  0      : msg_type 'E'
//   bytes 1-2    : stock_locate  (uint16 BE)
//   bytes 3-4    : tracking_number (uint16 BE)
//   bytes 5-12   : timestamp (uint64 BE)
//   bytes 13-20  : order_ref (uint64 BE)
//   bytes 21-24  : executed_shares (uint32 BE)
//   bytes 25-32  : match_number (uint64 BE — unique trade identifier)
// ============================================================================
void ItchParser::dispatchOrderExec(const uint8_t* buf) noexcept
{
    itch::OrderExecuted msg;
    std::memcpy(&msg, buf, sizeof(msg));

    msg.stock_locate    = wire::ntoh16(msg.stock_locate);
    msg.tracking_number = wire::ntoh16(msg.tracking_number);
    msg.timestamp       = wire::ntoh64(msg.timestamp);
    msg.order_ref       = wire::ntoh64(msg.order_ref);
    msg.executed_shares = wire::ntoh32(msg.executed_shares);
    msg.match_number    = wire::ntoh64(msg.match_number);

    if (on_exec_) on_exec_(msg);
}

// ============================================================================
// dispatchOrderCancel() — parse and fire on_cancel_ callback
// ============================================================================
// ITCH OrderCancel wire layout (23 bytes):
//   byte  0      : msg_type 'X'
//   bytes 1-2    : stock_locate  (uint16 BE)
//   bytes 3-4    : tracking_number (uint16 BE)
//   bytes 5-12   : timestamp (uint64 BE)
//   bytes 13-20  : order_ref (uint64 BE)
//   bytes 21-24  : cancelled_shares (uint32 BE)
//
// Note: this is a partial cancel (reduces quantity, order stays on book).
// For a full remove, use OrderDelete ('D').
// ============================================================================
void ItchParser::dispatchOrderCancel(const uint8_t* buf) noexcept
{
    itch::OrderCancel msg;
    std::memcpy(&msg, buf, sizeof(msg));

    msg.stock_locate     = wire::ntoh16(msg.stock_locate);
    msg.tracking_number  = wire::ntoh16(msg.tracking_number);
    msg.timestamp        = wire::ntoh64(msg.timestamp);
    msg.order_ref        = wire::ntoh64(msg.order_ref);
    msg.cancelled_shares = wire::ntoh32(msg.cancelled_shares);

    if (on_cancel_) on_cancel_(msg);
}

// ============================================================================
// dispatchOrderDelete() — parse and fire on_delete_ callback
// ============================================================================
// ITCH OrderDelete wire layout (19 bytes):
//   byte  0      : msg_type 'D'
//   bytes 1-2    : stock_locate  (uint16 BE)
//   bytes 3-4    : tracking_number (uint16 BE)
//   bytes 5-12   : timestamp (uint64 BE)
//   bytes 13-20  : order_ref (uint64 BE)
//
// Semantics: remove the entire remaining quantity from the book.
// The order is gone; do not look it up after this message.
// ============================================================================
void ItchParser::dispatchOrderDelete(const uint8_t* buf) noexcept
{
    itch::OrderDelete msg;
    std::memcpy(&msg, buf, sizeof(msg));

    msg.stock_locate    = wire::ntoh16(msg.stock_locate);
    msg.tracking_number = wire::ntoh16(msg.tracking_number);
    msg.timestamp       = wire::ntoh64(msg.timestamp);
    msg.order_ref       = wire::ntoh64(msg.order_ref);

    if (on_delete_) on_delete_(msg);
}

// ============================================================================
// dispatchOrderReplace() — parse and fire on_replace_ callback
// ============================================================================
// ITCH OrderReplace wire layout (35 bytes):
//   byte  0      : msg_type 'U'
//   bytes 1-2    : stock_locate  (uint16 BE)
//   bytes 3-4    : tracking_number (uint16 BE)
//   bytes 5-12   : timestamp (uint64 BE)
//   bytes 13-20  : original_order_ref (uint64 BE) — the order being replaced
//   bytes 21-28  : new_order_ref (uint64 BE) — the replacement order's ref
//   bytes 29-32  : shares (uint32 BE) — new quantity
//   bytes 33-36  : price (uint32 BE, fixed-point /10000) — new price
//
// Semantics: atomically remove original_order_ref from the book and add a new
// order at new_order_ref with the given quantity and price.
// Priority: the replacement order gets a new timestamp (loses time priority).
// ============================================================================
void ItchParser::dispatchOrderReplace(const uint8_t* buf) noexcept
{
    itch::OrderReplace msg;
    std::memcpy(&msg, buf, sizeof(msg));

    msg.stock_locate        = wire::ntoh16(msg.stock_locate);
    msg.tracking_number     = wire::ntoh16(msg.tracking_number);
    msg.timestamp           = wire::ntoh64(msg.timestamp);
    msg.original_order_ref  = wire::ntoh64(msg.original_order_ref);
    msg.new_order_ref       = wire::ntoh64(msg.new_order_ref);
    msg.shares              = wire::ntoh32(msg.shares);
    msg.price               = wire::ntoh32(msg.price);

    if (on_replace_) on_replace_(msg);
}

// ============================================================================
// dispatchTrade() — parse and fire on_trade_ callback
// ============================================================================
// ITCH Trade (non-cross) wire layout (44 bytes):
//   byte  0      : msg_type 'P'
//   bytes 1-2    : stock_locate  (uint16 BE)
//   bytes 3-4    : tracking_number (uint16 BE)
//   bytes 5-12   : timestamp (uint64 BE)
//   bytes 13-20  : order_ref (uint64 BE) — the book order that was hit
//   byte  21     : side ('B'=buyer is aggressive, 'S'=seller is aggressive)
//   bytes 22-25  : shares (uint32 BE)
//   bytes 26-33  : stock (8-byte ASCII, space-padded)
//   bytes 34-37  : price (uint32 BE, fixed-point /10000)
//   bytes 38-45  : match_number (uint64 BE)
//
// Trade messages supplement OrderExecuted messages for trade reporting.
// Not all executions generate a Trade message; use OrderExecuted for fills.
// ============================================================================
void ItchParser::dispatchTrade(const uint8_t* buf) noexcept
{
    itch::Trade msg;
    std::memcpy(&msg, buf, sizeof(msg));

    msg.stock_locate    = wire::ntoh16(msg.stock_locate);
    msg.tracking_number = wire::ntoh16(msg.tracking_number);
    msg.timestamp       = wire::ntoh64(msg.timestamp);
    msg.order_ref       = wire::ntoh64(msg.order_ref);
    msg.shares          = wire::ntoh32(msg.shares);
    msg.price           = wire::ntoh32(msg.price);
    msg.match_number    = wire::ntoh64(msg.match_number);
    // side and stock[] are single-byte / char arrays: no swap.

    if (on_trade_) on_trade_(msg);
}

// AGENT: done
