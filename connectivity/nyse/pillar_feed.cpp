// ============================================================================
// connectivity/nyse/pillar_feed.cpp
// ============================================================================
// Implementation of PillarFeedParser — NYSE Pillar binary market data parser.
//
// Byte-swap notes:
//   All Pillar numeric fields are big-endian on the wire.
//   We use __builtin_bswap* after memcpy to stay UB-free on strict-alignment
//   platforms.  On x86/x64 (our target), these compile to BSWAP instructions.
//
// parsePacket() algorithm:
//   1. Validate: need at least sizeof(ChannelHeader) bytes.
//   2. Read and byte-swap the channel header.
//   3. Walk msg_count messages:
//      a. Read 3-byte MsgFrame (2-byte length, 1-byte type).
//      b. Advance past frame header.
//      c. Remaining payload = msg_len - 1 (type byte is included in msg_len).
//      d. Call dispatch(msg_type, payload, payload_len).
//   4. Return total dispatched.
//
// dispatch() routes by msg_type to per-type helpers, each of which:
//   1. Validates len >= sizeof(struct).
//   2. memcpy into local struct.
//   3. Byte-swaps all multi-byte fields.
//   4. Calls the corresponding callback if set.
// ============================================================================

#include "pillar_feed.hpp"
#include <cstring>

// ============================================================================
// parsePacket() — process one UDP datagram
// ============================================================================
int PillarFeedParser::parsePacket(const uint8_t* buf, std::size_t len) noexcept
{
    // Need at least the 10-byte channel header.
    if (len < sizeof(pillar::ChannelHeader)) return 0;

    // -------------------------------------------------------------------------
    // Read and byte-swap the channel header.
    // -------------------------------------------------------------------------
    pillar::ChannelHeader hdr;
    std::memcpy(&hdr, buf, sizeof(hdr));
    hdr.channel_id = __builtin_bswap16(hdr.channel_id);
    hdr.seq_num    = __builtin_bswap32(hdr.seq_num);
    hdr.msg_count  = __builtin_bswap16(hdr.msg_count);
    hdr.timestamp  = __builtin_bswap16(hdr.timestamp);

    last_seq_num_  = hdr.seq_num;

    // -------------------------------------------------------------------------
    // Walk messages.
    // -------------------------------------------------------------------------
    const uint8_t* ptr       = buf + sizeof(pillar::ChannelHeader);
    const uint8_t* end       = buf + len;
    int            dispatched = 0;

    for (uint16_t i = 0; i < hdr.msg_count; ++i) {
        // Need at least the 3-byte frame header (2 len + 1 type).
        if (ptr + sizeof(pillar::MsgFrame) > end) break;

        pillar::MsgFrame frame;
        std::memcpy(&frame, ptr, sizeof(frame));
        frame.msg_len = __builtin_bswap16(frame.msg_len);
        // msg_type is 1 byte: no swap.

        ptr += sizeof(frame);   // advance past the frame header

        // Payload length = msg_len - 1 (the type byte is included in msg_len).
        if (frame.msg_len < 1u) break;
        const std::size_t payload_len =
            static_cast<std::size_t>(frame.msg_len - 1u);

        // Validate payload fits in buffer.
        if (ptr + payload_len > end) break;

        // Dispatch message.
        if (dispatch(frame.msg_type, ptr, payload_len)) {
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
bool PillarFeedParser::dispatch(uint8_t        msg_type,
                                const uint8_t* payload,
                                std::size_t    payload_len) noexcept
{
    switch (msg_type) {
    case pillar::kMsgSeqReset:
        dispatchSeqReset(payload, payload_len);
        break;
    case pillar::kMsgSystemStatus:
        dispatchSystemStatus(payload, payload_len);
        break;
    case pillar::kMsgAddOrderShort:
        dispatchAddShort(payload, payload_len);
        break;
    case pillar::kMsgAddOrderLong:
        dispatchAddLong(payload, payload_len);
        break;
    case pillar::kMsgModifyShort:
        dispatchModifyShort(payload, payload_len);
        break;
    case pillar::kMsgModifyLong:
        dispatchModifyLong(payload, payload_len);
        break;
    case pillar::kMsgDeleteOrder:
        dispatchDeleteOrder(payload, payload_len);
        break;
    case pillar::kMsgTradeShort:
        dispatchTradeShort(payload, payload_len);
        break;
    case pillar::kMsgTradeLong:
        dispatchTradeLong(payload, payload_len);
        break;
    case pillar::kMsgTradingStatus:
        dispatchTradingStatus(payload, payload_len);
        break;
    case pillar::kMsgSecurityDir:
        dispatchSecurityDir(payload, payload_len);
        break;
    default:
        return false;   // unknown type
    }
    ++parsed_count_;
    return true;
}

// ============================================================================
// dispatchSeqReset() — 0x01 SequenceNumberReset
// ============================================================================
// Payload: 8 bytes (SeqReset struct).
// next_seq_num: the first sequence number in the new series.
// ============================================================================
void PillarFeedParser::dispatchSeqReset(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pillar::SeqReset)) return;

    pillar::SeqReset msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.next_seq_num = __builtin_bswap32(msg.next_seq_num);
    // reserved field: no swap needed.

    if (on_seq_reset_) on_seq_reset_(msg);
}

// ============================================================================
// dispatchSystemStatus() — 0x02 SystemStatus
// ============================================================================
// Payload: 8 bytes.
// status: 'O'=market open, 'C'=market closed, 'H'=halt, 'R'=resume.
// ============================================================================
void PillarFeedParser::dispatchSystemStatus(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pillar::SystemStatus)) return;

    pillar::SystemStatus msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.timestamp = __builtin_bswap32(msg.timestamp);
    // status and padding are single bytes: no swap.

    if (on_sys_status_) on_sys_status_(msg);
}

