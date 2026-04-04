#pragma once
// ============================================================================
// connectivity/nyse/pillar_feed.hpp
// ============================================================================
// NYSE Pillar market data feed — simplified simulation parser.
//
// NYSE Pillar overview:
//   NYSE Pillar is NYSE's unified trading platform, launched in 2017.
//   The Pillar market data feed uses a proprietary binary protocol delivered
//   over UDP multicast (similar in spirit to NASDAQ MoldUDP64 + ITCH).
//
//   Key Pillar feed message types (simplified/simulated):
//     0x01 — SequenceNumberReset   (new session / retransmit start)
//     0x02 — SystemStatus          (market open/close/halt/resume)
//     0x10 — AddOrderShort         (add order, short form)
//     0x11 — AddOrderLong          (add order, long form with more fields)
//     0x20 — ModifyOrderShort      (change quantity of existing order)
//     0x21 — ModifyOrderLong
//     0x30 — DeleteOrder           (remove order from book)
//     0x40 — TradeShort            (executed trade, short form)
//     0x41 — TradeLong
//     0x50 — TradingStatus         (symbol-level status update)
//     0x51 — SecurityDirectory     (reference data: symbol, ISIN, lot size)
//
//   Wire format:
//     Each Pillar datagram starts with a 10-byte channel header:
//       channel_id[2]   — uint16 BE, identifies the market data channel
//       seq_num[4]      — uint32 BE, sequence number of first message
//       msg_count[2]    — uint16 BE, number of messages in this datagram
//       timestamp[2]    — uint16 BE, packet-level coarse timestamp
//
//     Each message within the datagram is:
//       msg_len[2]      — uint16 BE, length of the message (incl. type byte)
//       msg_type[1]     — message type byte
//       payload[...]    — message-specific fields
//
// Simulation design:
//   - Stateless parser: parse() takes raw bytes and dispatches typed callbacks.
//   - No dispatcher/normalizer dependency (uses direct typed callbacks).
//   - All numeric fields byte-swapped before callback invocation.
//   - parsedCount() / unknownCount() for monitoring.
// ============================================================================

#include <cstdint>
#include <cstddef>
#include <cstring>
#include <functional>

