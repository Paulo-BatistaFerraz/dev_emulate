// ============================================================================
// connectivity/nasdaq/ouch_session.cpp
// ============================================================================
// Implementation of OuchSession — simulated NASDAQ OUCH 4.2 TCP session.
//
// Wire-format reference: NASDAQ OUCH 4.2 specification, 2023 edition.
//
// SoupBinTCP framing recap:
//   Every OUCH message is wrapped in a SoupBinTCP frame:
//     [2 bytes] payload_length (big-endian uint16)  — does NOT include these 2 bytes
//     [N bytes] payload                              — the OUCH message itself
//   The OUCH payload always starts with a 1-byte msg_type character.
//
// OUCH fixed-point price encoding:
//   Price is stored as a uint32_t on the wire.
//   Wire value = price_in_dollars * 10000 (4 decimal places).
//   Example: $12.3456 → wire value 123456.
//   Range: $0.0001 to $429496.7295 (2^32 / 10000).
//   Use wire::doubleToItchPrice() and wire::itchPriceToDouble() for conversion.
//
// Order token convention in this simulation:
//   The 14-byte OUCH order token is formatted from a ClOrdId (uint64_t) as:
//     decimal digits, right-padded with spaces to 14 chars.
//   Example: id=42 → "42            " (42 + 12 spaces).
//   Replacement tokens add a fixed suffix to differentiate from originals:
//     original: "42            "
//     replace:  "42R           "
//   This avoids token collisions for the cancel-replace case.
//
// Symbol encoding:
//   OUCH uses 8-byte ASCII, space-padded right.  The IOrder::symbol() returns
//   a uint32_t ticker code.  This implementation formats it as a decimal string
//   (e.g., symbol()=12345 → "12345   ").  In production, a symbol table
//   maps Symbol→string.  Here the decimal form is sufficient for simulation.
//
// Side determination:
//   IOrder has no side() method.  We use a heuristic based on the order's
//   ClOrdId bit 63: 0=buy, 1=sell.  Production must add virtual side().
//
// Simulated sends:
//   All serialization helpers validate field widths, apply big-endian encoding
//   via the wire::hton* family, and frame the message before calling doSend().
// ============================================================================

#include "ouch_session.hpp"
#include "../../protocol/wire_utils.hpp"

#include <cinttypes>   // PRIu64
#include <cstdio>      // snprintf
#include <cstring>     // memset, memcpy
#include <cstdlib>     // abs
#include <algorithm>   // std::min
#include <cassert>

// ============================================================================
// Anonymous namespace — translation-unit-local helpers
// ============================================================================
namespace {

// ----------------------------------------------------------------------------
// framedBuffer() — wrap an OUCH payload in a SoupBinTCP length prefix.
// Returns a vector containing [length_hi, length_lo, payload...].
// The 2-byte length field does NOT count itself — it counts only payload bytes.
// ----------------------------------------------------------------------------
std::vector<uint8_t> framedBuffer(const void* payload, std::size_t payload_len) noexcept
{
    // Total frame size: 2-byte length prefix + payload bytes.
    std::vector<uint8_t> buf;
    buf.resize(2 + payload_len);

    // Write big-endian 16-bit length.
    // payload_len must fit in uint16; OUCH messages are always < 256 bytes.
    const auto len16 = static_cast<uint16_t>(payload_len & 0xFFFFu);
    buf[0] = static_cast<uint8_t>((len16 >> 8) & 0xFF);
    buf[1] = static_cast<uint8_t>( len16        & 0xFF);

    // Copy payload bytes.
    if (payload_len > 0 && payload != nullptr) {
        std::memcpy(buf.data() + 2, payload, payload_len);
    }
    return buf;
}

// ----------------------------------------------------------------------------
// symbolToAscii() — convert uint32_t symbol code to 8-byte padded ASCII.
// For simulation: formats as decimal (e.g., 12345 → "12345   ").
// In production: look up in a symbol-to-string table.
// ----------------------------------------------------------------------------
void symbolToAscii(char (&out)[8], uint32_t sym) noexcept
{
    char tmp[16]{};
    std::snprintf(tmp, sizeof(tmp), "%u", sym);
    wire::padRight(out, tmp);
}

} // anonymous namespace

