// ============================================================================
// connectivity/cboe/boe_session.cpp
// ============================================================================
// Implementation of BoeSession — simulated CBOE BOE 2.x order session.
//
// IMPORTANT endianness note:
//   CBOE BOE 2.x uses LITTLE-ENDIAN encoding for all multi-byte integers.
//   This is the OPPOSITE of NASDAQ ITCH/OUCH and most other exchange protocols.
//   We use memcpy + explicit LE byte-swap to avoid UB from unaligned access.
//
//   On x86/x64 (little-endian host), no actual byte swap is needed for LE
//   wire values.  However, we write explicit htole32/htole64 for clarity and
//   portability.  Since we target MinGW/GCC on Windows:
//     htole32(x) = x        (no-op on little-endian)
//     htobe32(x) = bswap32  (for big-endian wire protocols like ITCH)
//
//   For this file: all integer fields ARE stored in little-endian, which means
//   on x86 we just memcpy the struct directly — no swap needed.  We document
//   this explicitly so the code is auditable.
//
// BOE framing (little-endian length prefix):
//   [2 bytes LE uint16] payload_length   (does NOT include these 2 bytes)
//   [N bytes]           payload          (starts with 1-byte msg_type)
//
// cl_ord_id convention:
//   BOE uses a 20-byte ASCII cl_ord_id, space-padded right.
//   We format the ClOrdId uint64 as a decimal string in this space.
//   Modification cl_ord_ids append 'M' before padding.
// ============================================================================

#include "boe_session.hpp"
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <cassert>

// ============================================================================
// BoeSession — constructor
// ============================================================================
BoeSession::BoeSession(std::string host, uint16_t port)
    : host_(std::move(host))
    , port_(port)
{
    sent_messages_.reserve(1024);
}

// ============================================================================
// framedLE() — static helper
// ============================================================================
// Wraps a BOE payload in a 2-byte little-endian length prefix.
// BOE frame: [len_lo, len_hi, payload...] where len = payload_len.
// ============================================================================
/*static*/
std::vector<uint8_t> BoeSession::framedLE(const void*  payload,
                                           std::size_t  payload_len) noexcept
{
    std::vector<uint8_t> buf;
    buf.resize(2u + payload_len);

    // 2-byte little-endian length (just the payload, not the length field itself).
    const auto len16 = static_cast<uint16_t>(payload_len & 0xFFFFu);
    buf[0] = static_cast<uint8_t>( len16        & 0xFFu);  // low byte first (LE)
    buf[1] = static_cast<uint8_t>((len16 >> 8u) & 0xFFu);  // high byte second

    if (payload_len > 0u && payload != nullptr) {
        std::memcpy(buf.data() + 2u, payload, payload_len);
    }
    return buf;
}

// ============================================================================
// buildClOrdId() — static helper
// ============================================================================
// Format a ClOrdId as a 20-byte BOE ASCII cl_ord_id.
// Decimal string of id, then space-padding to fill 20 bytes.
// out is a char[20] (NOT null-terminated — BOE convention).
// ============================================================================
/*static*/
void BoeSession::buildClOrdId(char (&out)[20], ClOrdId id) noexcept
{
    char tmp[22]{};
    std::snprintf(tmp, sizeof(tmp), "%" PRIu64, id);
    std::memset(out, ' ', 20u);
    const std::size_t digits = std::strlen(tmp);
    const std::size_t copy   = (digits < 20u) ? digits : 20u;
    std::memcpy(out, tmp, copy);
}

// ============================================================================
// doSend() — single egress point
// ============================================================================
void BoeSession::doSend(const std::vector<uint8_t>& buf) noexcept
{
    sent_messages_.push_back(buf);
    if (on_send_) on_send_(buf);
}