// ============================================================================
// Pillar message type constants
// ============================================================================
namespace pillar {

static constexpr uint8_t kMsgSeqReset       = 0x01u;
static constexpr uint8_t kMsgSystemStatus   = 0x02u;
static constexpr uint8_t kMsgAddOrderShort  = 0x10u;
static constexpr uint8_t kMsgAddOrderLong   = 0x11u;
static constexpr uint8_t kMsgModifyShort    = 0x20u;
static constexpr uint8_t kMsgModifyLong     = 0x21u;
static constexpr uint8_t kMsgDeleteOrder    = 0x30u;
static constexpr uint8_t kMsgTradeShort     = 0x40u;
static constexpr uint8_t kMsgTradeLong      = 0x41u;
static constexpr uint8_t kMsgTradingStatus  = 0x50u;
static constexpr uint8_t kMsgSecurityDir    = 0x51u;

// ============================================================================
// Pillar wire structs (packed, big-endian fields)
// ============================================================================
// These are simplified representations of the actual Pillar binary format.
// In the real protocol, fields can be longer and there are more optional fields.
// ============================================================================

#pragma pack(push, 1)

// Channel header prepended to each UDP datagram.
struct ChannelHeader {
    uint16_t channel_id;    // identifies the feed channel (BE)
    uint32_t seq_num;       // sequence number of first message in datagram (BE)
    uint16_t msg_count;     // number of messages (BE)
    uint16_t timestamp;     // coarse packet timestamp (BE)
};

// Per-message framing (prepended to each message within a datagram).
struct MsgFrame {
    uint16_t msg_len;       // total length of this message incl. type byte (BE)
    uint8_t  msg_type;      // message type
};

// SequenceNumberReset (0x01) — 8 bytes payload
struct SeqReset {
    uint32_t next_seq_num;  // BE: the next expected sequence number
    uint32_t reserved;
};

// SystemStatus (0x02) — 4 bytes payload
struct SystemStatus {
    uint32_t timestamp;     // BE: nanoseconds since midnight
    char     status;        // 'O'=open, 'C'=closed, 'H'=halt, 'R'=resume
    char     padding[3];
};

// AddOrderShort (0x10) — 22 bytes payload
// Short form: 16-bit qty, 32-bit price (fewer fields, used for most book adds).
struct AddOrderShort {
    uint32_t timestamp;     // BE: nanoseconds since midnight
    uint64_t order_id;      // BE: exchange-assigned order reference
    char     side;          // 'B'=buy, 'S'=sell
    char     symbol[5];     // left-justified ASCII, space-padded (short symbol)
    uint16_t qty;           // BE: number of shares
    uint32_t price;         // BE: fixed-point /100 (cents)
};

// AddOrderLong (0x11) — 32 bytes payload
// Long form: 32-bit qty, 64-bit price (for large orders or non-standard pricing).
struct AddOrderLong {
    uint32_t timestamp;     // BE
    uint64_t order_id;      // BE
    char     side;          // 'B' or 'S'
    char     symbol[8];     // 8-char padded ASCII
    uint32_t qty;           // BE
    uint64_t price;         // BE: fixed-point /10000 (100ths of a cent)
};

// ModifyOrderShort (0x20) — 16 bytes payload
struct ModifyOrderShort {
    uint32_t timestamp;     // BE
    uint64_t order_id;      // BE
    uint16_t new_qty;       // BE: updated quantity
    uint32_t new_price;     // BE: updated price
};

// ModifyOrderLong (0x21) — 24 bytes payload
struct ModifyOrderLong {
    uint32_t timestamp;     // BE
    uint64_t order_id;      // BE
    uint32_t new_qty;       // BE
    uint64_t new_price;     // BE
};

// DeleteOrder (0x30) — 12 bytes payload
struct DeleteOrder {
    uint32_t timestamp;     // BE
    uint64_t order_id;      // BE
};

// TradeShort (0x40) — 26 bytes payload
struct TradeShort {
    uint32_t timestamp;     // BE
    uint64_t trade_id;      // BE: exchange-assigned trade reference
    char     symbol[5];
    uint16_t qty;           // BE
    uint32_t price;         // BE: fixed-point /100
    char     aggressor;     // 'B'=buy-side aggressive, 'S'=sell-side aggressive
};

// TradeLong (0x41) — 36 bytes payload
struct TradeLong {
    uint32_t timestamp;     // BE
    uint64_t trade_id;      // BE
    char     symbol[8];
    uint32_t qty;           // BE
    uint64_t price;         // BE: fixed-point /10000
    char     aggressor;
};

// TradingStatus (0x50) — 16 bytes payload
struct TradingStatus {
    uint32_t timestamp;     // BE
    char     symbol[8];
    char     status;        // 'T'=trading, 'H'=halted, 'P'=paused, 'B'=break
    char     reason[3];     // reason code (e.g., "REG" = regulatory halt)
};

// SecurityDirectory (0x51) — 32 bytes payload (reference data)
struct SecurityDirectory {
    char     symbol[8];
    char     isin[12];      // International Securities Identification Number
    uint32_t round_lot_size;// BE: typical board lot size
    uint8_t  tick_type;     // 0=standard, 1=odd lot
    char     listing_exchange; // 'N'=NYSE, 'A'=AMEX, 'Z'=BATS, etc.
    char     test_symbol;   // 'Y' if this is a test/dummy symbol
    char     padding[2];
};

#pragma pack(pop)

// Price conversion helpers for Pillar.
// Short form: /100 (cents precision), Long form: /10000 (100ths of cent).
[[nodiscard]] inline double shortPrice(uint32_t wire) noexcept {
    return static_cast<double>(wire) / 100.0;
}
[[nodiscard]] inline double longPrice(uint64_t wire) noexcept {
    return static_cast<double>(wire) / 10000.0;
}

} // namespace pillar

// ============================================================================
// PillarFeedParser
// ============================================================================
// Stateless binary parser for NYSE Pillar market data datagrams.
// Replaces the previous stub that depended on Dispatcher.
//
// Usage:
//   PillarFeedParser parser;
//   parser.setOnAddOrderShort([](const pillar::AddOrderShort& m) { ... });
//   parser.parsePacket(udp_buf, udp_len);
// ============================================================================
class PillarFeedParser {
public:
    // =========================================================================
    // Callback types (all in host byte order after parsing)
    // =========================================================================
    using SeqResetCb      = std::function<void(const pillar::SeqReset&)>;
    using SystemStatusCb  = std::function<void(const pillar::SystemStatus&)>;
    using AddShortCb      = std::function<void(const pillar::AddOrderShort&)>;
    using AddLongCb       = std::function<void(const pillar::AddOrderLong&)>;
    using ModifyShortCb   = std::function<void(const pillar::ModifyOrderShort&)>;
    using ModifyLongCb    = std::function<void(const pillar::ModifyOrderLong&)>;
    using DeleteOrderCb   = std::function<void(const pillar::DeleteOrder&)>;
    using TradeShortCb    = std::function<void(const pillar::TradeShort&)>;
    using TradeLongCb     = std::function<void(const pillar::TradeLong&)>;
    using TradingStatusCb = std::function<void(const pillar::TradingStatus&)>;
    using SecurityDirCb   = std::function<void(const pillar::SecurityDirectory&)>;