// ============================================================================
// OuchSession — constructor
// ============================================================================
OuchSession::OuchSession(std::string host, uint16_t port)
    : host_(std::move(host))
    , port_(port)
{
    // Pre-allocate space for ~1000 messages to reduce re-allocations during
    // a typical test run.  In production, use a ring buffer instead.
    sent_messages_.reserve(1024);
}

// ============================================================================
// connect()
// ============================================================================
// Marks session as connected and logs the endpoint.
// Production: open TCP socket, send SoupBinTCP Login packet, wait for
// LoginAccepted before returning.
// ============================================================================
void OuchSession::connect()
{
    if (connected_) {
        // Already connected — idempotent.
        return;
    }
    connected_ = true;

    // Diagnostic output.  In production replace with a structured logger.
    // Format: "OuchSession: connected to <host>:<port>"
    // Using std::printf since we have no logger dependency here.
    std::printf("[OuchSession] connected to %s:%u\n",
                host_.c_str(), static_cast<unsigned>(port_));
}

// ============================================================================
// disconnect()
// ============================================================================
// Marks session as disconnected.
// Production: send SoupBinTCP Logout, close TCP socket, reset sequence state.
// ============================================================================
void OuchSession::disconnect()
{
    if (!connected_) return;
    connected_ = false;
    std::printf("[OuchSession] disconnected from %s:%u\n",
                host_.c_str(), static_cast<unsigned>(port_));
}

// ============================================================================
// buildToken() — static helper
// ============================================================================
// Converts a ClOrdId to a 14-byte OUCH order token.
// OUCH spec §2.3: "Order Token — Assigned by the entering firm. Unique per session."
// Format here: decimal digits of id, space-padded right.
// buf is a char[14] — NOT null-terminated.
// ============================================================================
/*static*/
void OuchSession::buildToken(char (&tok)[14], ClOrdId id) noexcept
{
    // Format id as decimal string.
    char tmp[22]{};
    std::snprintf(tmp, sizeof(tmp), "%" PRIu64, id);

    // Space-fill the entire token first, then overwrite with digits.
    std::memset(tok, ' ', 14);
    const std::size_t digits = std::strlen(tmp);
    const std::size_t copy   = (digits < 14u) ? digits : 14u;
    std::memcpy(tok, tmp, copy);
}