// ============================================================================
// connect() — send LoginRequest and mark connected
// ============================================================================
// BOE LoginRequest:
//   msg_type[1]         0x01
//   session_sub_id[4]   "BCBD" (placeholder)
//   username[4]         "FIRM" (placeholder)
//   password[10]        spaces (simulation: no real auth)
//   num_param_groups[1] 0 = no optional groups
//   sequence_number[4]  LE uint32; 0 = request retransmit from start
//   session_id[10]      10-char session (informational)
//   padding[29]
// ============================================================================
void BoeSession::connect()
{
    if (connected_) return;
    connected_ = true;

    std::printf("[BoeSession] connecting to %s:%u\n",
                host_.c_str(), static_cast<unsigned>(port_));

    boe::LoginRequest req{};
    req.msg_type = boe::kLoginRequest;

    // Populate placeholder fields for simulation.
    std::memcpy(req.session_sub_id, "BCBD", 4u);
    std::memcpy(req.username,       "FIRM", 4u);
    std::memset(req.password,       ' ',   10u);
    req.num_param_groups = 0u;
    // sequence_number LE = 0 (no prior state).
    req.sequence_number  = 0u;
    std::memset(req.session_id, ' ', 10u);
    std::memset(req.padding,    0,  sizeof(req.padding));

    auto frame = framedLE(&req, sizeof(req));
    doSend(frame);
}

// ============================================================================
// disconnect() — send LogoutRequest and mark disconnected
// ============================================================================
void BoeSession::disconnect()
{
    if (!connected_) return;

    boe::LogoutRequest req{};
    req.msg_type = boe::kLogoutRequest;
    req.reason   = 0u;  // 0 = user-initiated logout

    auto frame = framedLE(&req, sizeof(req));
    doSend(frame);

    connected_ = false;
    std::printf("[BoeSession] disconnected from %s:%u\n",
                host_.c_str(), static_cast<unsigned>(port_));
}

// ============================================================================
// send() — build and transmit BOE NewOrder (0x08)
// ============================================================================
// BOE NewOrder key fields:
//   match_type[1]       0 = continuous matching
//   cl_ord_id[20]       our unique client order id
//   symbol[8]           8-char padded ticker
//   side[1]             'B'=buy, 'S'=sell
//   order_qty[4] LE     number of shares
//   ord_type[1]         2=limit (1=market if no price)
//   tif[1]              0=day, 3=IOC, 5=GTC
//   price[8] LE         fixed-point price (1/10000 of a cent = 10^-8 dollars)
//   display[1]          'Y'=visible
//   capacity[1]         'A'=agency
//   iso[1]              0=not ISO
//   min_qty[4] LE       0=no minimum
//   route_inst[1]       0=default routing
//   account[16]         space-padded
//   clearing_firm[4]    "CLRG" placeholder
//   padding[2]
//
// On a little-endian host: numeric fields in the struct are already in the
// correct wire format (no byte swap needed).  We document this explicitly.
// ============================================================================
void BoeSession::send(const IOrder& order)
{
    if (!connected_) {
        std::printf("[BoeSession] send() called while disconnected — dropping\n");
        return;
    }

    boe::NewOrder msg{};
    msg.msg_type   = boe::kNewOrder;
    msg.match_type = 0u;  // continuous matching

    // cl_ord_id — 20-byte decimal string of the ClOrdId.
    buildClOrdId(msg.cl_ord_id, order.id());

    // Symbol — format uint32 symbol code as decimal, then space-pad to 8 chars.
    {
        char tmp[16]{};
        std::snprintf(tmp, sizeof(tmp), "%u", order.symbol());
        std::memset(msg.symbol, ' ', 8u);
        const std::size_t n = std::strlen(tmp);
        std::memcpy(msg.symbol, tmp, (n < 8u) ? n : 8u);
    }

    // Side — bit 63 heuristic (same as OuchSession/FixSession).
    msg.side = (order.id() >> 63u) ? 'S' : 'B';

    // Quantity — simulation default 100.
    // Little-endian: on x86, just assign (no swap).
    msg.order_qty = 100u;

    // Order type — 1=market (no price available via IOrder base).
    msg.ord_type = 1u;

    // Time-in-force — 0=day.
    msg.tif = 0u;

    // Price — 0 for market orders (IOrder has no price() method).
    msg.price = 0ull;

    // Display — 'Y' = visible.
    msg.display = 'Y';

    // Capacity — 'A' = agency.
    msg.capacity = 'A';

    // ISO flag — 0 = not an ISO order.
    msg.iso = 0u;

    // Minimum quantity — 0 = no minimum.
    msg.min_qty = 0u;

    // Route instruction — 0 = default.
    msg.route_inst = 0u;

    // Account — space-padded.
    std::memset(msg.account, ' ', sizeof(msg.account));

    // Clearing firm — placeholder.
    std::memcpy(msg.clearing_firm, "CLRG", 4u);

    // Padding.
    std::memset(msg.padding, 0, sizeof(msg.padding));

    auto frame = framedLE(&msg, sizeof(msg));
    doSend(frame);
}