// ============================================================================
// dispatchAddShort() — 0x10 AddOrderShort
// ============================================================================
// Payload: 22 bytes.
// Price is in cents (divide by 100 for dollars).
// Qty is uint16 (max 65535 shares in short form).
// ============================================================================
void PillarFeedParser::dispatchAddShort(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pillar::AddOrderShort)) return;

    pillar::AddOrderShort msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.timestamp = __builtin_bswap32(msg.timestamp);
    msg.order_id  = __builtin_bswap64(msg.order_id);
    msg.qty       = __builtin_bswap16(msg.qty);
    msg.price     = __builtin_bswap32(msg.price);
    // side and symbol[5] are char arrays: no swap.

    if (on_add_short_) on_add_short_(msg);
}

// ============================================================================
// dispatchAddLong() — 0x11 AddOrderLong
// ============================================================================
// Payload: 32 bytes.
// Price is in 100ths of a cent (divide by 10000 for dollars).
// ============================================================================
void PillarFeedParser::dispatchAddLong(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pillar::AddOrderLong)) return;

    pillar::AddOrderLong msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.timestamp = __builtin_bswap32(msg.timestamp);
    msg.order_id  = __builtin_bswap64(msg.order_id);
    msg.qty       = __builtin_bswap32(msg.qty);
    msg.price     = __builtin_bswap64(msg.price);

    if (on_add_long_) on_add_long_(msg);
}

// ============================================================================
// dispatchModifyShort() — 0x20 ModifyOrderShort
// ============================================================================
// Payload: 16 bytes.
// Modifies the quantity (and optionally price) of an existing order.
// ============================================================================
void PillarFeedParser::dispatchModifyShort(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pillar::ModifyOrderShort)) return;

    pillar::ModifyOrderShort msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.timestamp = __builtin_bswap32(msg.timestamp);
    msg.order_id  = __builtin_bswap64(msg.order_id);
    msg.new_qty   = __builtin_bswap16(msg.new_qty);
    msg.new_price = __builtin_bswap32(msg.new_price);

    if (on_mod_short_) on_mod_short_(msg);
}