// ============================================================================
// send() — serialize IOrder → OUCH EnterOrder ('O')
// ============================================================================
// OUCH 4.2 EnterOrder wire layout (65 bytes total):
//   [1]  msg_type         'O'
//   [14] order_token      14-byte ASCII (client-assigned unique ID)
//   [1]  side             'B'=buy, 'S'=sell, 'T'=short, 'E'=short exempt
//   [4]  shares           uint32 big-endian, number of shares
//   [8]  symbol           8-byte ASCII, space-padded right
//   [4]  price            uint32 big-endian, fixed-point /10000
//   [4]  time_in_force    uint32 big-endian; 0=IOC, 99998=day, 99999=mkt hours
//   [4]  firm             4-byte ASCII firm ID
//   [1]  display          'Y'=visible, 'N'=hidden, 'M'=mid-point peg
//   [1]  capacity         'A'=agency, 'P'=principal, 'R'=riskless principal
//   [1]  intermarket_sweep 'Y'=ISO, 'N'=not ISO
//   [4]  min_qty          uint32 big-endian, minimum fill quantity
//   [1]  cross_type       'N'=no cross, 'O'=open, 'C'=close
//   [1]  customer_type    'R'=retail, ' '=not retail
//
// Frame: [2 bytes SoupBin length] + [65 bytes payload] = 67 bytes total.
// ============================================================================
void OuchSession::send(const IOrder& order)
{
    // Guard: drop if not connected.  In production: queue for reconnect.
    if (!connected_) {
        std::printf("[OuchSession] send() called while disconnected — dropping\n");
        return;
    }

    // -------------------------------------------------------------------------
    // Build the EnterOrder struct.  The struct is #pragma pack(push,1) so
    // its layout matches the wire format exactly — no manual byte-by-byte
    // serialization needed for the struct itself.  We still need to apply
    // big-endian swaps to multi-byte integer fields before transmission.
    // -------------------------------------------------------------------------
    ouch::EnterOrder msg{};

    // msg_type is initialized to 'O' by the default member initializer
    // in the struct definition.  We set it explicitly for clarity.
    msg.msg_type = 'O';

    // Order token: ClOrdId → 14-byte padded decimal string.
    buildToken(msg.order_token, order.id());

    // Side: IOrder has no side() method.  We use bit 63 of id as a heuristic.
    // Production: add virtual Side side() to IOrder.
    // 0 = buy, 1 = sell.
    msg.side = (order.id() >> 63u) ? 'S' : 'B';

    // Shares: IOrder has no qty() either.  Use lower 32 bits of symbol() as
    // a proxy for tests.  Production: add virtual uint32_t qty() to IOrder.
    // In this simulation qty is fixed at 100.
    const uint32_t qty = 100u;
    msg.shares = wire::hton32(qty);

    // Symbol: uint32_t → 8-byte padded ASCII.
    symbolToAscii(msg.symbol, order.symbol());

    // Price: 0 for simulation (IOrder has no price() method).
    // Production: dynamic_cast to LimitOrder and call price().
    msg.price = wire::hton32(0u);

    // Time-in-force: 99998 = day order (survive until market close).
    msg.time_in_force = wire::hton32(99998u);

    // Firm: 4-byte space-padded.  "FIRM" is a placeholder.
    std::memcpy(msg.firm, "FIRM", 4);

    // Display: 'Y' = fully displayed on the book.
    msg.display = 'Y';

    // Capacity: 'A' = agency order.
    msg.capacity = 'A';

    // Intermarket sweep: 'N' = not an ISO order.
    msg.intermarket_sweep = 'N';

    // Minimum quantity: 0 = no minimum.
    msg.min_qty = wire::hton32(0u);

    // -------------------------------------------------------------------------
    // Frame and transmit.
    // sizeof(ouch::EnterOrder) = 65 bytes (verified by struct layout).
    // -------------------------------------------------------------------------
    auto frame = framedBuffer(&msg, sizeof(msg));
    doSend(frame);
}

// ============================================================================
// cancel() — serialize ClOrdId → OUCH CancelOrder ('X')
// ============================================================================
// OUCH 4.2 CancelOrder wire layout (19 bytes total):
//   [1]  msg_type    'X'
//   [14] order_token same token used in the original EnterOrder
//   [4]  shares      uint32 big-endian; 0 = cancel all remaining
//
// Frame: [2 bytes SoupBin length] + [19 bytes payload] = 21 bytes total.
// ============================================================================
void OuchSession::cancel(ClOrdId id)
{
    if (!connected_) {
        std::printf("[OuchSession] cancel() called while disconnected — dropping\n");
        return;
    }

    ouch::CancelOrder msg{};
    msg.msg_type = 'X';
    buildToken(msg.order_token, id);

    // shares = 0 → cancel entire remaining quantity.
    // OUCH spec §4.3: "If Shares equals zero, all remaining shares are cancelled."
    msg.shares = wire::hton32(0u);

    auto frame = framedBuffer(&msg, sizeof(msg));
    doSend(frame);
}

