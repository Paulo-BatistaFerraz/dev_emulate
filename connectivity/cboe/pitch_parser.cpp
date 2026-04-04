// ============================================================================
// connectivity/cboe/pitch_parser.cpp
// ============================================================================
// Implementation of PitchParser — CBOE PITCH 2.x binary market data parser.
//
// Endianness note:
//   PITCH 2.x uses LITTLE-ENDIAN encoding for all multi-byte integers.
//   On x86/x64 (little-endian host): memcpy into struct gives correct values
//   immediately, so we SKIP byte-swapping on LE hosts.
//
//   We use the compile-time MDFH_BIG_ENDIAN macro (from wire_utils.hpp) to
//   conditionally apply __builtin_bswap*.  On x86/x64 (our target) the swaps
//   compile away entirely.
//
// parsePacket() algorithm:
//   1. Validate: need at least 8 bytes for the SUH.
//   2. Read the SUH (byte-swap sequence on big-endian host).
//   3. Walk msg_count messages using 2-byte frame headers.
//   4. For each message: read MsgHeader (length + type), call dispatch().
//   5. Return total dispatched.
//
// dispatch() routes to per-type helpers.  Each helper:
//   1. Checks len >= sizeof(struct).
//   2. memcpy into local struct.
//   3. Applies LE→host swaps if on a big-endian host (no-op on x86).
//   4. Calls the callback if set.
//
// Byte-swap macro used below:
//   LE16(x) — convert from wire LE to host; no-op on LE hosts.
//   LE32(x) — same for 32-bit.
//   LE64(x) — same for 64-bit.
// ============================================================================

#include "pitch_parser.hpp"
#include "../../protocol/wire_utils.hpp"
#include <cstring>

// ============================================================================
// Byte-swap macros for LITTLE-ENDIAN wire fields.
// On a little-endian host (MDFH_BIG_ENDIAN==0): all are identity (no-op).
// On a big-endian host: swap bytes.
// ============================================================================
#if MDFH_BIG_ENDIAN
#   define LE16(x) __builtin_bswap16(x)
#   define LE32(x) __builtin_bswap32(x)
#   define LE64(x) __builtin_bswap64(x)
#else
#   define LE16(x) (x)
#   define LE32(x) (x)
#   define LE64(x) (x)
#endif

// ============================================================================
// parsePacket() — process one UDP datagram
// ============================================================================
int PitchParser::parsePacket(const uint8_t* buf, std::size_t len) noexcept
{
    // Need at least the 8-byte Sequenced Unit Header.
    if (len < sizeof(pitch::SuhHeader)) return 0;

    // -------------------------------------------------------------------------
    // Read and (conditionally) byte-swap the SUH.
    // -------------------------------------------------------------------------
    pitch::SuhHeader suh;
    std::memcpy(&suh, buf, sizeof(suh));
    // hdr_length, msg_count, unit, reserved are single bytes: no swap.
    // sequence is uint32 LE.
    suh.sequence = LE32(suh.sequence);

    last_seq_ = suh.sequence;

    // -------------------------------------------------------------------------
    // Walk messages.
    // Each message: [1-byte length] [1-byte type] [payload...]
    // where 'length' includes both the length byte itself and the type byte.
    // So payload_len = suh_msg_header.length - 2.
    // -------------------------------------------------------------------------
    const uint8_t* ptr        = buf + sizeof(pitch::SuhHeader);
    const uint8_t* end        = buf + len;
    int            dispatched = 0;

    for (uint8_t i = 0; i < suh.msg_count; ++i) {
        // Need 2 bytes for the message frame header.
        if (ptr + sizeof(pitch::MsgHeader) > end) break;

        pitch::MsgHeader mhdr;
        std::memcpy(&mhdr, ptr, sizeof(mhdr));
        ptr += sizeof(mhdr);

        // Payload length = message length - 2 (frame header bytes).
        if (mhdr.length < 2u) break;
        const std::size_t payload_len =
            static_cast<std::size_t>(mhdr.length - 2u);

        // Validate payload fits.
        if (ptr + payload_len > end) break;

        // Dispatch.
        if (dispatch(mhdr.msg_type, ptr, payload_len)) {
            ++dispatched;
        } else {
            ++unknown_count_;
        }

        ptr += payload_len;
    }

    return dispatched;
}