// ============================================================================
// dispatchModifyLong() — 0x21 ModifyOrderLong
// ============================================================================
void PillarFeedParser::dispatchModifyLong(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pillar::ModifyOrderLong)) return;

    pillar::ModifyOrderLong msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.timestamp = __builtin_bswap32(msg.timestamp);
    msg.order_id  = __builtin_bswap64(msg.order_id);
    msg.new_qty   = __builtin_bswap32(msg.new_qty);
    msg.new_price = __builtin_bswap64(msg.new_price);

    if (on_mod_long_) on_mod_long_(msg);
}

// ============================================================================
// dispatchDeleteOrder() — 0x30 DeleteOrder
// ============================================================================
// Payload: 12 bytes.
// Remove the entire remaining quantity of order_id from the book.
// ============================================================================
void PillarFeedParser::dispatchDeleteOrder(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pillar::DeleteOrder)) return;

    pillar::DeleteOrder msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.timestamp = __builtin_bswap32(msg.timestamp);
    msg.order_id  = __builtin_bswap64(msg.order_id);

    if (on_delete_) on_delete_(msg);
}

// ============================================================================
// dispatchTradeShort() — 0x40 TradeShort
// ============================================================================
// Payload: 26 bytes.
// Non-book trade event (e.g., internalized, away market, or crossing).
// ============================================================================
void PillarFeedParser::dispatchTradeShort(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pillar::TradeShort)) return;

    pillar::TradeShort msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.timestamp = __builtin_bswap32(msg.timestamp);
    msg.trade_id  = __builtin_bswap64(msg.trade_id);
    msg.qty       = __builtin_bswap16(msg.qty);
    msg.price     = __builtin_bswap32(msg.price);
    // symbol[5], aggressor: char arrays / single byte — no swap.

    if (on_trade_sh_) on_trade_sh_(msg);
}

// ============================================================================
// dispatchTradeLong() — 0x41 TradeLong
// ============================================================================
void PillarFeedParser::dispatchTradeLong(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pillar::TradeLong)) return;

    pillar::TradeLong msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.timestamp = __builtin_bswap32(msg.timestamp);
    msg.trade_id  = __builtin_bswap64(msg.trade_id);
    msg.qty       = __builtin_bswap32(msg.qty);
    msg.price     = __builtin_bswap64(msg.price);

    if (on_trade_lo_) on_trade_lo_(msg);
}

// ============================================================================
// dispatchTradingStatus() — 0x50 TradingStatus
// ============================================================================
// Payload: 16 bytes.
// status: 'T'=trading, 'H'=halted, 'P'=paused, 'B'=break (auction boundary).
// reason: 3-byte code, e.g., "REG"=regulatory, "OPS"=operational.
// ============================================================================
void PillarFeedParser::dispatchTradingStatus(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pillar::TradingStatus)) return;

    pillar::TradingStatus msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.timestamp = __builtin_bswap32(msg.timestamp);
    // symbol[8], status, reason[3]: char arrays — no swap.

    if (on_trading_st_) on_trading_st_(msg);
}

// ============================================================================
// dispatchSecurityDir() — 0x51 SecurityDirectory
// ============================================================================
// Payload: 32 bytes.
// Reference data: symbol, ISIN, round lot size.
// Sent at session open and on request.
// ============================================================================
void PillarFeedParser::dispatchSecurityDir(const uint8_t* p, std::size_t len) noexcept
{
    if (len < sizeof(pillar::SecurityDirectory)) return;

    pillar::SecurityDirectory msg;
    std::memcpy(&msg, p, sizeof(msg));
    msg.round_lot_size = __builtin_bswap32(msg.round_lot_size);
    // symbol, isin, tick_type, listing_exchange: char fields — no swap.

    if (on_sec_dir_) on_sec_dir_(msg);
}

// AGENT: done