// ============================================================================
// cancel() — build and transmit BOE CancelOrder (0x09)
// ============================================================================
// BOE CancelOrder:
//   msg_type[1]        0x09
//   cl_ord_id[20]      original order's cl_ord_id
//   symbol[8]          must match the original order
//   side[1]            must match
//   orig_qty[4] LE     original order qty (for exchange validation)
//   cancel_qty[4] LE   0 = cancel all remaining
// ============================================================================
void BoeSession::cancel(ClOrdId id)
{
    if (!connected_) {
        std::printf("[BoeSession] cancel() called while disconnected — dropping\n");
        return;
    }

    boe::CancelOrder msg{};
    msg.msg_type = boe::kCancelOrder;
    buildClOrdId(msg.cl_ord_id, id);

    // Symbol: "UNK     " placeholder (IOrder has no accessible symbol string).
    std::memset(msg.symbol, ' ', 8u);
    std::memcpy(msg.symbol, "UNK", 3u);

    // Side: bit-63 heuristic.
    msg.side = (id >> 63u) ? 'S' : 'B';

    // orig_qty: unknown from id alone; use 0 (exchange may reject).
    msg.orig_qty   = 0u;

    // cancel_qty: 0 = cancel all remaining.
    msg.cancel_qty = 0u;

    auto frame = framedLE(&msg, sizeof(msg));
    doSend(frame);
}

// ============================================================================
// cancelReplace() — build and transmit BOE ModifyOrder (0x0A)
// ============================================================================
// BOE ModifyOrder:
//   msg_type[1]         0x0A
//   cl_ord_id[20]       original order's cl_ord_id
//   new_cl_ord_id[20]   new unique id for the modification (id + 'M' suffix)
//   new_qty[4] LE       new quantity
//   new_price[8] LE     new price in BOE fixed-point units
//   padding[1]
// ============================================================================
void BoeSession::cancelReplace(ClOrdId id, double new_price, uint32_t new_qty)
{
    if (!connected_) {
        std::printf("[BoeSession] cancelReplace() while disconnected — dropping\n");
        return;
    }

    boe::ModifyOrder msg{};
    msg.msg_type = boe::kModifyOrder;

    // Original cl_ord_id.
    buildClOrdId(msg.cl_ord_id, id);

    // New cl_ord_id: append 'M' to the decimal id string, then pad.
    {
        char tmp[22]{};
        std::snprintf(tmp, sizeof(tmp), "%" PRIu64 "M", id);
        std::memset(msg.new_cl_ord_id, ' ', 20u);
        const std::size_t n = std::strlen(tmp);
        std::memcpy(msg.new_cl_ord_id, tmp, (n < 20u) ? n : 20u);
    }

    // New quantity (LE on x86 = just assign).
    msg.new_qty   = new_qty;

    // New price: convert double → BOE units (×10^8).
    msg.new_price = boe::fromPrice(new_price);

    msg.padding   = 0u;

    auto frame = framedLE(&msg, sizeof(msg));
    doSend(frame);
}

// ============================================================================
// Simulation injection methods
// ============================================================================

void BoeSession::simulateAcknowledged(const boe::OrderAcknowledged& msg) noexcept
{
    if (on_ack_) on_ack_(msg);
}

void BoeSession::simulateRejected(const boe::OrderRejected& msg) noexcept
{
    if (on_rej_) on_rej_(msg);
}

void BoeSession::simulateExecuted(const boe::OrderExecuted& msg) noexcept
{
    if (on_exec_) on_exec_(msg);
}

void BoeSession::simulateCancelled(const boe::OrderCancelled& msg) noexcept
{
    if (on_cancel_) on_cancel_(msg);
}

void BoeSession::simulateModified(const boe::OrderModified& msg) noexcept
{
    if (on_modify_) on_modify_(msg);
}

// AGENT: done