    // =========================================================================
    // Callback setters
    // =========================================================================
    void setOnSeqReset     (SeqResetCb      cb) noexcept { on_seq_reset_  = std::move(cb); }
    void setOnSystemStatus (SystemStatusCb  cb) noexcept { on_sys_status_ = std::move(cb); }
    void setOnAddShort     (AddShortCb      cb) noexcept { on_add_short_  = std::move(cb); }
    void setOnAddLong      (AddLongCb       cb) noexcept { on_add_long_   = std::move(cb); }
    void setOnModifyShort  (ModifyShortCb   cb) noexcept { on_mod_short_  = std::move(cb); }
    void setOnModifyLong   (ModifyLongCb    cb) noexcept { on_mod_long_   = std::move(cb); }
    void setOnDeleteOrder  (DeleteOrderCb   cb) noexcept { on_delete_     = std::move(cb); }
    void setOnTradeShort   (TradeShortCb    cb) noexcept { on_trade_sh_   = std::move(cb); }
    void setOnTradeLong    (TradeLongCb     cb) noexcept { on_trade_lo_   = std::move(cb); }
    void setOnTradingStatus(TradingStatusCb cb) noexcept { on_trading_st_ = std::move(cb); }
    void setOnSecurityDir  (SecurityDirCb   cb) noexcept { on_sec_dir_    = std::move(cb); }

    // =========================================================================
    // parsePacket() — process one UDP datagram
    // =========================================================================
    // Strips the ChannelHeader, then iterates per-message frames, calling
    // dispatch() for each.
    // Returns the number of messages successfully dispatched.
    // =========================================================================
    int parsePacket(const uint8_t* buf, std::size_t len) noexcept;

    // parsedCount() — total messages successfully processed.
    [[nodiscard]] uint64_t parsedCount() const noexcept { return parsed_count_; }

    // unknownCount() — messages with unrecognized type (for monitoring).
    [[nodiscard]] uint64_t unknownCount() const noexcept { return unknown_count_; }

    // lastSeqNum() — sequence number from the most recently processed packet.
    [[nodiscard]] uint32_t lastSeqNum() const noexcept { return last_seq_num_; }

private:
    // dispatch() — parse a single message from payload bytes.
    // msg_type: already read from the frame header.
    // payload: pointer to message bytes AFTER the 3-byte frame header.
    // payload_len: number of bytes in payload.
    // Returns true if dispatch succeeded (known type, sufficient bytes).
    bool dispatch(uint8_t msg_type,
                  const uint8_t* payload,
                  std::size_t    payload_len) noexcept;

    // Per-type dispatch helpers.
    void dispatchSeqReset    (const uint8_t* p, std::size_t len) noexcept;
    void dispatchSystemStatus(const uint8_t* p, std::size_t len) noexcept;
    void dispatchAddShort    (const uint8_t* p, std::size_t len) noexcept;
    void dispatchAddLong     (const uint8_t* p, std::size_t len) noexcept;
    void dispatchModifyShort (const uint8_t* p, std::size_t len) noexcept;
    void dispatchModifyLong  (const uint8_t* p, std::size_t len) noexcept;
    void dispatchDeleteOrder (const uint8_t* p, std::size_t len) noexcept;
    void dispatchTradeShort  (const uint8_t* p, std::size_t len) noexcept;
    void dispatchTradeLong   (const uint8_t* p, std::size_t len) noexcept;
    void dispatchTradingStatus(const uint8_t* p, std::size_t len) noexcept;
    void dispatchSecurityDir (const uint8_t* p, std::size_t len) noexcept;

    // Callbacks.
    SeqResetCb      on_seq_reset_;
    SystemStatusCb  on_sys_status_;
    AddShortCb      on_add_short_;
    AddLongCb       on_add_long_;
    ModifyShortCb   on_mod_short_;
    ModifyLongCb    on_mod_long_;
    DeleteOrderCb   on_delete_;
    TradeShortCb    on_trade_sh_;
    TradeLongCb     on_trade_lo_;
    TradingStatusCb on_trading_st_;
    SecurityDirCb   on_sec_dir_;

    // Statistics.
    uint64_t parsed_count_  = 0u;
    uint64_t unknown_count_ = 0u;
    uint32_t last_seq_num_  = 0u;
};

// AGENT: done