// ============================================================================
// dispatch() — route to per-type handler
// ============================================================================
bool PitchParser::dispatch(uint8_t        msg_type,
                            const uint8_t* payload,
                            std::size_t    payload_len) noexcept
{
    switch (msg_type) {
    case pitch::kAddOrderLong:
        dispatchAddLong(payload, payload_len);
        break;
    case pitch::kAddOrderShort:
        dispatchAddShort(payload, payload_len);
        break;
    case pitch::kAddOrderExpanded:
        dispatchAddExpanded(payload, payload_len);
        break;
    case pitch::kOrderExecutedLong:
        dispatchExecLong(payload, payload_len);
        break;
    case pitch::kOrderExecutedShort:
        dispatchExecShort(payload, payload_len);
        break;
    case pitch::kReduceOrderLong:
        dispatchReduceLong(payload, payload_len);
        break;
    case pitch::kReduceOrderShort:
        dispatchReduceShort(payload, payload_len);
        break;
    case pitch::kDeleteOrder:
        dispatchDeleteOrder(payload, payload_len);
        break;
    case pitch::kModifyOrderLong:
        dispatchModifyLong(payload, payload_len);
        break;
    case pitch::kModifyOrderShort:
        dispatchModifyShort(payload, payload_len);
        break;
    case pitch::kTradeLong:
        dispatchTradeLong(payload, payload_len);
        break;
    case pitch::kTradeShort:
        dispatchTradeShort(payload, payload_len);
        break;
    case pitch::kTradingStatus:
        dispatchTradingStatus(payload, payload_len);
        break;
    case pitch::kUnitClear:
        dispatchUnitClear(payload, payload_len);
        break;
    case pitch::kGapMsg:
        dispatchGapMsg(payload, payload_len);
        break;
    default:
        return false;
    }
    ++parsed_count_;
    return true;
}

// ============================================================================
// dispatchAddLong() — 0x20 AddOrderLong
// ============================================================================
// Payload: 32 bytes.
// timestamp[8] order_id[8] side[1] qty[4] symbol[6] price[8] add_flags[1]
// Total = 36 - 2 (frame) - 2 (type in struct) = 32 payload bytes.
// Wait — the struct includes all fields after the MsgHeader.  The struct itself
// is 32 bytes; we check len >= sizeof(struct).
// ============================================================================
void PitchParser::dispatchAddLong(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pitch::AddOrderLong)) return;

    pitch::AddOrderLong msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.timestamp = LE64(msg.timestamp);
    msg.order_id  = LE64(msg.order_id);
    msg.qty       = LE32(msg.qty);
    msg.price     = LE64(msg.price);
    // side, symbol[6], add_flags: single bytes / char arrays.

    if (on_add_long_) on_add_long_(msg);
}

// ============================================================================
// dispatchAddShort() — 0x21 AddOrderShort
// ============================================================================
// Payload: 22 bytes.
// timestamp[8] order_id[8] side[1] qty[2] symbol[6] price[4]
// Short form: qty is uint16, price is uint32 (/100 in cents).
// ============================================================================
void PitchParser::dispatchAddShort(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pitch::AddOrderShort)) return;

    pitch::AddOrderShort msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.timestamp = LE64(msg.timestamp);
    msg.order_id  = LE64(msg.order_id);
    msg.qty       = LE16(msg.qty);
    msg.price     = LE32(msg.price);

    if (on_add_short_) on_add_short_(msg);
}

// ============================================================================
// dispatchAddExpanded() — 0x22 AddOrderExpanded
// ============================================================================
// Payload: 40 bytes.
// Same as AddOrderLong + 4-byte participant_id.
// symbol is 8 bytes in expanded form (instead of 6).
// ============================================================================
void PitchParser::dispatchAddExpanded(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pitch::AddOrderExpanded)) return;

    pitch::AddOrderExpanded msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.timestamp = LE64(msg.timestamp);
    msg.order_id  = LE64(msg.order_id);
    msg.qty       = LE32(msg.qty);
    msg.price     = LE64(msg.price);
    // participant_id[4]: char array, no swap.

    if (on_add_exp_) on_add_exp_(msg);
}

// ============================================================================
// dispatchExecLong() — 0x24 OrderExecutedLong
// ============================================================================
// Payload: 36 bytes.
// timestamp[8] order_id[8] executed_qty[4] exec_id[8] exec_price[8] trade_flags[1]
// ============================================================================
void PitchParser::dispatchExecLong(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pitch::OrderExecutedLong)) return;

    pitch::OrderExecutedLong msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.timestamp    = LE64(msg.timestamp);
    msg.order_id     = LE64(msg.order_id);
    msg.executed_qty = LE32(msg.executed_qty);
    msg.exec_id      = LE64(msg.exec_id);
    msg.exec_price   = LE64(msg.exec_price);

    if (on_exec_long_) on_exec_long_(msg);
}

// ============================================================================
// dispatchExecShort() — 0x25 OrderExecutedShort
// ============================================================================
// Payload: 20 bytes.
// timestamp[8] order_id[8] executed_qty[2] exec_price[4]
// ============================================================================
void PitchParser::dispatchExecShort(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pitch::OrderExecutedShort)) return;

    pitch::OrderExecutedShort msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.timestamp    = LE64(msg.timestamp);
    msg.order_id     = LE64(msg.order_id);
    msg.executed_qty = LE16(msg.executed_qty);
    msg.exec_price   = LE32(msg.exec_price);

    if (on_exec_short_) on_exec_short_(msg);
}

// ============================================================================
// dispatchReduceLong() — 0x26 ReduceOrderLong
// ============================================================================
// Payload: 20 bytes.
// Decrements the visible quantity of an existing order.
// ============================================================================
void PitchParser::dispatchReduceLong(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pitch::ReduceOrderLong)) return;

    pitch::ReduceOrderLong msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.timestamp    = LE64(msg.timestamp);
    msg.order_id     = LE64(msg.order_id);
    msg.cancelled_qty= LE32(msg.cancelled_qty);

    if (on_red_long_) on_red_long_(msg);
}