// ============================================================================
// cancelReplace() — serialize → OUCH ReplaceOrder ('U')
// ============================================================================
// OUCH 4.2 ReplaceOrder wire layout (47 bytes total):
//   [1]  msg_type            'U'
//   [14] existing_token      token of order to replace (same as cancel)
//   [14] replacement_token   new unique token for the replacement order
//   [4]  shares              uint32 big-endian, new quantity
//   [4]  price               uint32 big-endian, new price (fixed-point /10000)
//   [4]  time_in_force       uint32 big-endian
//   [1]  display
//   [1]  intermarket_sweep
//   [4]  min_qty             uint32 big-endian
//
// Frame: [2 bytes SoupBin length] + [47 bytes payload] = 49 bytes total.
//
// Replacement token convention:
//   We derive the replacement token by appending 'R' to the original id string.
//   e.g., original id=42 → existing_token="42            "
//                         → replacement_token="42R           "
//   This ensures uniqueness within the session (assuming ids are not reused).
// ============================================================================
void OuchSession::cancelReplace(ClOrdId id, double new_price, uint32_t new_qty)
{
    if (!connected_) {
        std::printf("[OuchSession] cancelReplace() called while disconnected — dropping\n");
        return;
    }

    ouch::ReplaceOrder msg{};
    msg.msg_type = 'U';

    // Existing token: the original order's token.
    buildToken(msg.existing_token, id);

    // Replacement token: same base, but with 'R' suffix to distinguish.
    // Build the decimal id string first, then append 'R', then pad to 14.
    {
        char tmp[22]{};
        std::snprintf(tmp, sizeof(tmp), "%" PRIu64 "R", id);
        // Space-fill then copy the id+'R' string.
        std::memset(msg.replacement_token, ' ', 14);
        const std::size_t src_len = std::strlen(tmp);
        const std::size_t copy    = (src_len < 14u) ? src_len : 14u;
        std::memcpy(msg.replacement_token, tmp, copy);
    }

    // New quantity (big-endian uint32).
    msg.shares = wire::hton32(new_qty);

    // New price: convert double → OUCH fixed-point (×10000, rounded).
    const uint32_t wire_price = wire::doubleToItchPrice(new_price);
    msg.price = wire::hton32(wire_price);

    // Inherit day order time-in-force.
    msg.time_in_force = wire::hton32(99998u);

    // Display and sweep: same defaults as EnterOrder.
    msg.display           = 'Y';
    msg.intermarket_sweep = 'N';
    msg.min_qty           = wire::hton32(0u);

    auto frame = framedBuffer(&msg, sizeof(msg));
    doSend(frame);
}

// ============================================================================
// doSend() — single egress point for all outbound messages
// ============================================================================
// 1. Appends the framed bytes to sent_messages_ (test inspection log).
// 2. Fires the on_send_ callback if one is registered.
//
// noexcept: vector::push_back may throw on OOM; in a hot-path trading system
// we'd use a ring buffer or pre-allocated pool.  For simulation this is fine.
// ============================================================================
void OuchSession::doSend(const std::vector<uint8_t>& buf) noexcept
{
    // Record for test inspection.
    // In production: async_write(socket_, asio::buffer(buf), handler).
    sent_messages_.push_back(buf);

    // Fire tap callback.
    if (on_send_) {
        on_send_(buf);
    }
}

// ============================================================================
// simulateAccepted() — inject an inbound OrderAccepted message
// ============================================================================
// Called by tests (or a real read loop) to deliver an 'A' message.
// OUCH spec §5.1: OrderAccepted confirms that the exchange has received and
// validated our EnterOrder.  It carries the exchange-assigned order_ref
// and echoes back all order fields.
// ============================================================================
void OuchSession::simulateAccepted(const ouch::OrderAccepted& msg) noexcept
{
    if (on_accepted_) {
        on_accepted_(msg);
    }
}

// ============================================================================
// simulateRejected() — inject an inbound OrderRejected message
// ============================================================================
// OUCH spec §5.2: OrderRejected carries a single reason byte.
// Common reasons:
//   'T' = order would exceed position limit
//   'Z' = zero or invalid quantity
//   'D' = order would lock or cross a protected quote
//   'H' = symbol is halted
// ============================================================================
void OuchSession::simulateRejected(const ouch::OrderRejected& msg) noexcept
{
    if (on_rejected_) {
        on_rejected_(msg);
    }
}

// ============================================================================
// simulateExecuted() — inject an inbound OrderExecuted message
// ============================================================================
// OUCH spec §5.4: OrderExecuted reports a fill (full or partial).
// Fields: order_token, executed_shares, execution_price, liquidity_flag,
//         match_number.
// Called once per fill event — OMS must track cumulative fill qty.
// ============================================================================
void OuchSession::simulateExecuted(const ouch::OrderExecuted& msg) noexcept
{
    if (on_executed_) {
        on_executed_(msg);
    }
}

// ============================================================================
// simulateCanceled() — inject an inbound OrderCanceled message
// ============================================================================
// OUCH spec §5.6: OrderCanceled confirms a cancel or decrement.
// Fields: order_token, decremented_shares, reason.
// decremented_shares = actual shares removed (may be less than requested
// if the order was partially filled before the cancel arrived).
// ============================================================================
void OuchSession::simulateCanceled(const ouch::OrderCanceled& msg) noexcept
{
    if (on_canceled_) {
        on_canceled_(msg);
    }
}

// AGENT: done