// ============================================================================
// dispatchReduceShort() — 0x27 ReduceOrderShort
// ============================================================================
// Payload: 18 bytes.
void PitchParser::dispatchReduceShort(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pitch::ReduceOrderShort)) return;

    pitch::ReduceOrderShort msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.timestamp    = LE64(msg.timestamp);
    msg.order_id     = LE64(msg.order_id);
    msg.cancelled_qty= LE16(msg.cancelled_qty);

    if (on_red_short_) on_red_short_(msg);
}

// ============================================================================
// dispatchDeleteOrder() — 0x28 DeleteOrder
// ============================================================================
// Payload: 16 bytes.
// Remove the entire remaining quantity of order_id from the book.
// ============================================================================
void PitchParser::dispatchDeleteOrder(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pitch::DeleteOrder)) return;

    pitch::DeleteOrder msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.timestamp = LE64(msg.timestamp);
    msg.order_id  = LE64(msg.order_id);

    if (on_delete_) on_delete_(msg);
}

// ============================================================================
// dispatchModifyLong() — 0x29 ModifyOrderLong
// ============================================================================
// Payload: 24 bytes.
// Changes price and/or quantity of an existing order (loses time priority).
// ============================================================================
void PitchParser::dispatchModifyLong(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pitch::ModifyOrderLong)) return;

    pitch::ModifyOrderLong msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.timestamp = LE64(msg.timestamp);
    msg.order_id  = LE64(msg.order_id);
    msg.new_qty   = LE32(msg.new_qty);
    msg.new_price = LE64(msg.new_price);

    if (on_mod_long_) on_mod_long_(msg);
}

// ============================================================================
// dispatchModifyShort() — 0x2A ModifyOrderShort
// ============================================================================
// Payload: 20 bytes.
void PitchParser::dispatchModifyShort(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pitch::ModifyOrderShort)) return;

    pitch::ModifyOrderShort msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.timestamp = LE64(msg.timestamp);
    msg.order_id  = LE64(msg.order_id);
    msg.new_qty   = LE16(msg.new_qty);
    msg.new_price = LE32(msg.new_price);

    if (on_mod_short_) on_mod_short_(msg);
}

// ============================================================================
// dispatchTradeLong() — 0x2B TradeLong
// ============================================================================
// Payload: 36 bytes.
// Non-book or cross trade.  May not correspond to a resting order.
// ============================================================================
void PitchParser::dispatchTradeLong(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pitch::TradeLong)) return;

    pitch::TradeLong msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.timestamp = LE64(msg.timestamp);
    msg.order_id  = LE64(msg.order_id);
    msg.qty       = LE32(msg.qty);
    msg.price     = LE64(msg.price);
    msg.exec_id   = LE64(msg.exec_id);

    if (on_trade_long_) on_trade_long_(msg);
}

// ============================================================================
// dispatchTradeShort() — 0x2C TradeShort
// ============================================================================
// Payload: 26 bytes.
void PitchParser::dispatchTradeShort(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pitch::TradeShort)) return;

    pitch::TradeShort msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.timestamp   = LE64(msg.timestamp);
    msg.order_id    = LE64(msg.order_id);
    msg.qty         = LE16(msg.qty);
    msg.price       = LE32(msg.price);
    msg.exec_id_low = LE32(msg.exec_id_low);

    if (on_trade_sh_) on_trade_sh_(msg);
}

// ============================================================================
// dispatchTradingStatus() — 0x2E TradingStatus
// ============================================================================
// Payload: 16 bytes.
// Symbol-level status: trading, halted, paused, auction.
// ============================================================================
void PitchParser::dispatchTradingStatus(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pitch::TradingStatus)) return;

    pitch::TradingStatus msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.timestamp = LE64(msg.timestamp);
    // symbol[6], trading_status, reg_sho_action: char fields, no swap.

    if (on_trading_st_) on_trading_st_(msg);
}

// ============================================================================
// dispatchUnitClear() — 0x97 UnitClear
// ============================================================================
// Payload: 7 bytes.
// Indicates a unit is being cleared (retransmit start).  Downstream should
// clear the order book for this unit and rebuild from scratch.
// ============================================================================
void PitchParser::dispatchUnitClear(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pitch::UnitClear)) return;

    pitch::UnitClear msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.timestamp = LE64(msg.timestamp);

    if (on_unit_clear_) on_unit_clear_(msg);
}

// ============================================================================
// dispatchGapMsg() — 0xBC GapMsg
// ============================================================================
// Payload: 9 bytes.
// Exchange detected and is reporting a gap.  gap_count = number of messages lost.
// ============================================================================
void PitchParser::dispatchGapMsg(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pitch::GapMsg)) return;

    pitch::GapMsg msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.timestamp = LE64(msg.timestamp);
    msg.gap_count = LE32(msg.gap_count);

    if (on_gap_) on_gap_(msg);
}

// Undefine macros to avoid polluting later translation units.
#undef LE16
#undef LE32
#undef LE64

// AGENT: done
