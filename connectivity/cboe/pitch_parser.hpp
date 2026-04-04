#pragma once
// ============================================================================
// connectivity/cboe/pitch_parser.hpp
// ============================================================================
// CBOE PITCH 2.x market data feed parser.
//
// CBOE PITCH overview:
//   PITCH (Price, Info, Trade, Cancel, Halt) is CBOE's market data protocol
//   used on BZX, BYX, EDGX, and EDGA equity exchanges.  PITCH delivers the
//   Level 2 order book in real time.
//
//   PITCH transport:
//     - Delivered via UDP multicast (like ITCH).
//     - CBOE uses its own framing format — "SEQUENCED UNIT HEADER" (SUH) —
//       rather than NASDAQ MoldUDP64.
//     - Each UDP datagram starts with a 8-byte SUH, then N messages.
//
//   PITCH SUH (Sequenced Unit Header) — 8 bytes:
//     hdr_length[1]   — total header length (always 8 for PITCH)
//     msg_count[1]    — number of messages in this unit
//     unit[1]         — PITCH unit number (identifies the feed channel)
//     sequence[4]     — LE uint32, sequence number of first message in unit
//     reserved[1]     — reserved byte
//
//   Per-message framing — 2 bytes:
//     length[1]       — uint8, total message length (includes this byte)
//     msg_type[1]     — message type byte
//
//   PITCH 2.x message types (subset implemented here):
//     0x20 — AddOrderLong       (full 12-byte order add)
//     0x21 — AddOrderShort      (6-byte compact add)
//     0x22 — AddOrderExpanded   (extended with MPID)
//     0x24 — OrderExecutedLong  (full execute with price)
//     0x25 — OrderExecutedShort (compact execute)
//     0x26 — ReduceOrderLong    (partial cancel, long)
//     0x27 — ReduceOrderShort   (partial cancel, short)
//     0x28 — DeleteOrder        (full cancel, all shares)
//     0x29 — ModifyOrderLong    (replace price/qty)
//     0x2A — ModifyOrderShort
//     0x2B — TradeLong          (non-book trade)
//     0x2C — TradeShort
//     0x2E — TradingStatus      (symbol halt/resume)
//     0x97 — UnitClear          (retransmit / session reset)
//     0xBC — Gap                (exchange detected a gap)
//
//   PITCH encoding:
//     - All multi-byte integers are LITTLE-ENDIAN (same as BOE).
//     - Prices: uint64_t, in units of 1/10000 of a cent (i.e., ×10^-8 dollars).
//       Same scale as BOE: $1.00 = 100000000 (10^8) units.
//     - Quantities: uint32_t for long form, uint16_t for short form.
//     - Order IDs: uint64_t (unique per PITCH unit per session).
//     - Timestamps: uint64_t nanoseconds since midnight (LE).
//     - Symbols: 6-byte ASCII, space-padded right (short ticker form).
//
// Simulation design:
//   - Stateless parser; parsePacket() processes one UDP datagram.
//   - Typed callbacks per message type (same pattern as ItchParser, PillarFeedParser).
//   - All numeric fields byte-swapped to host order before callback.
//   - parsedCount() / unknownCount() for monitoring.
// ============================================================================

#include <cstdint>
#include <cstddef>
#include <cstring>
#include <functional>

// ============================================================================
// PITCH message type constants
// ============================================================================
namespace pitch {

static constexpr uint8_t kAddOrderLong          = 0x20u;
static constexpr uint8_t kAddOrderShort         = 0x21u;
static constexpr uint8_t kAddOrderExpanded      = 0x22u;
static constexpr uint8_t kOrderExecutedLong     = 0x24u;
static constexpr uint8_t kOrderExecutedShort    = 0x25u;
static constexpr uint8_t kReduceOrderLong       = 0x26u;
static constexpr uint8_t kReduceOrderShort      = 0x27u;
static constexpr uint8_t kDeleteOrder           = 0x28u;
static constexpr uint8_t kModifyOrderLong       = 0x29u;
static constexpr uint8_t kModifyOrderShort      = 0x2Au;
static constexpr uint8_t kTradeLong             = 0x2Bu;
static constexpr uint8_t kTradeShort            = 0x2Cu;
static constexpr uint8_t kTradingStatus         = 0x2Eu;
static constexpr uint8_t kUnitClear             = 0x97u;
static constexpr uint8_t kGapMsg                = 0xBCu;

// ============================================================================
// PITCH wire structs (little-endian fields)
// ============================================================================
#pragma pack(push, 1)

// Sequenced Unit Header (SUH) — 8 bytes.
struct SuhHeader {
    uint8_t  hdr_length;    // always 8 for PITCH
    uint8_t  msg_count;     // number of messages following
    uint8_t  unit;          // PITCH feed unit number
    uint32_t sequence;      // LE: sequence number of first message
    uint8_t  reserved;
};
static_assert(sizeof(SuhHeader) == 8, "SUH must be 8 bytes");

// Per-message frame header — 2 bytes.
struct MsgHeader {
    uint8_t  length;        // total message length including this byte
    uint8_t  msg_type;      // PITCH message type
};

// AddOrderLong (0x20) — 34 bytes total (32 payload after type).
struct AddOrderLong {
    uint64_t timestamp;     // LE: nanoseconds since midnight
    uint64_t order_id;      // LE: unique order reference
    char     side;          // 'B'=buy, 'S'=sell
    uint32_t qty;           // LE: shares
    char     symbol[6];     // 6-byte ASCII, space-padded right
    uint64_t price;         // LE: fixed-point (1/10000 cent = 10^-8 dollars)
    uint8_t  add_flags;     // bit 0 = hidden, bit 1 = routable
};

// AddOrderShort (0x21) — 18 bytes total (16 payload after type).
// Compact form: 16-bit qty, 32-bit price (different scale!), 6-char symbol.
struct AddOrderShort {
    uint64_t timestamp;     // LE
    uint64_t order_id;      // LE
    char     side;          // 'B' or 'S'
    uint16_t qty;           // LE
    char     symbol[6];     // 6-byte ASCII
    uint32_t price;         // LE: fixed-point /100 (cents × 100 = price)
};

// AddOrderExpanded (0x22) — 42 bytes total (40 payload after type).
// Same as AddOrderLong + 4-byte MPID (market participant ID).
struct AddOrderExpanded {
    uint64_t timestamp;     // LE
    uint64_t order_id;      // LE
    char     side;          // 'B' or 'S'
    uint32_t qty;           // LE
    char     symbol[8];     // 8-byte ASCII (expanded symbol field)
    uint64_t price;         // LE
    uint8_t  add_flags;
    char     participant_id[4];  // 4-char MPID
};

// OrderExecutedLong (0x24) — 38 bytes total (36 payload after type).
struct OrderExecutedLong {
    uint64_t timestamp;     // LE
    uint64_t order_id;      // LE
    uint32_t executed_qty;  // LE
    uint64_t exec_id;       // LE: exchange execution ID
    uint64_t exec_price;    // LE: execution price (may differ from order price)
    char     trade_flags;   // bit 0 = ISO, bit 1 = odd lot, bit 2 = hidden
};

// OrderExecutedShort (0x25) — 22 bytes total (20 payload after type).
struct OrderExecutedShort {
    uint64_t timestamp;     // LE
    uint64_t order_id;      // LE
    uint16_t executed_qty;  // LE
    uint32_t exec_price;    // LE: price /100
};

// ReduceOrderLong (0x26) — 22 bytes total (20 payload after type).
struct ReduceOrderLong {
    uint64_t timestamp;     // LE
    uint64_t order_id;      // LE
    uint32_t cancelled_qty; // LE: shares removed from visible qty
};

// ReduceOrderShort (0x27) — 20 bytes total (18 payload after type).
struct ReduceOrderShort {
    uint64_t timestamp;     // LE
    uint64_t order_id;      // LE
    uint16_t cancelled_qty; // LE
};

// DeleteOrder (0x28) — 18 bytes total (16 payload after type).
struct DeleteOrder {
    uint64_t timestamp;     // LE
    uint64_t order_id;      // LE
};

// ModifyOrderLong (0x29) — 26 bytes total (24 payload after type).
struct ModifyOrderLong {
    uint64_t timestamp;     // LE
    uint64_t order_id;      // LE
    uint32_t new_qty;       // LE
    uint64_t new_price;     // LE
};

// ModifyOrderShort (0x2A) — 22 bytes total (20 payload after type).
struct ModifyOrderShort {
    uint64_t timestamp;     // LE
    uint64_t order_id;      // LE
    uint16_t new_qty;       // LE
    uint32_t new_price;     // LE: /100
};

// TradeLong (0x2B) — 38 bytes total (36 payload after type).
struct TradeLong {
    uint64_t timestamp;     // LE
    uint64_t order_id;      // LE (may be 0 for internalized trades)
    char     side;          // aggressor side: 'B' or 'S'
    uint32_t qty;           // LE
    char     symbol[6];
    uint64_t price;         // LE
    uint64_t exec_id;       // LE
    char     trade_flags;
};

// TradeShort (0x2C) — 28 bytes total (26 payload after type).
struct TradeShort {
    uint64_t timestamp;     // LE
    uint64_t order_id;      // LE
    char     side;
    uint16_t qty;           // LE
    char     symbol[6];
    uint32_t price;         // LE: /100
    uint32_t exec_id_low;   // LE: low 32 bits of exec_id
};

// TradingStatus (0x2E) — 18 bytes total (16 payload after type).
struct TradingStatus {
    uint64_t timestamp;     // LE
    char     symbol[6];
    char     trading_status; // 'A'=accepting orders, 'T'=trading,
                             // 'H'=halted, 'Q'=auction
    char     reg_sho_action; // '0'=no restriction, '1'=short-sale restriction
};

// UnitClear (0x97) — 9 bytes total (7 payload after type).
struct UnitClear {
    uint64_t timestamp;     // LE
    uint8_t  unit;          // which unit is clearing
};

// GapMsg (0xBC) — 11 bytes total (9 payload after type).
struct GapMsg {
    uint64_t timestamp;     // LE
    uint32_t gap_count;     // LE: number of messages in the gap
};

#pragma pack(pop)

// Price conversion helpers.
// Long-form: /10^8 for dollars.  Short-form: /10^4 (0.0001 cents = $0.000001).
[[nodiscard]] inline double longPrice(uint64_t wire)  noexcept {
    return static_cast<double>(wire) / 1e8;
}
[[nodiscard]] inline double shortPrice(uint32_t wire) noexcept {
    // Short price: in units of 1/10000 of a dollar (i.e., 4 decimal places).
    return static_cast<double>(wire) / 10000.0;
}

} // namespace pitch

// ============================================================================
// PitchParser
// ============================================================================
// Stateless CBOE PITCH 2.x packet parser.
// All callbacks receive structs in host byte order (LE fields already swapped
// on big-endian hosts; on x86/x64 LE-host, the values are correct as-is).
// ============================================================================
class PitchParser {
public:
    // =========================================================================
    // Callback types
    // =========================================================================
    using AddLongCb         = std::function<void(const pitch::AddOrderLong&)>;
    using AddShortCb        = std::function<void(const pitch::AddOrderShort&)>;
    using AddExpandedCb     = std::function<void(const pitch::AddOrderExpanded&)>;
    using ExecLongCb        = std::function<void(const pitch::OrderExecutedLong&)>;
    using ExecShortCb       = std::function<void(const pitch::OrderExecutedShort&)>;
    using ReduceLongCb      = std::function<void(const pitch::ReduceOrderLong&)>;
    using ReduceShortCb     = std::function<void(const pitch::ReduceOrderShort&)>;
    using DeleteOrderCb     = std::function<void(const pitch::DeleteOrder&)>;
    using ModifyLongCb      = std::function<void(const pitch::ModifyOrderLong&)>;
    using ModifyShortCb     = std::function<void(const pitch::ModifyOrderShort&)>;
    using TradeLongCb       = std::function<void(const pitch::TradeLong&)>;
    using TradeShortCb      = std::function<void(const pitch::TradeShort&)>;
    using TradingStatusCb   = std::function<void(const pitch::TradingStatus&)>;
    using UnitClearCb       = std::function<void(const pitch::UnitClear&)>;
    using GapMsgCb          = std::function<void(const pitch::GapMsg&)>;

    // =========================================================================
    // Callback setters
    // =========================================================================
    void setOnAddLong      (AddLongCb      cb) noexcept { on_add_long_   = std::move(cb); }
    void setOnAddShort     (AddShortCb     cb) noexcept { on_add_short_  = std::move(cb); }
    void setOnAddExpanded  (AddExpandedCb  cb) noexcept { on_add_exp_    = std::move(cb); }
    void setOnExecLong     (ExecLongCb     cb) noexcept { on_exec_long_  = std::move(cb); }
    void setOnExecShort    (ExecShortCb    cb) noexcept { on_exec_short_ = std::move(cb); }
    void setOnReduceLong   (ReduceLongCb   cb) noexcept { on_red_long_   = std::move(cb); }
    void setOnReduceShort  (ReduceShortCb  cb) noexcept { on_red_short_  = std::move(cb); }
    void setOnDeleteOrder  (DeleteOrderCb  cb) noexcept { on_delete_     = std::move(cb); }
    void setOnModifyLong   (ModifyLongCb   cb) noexcept { on_mod_long_   = std::move(cb); }
    void setOnModifyShort  (ModifyShortCb  cb) noexcept { on_mod_short_  = std::move(cb); }
    void setOnTradeLong    (TradeLongCb    cb) noexcept { on_trade_long_ = std::move(cb); }
    void setOnTradeShort   (TradeShortCb   cb) noexcept { on_trade_sh_   = std::move(cb); }
    void setOnTradingStatus(TradingStatusCb cb)noexcept { on_trading_st_ = std::move(cb); }
    void setOnUnitClear    (UnitClearCb    cb) noexcept { on_unit_clear_ = std::move(cb); }
    void setOnGapMsg       (GapMsgCb       cb) noexcept { on_gap_        = std::move(cb); }

    // =========================================================================
    // parsePacket() — process one UDP datagram
    // =========================================================================
    // Strips the 8-byte SUH, iterates per-message frames, dispatches each.
    // Returns number of messages dispatched.
    // =========================================================================
    int parsePacket(const uint8_t* buf, std::size_t len) noexcept;

    // Statistics.
    [[nodiscard]] uint64_t parsedCount()  const noexcept { return parsed_count_;  }
    [[nodiscard]] uint64_t unknownCount() const noexcept { return unknown_count_; }
    [[nodiscard]] uint32_t lastSequence() const noexcept { return last_seq_;      }

private:
    // dispatch() — route to per-type helper.
    // payload: pointer to message bytes after the 2-byte frame header (type byte consumed).
    // payload_len: length of message minus 2 (frame header bytes).
    bool dispatch(uint8_t msg_type,
                  const uint8_t* payload,
                  std::size_t    payload_len) noexcept;

    // Per-type dispatch helpers.
    void dispatchAddLong        (const uint8_t* p, std::size_t len) noexcept;
    void dispatchAddShort       (const uint8_t* p, std::size_t len) noexcept;
    void dispatchAddExpanded    (const uint8_t* p, std::size_t len) noexcept;
    void dispatchExecLong       (const uint8_t* p, std::size_t len) noexcept;
    void dispatchExecShort      (const uint8_t* p, std::size_t len) noexcept;
    void dispatchReduceLong     (const uint8_t* p, std::size_t len) noexcept;
    void dispatchReduceShort    (const uint8_t* p, std::size_t len) noexcept;
    void dispatchDeleteOrder    (const uint8_t* p, std::size_t len) noexcept;
    void dispatchModifyLong     (const uint8_t* p, std::size_t len) noexcept;
    void dispatchModifyShort    (const uint8_t* p, std::size_t len) noexcept;
    void dispatchTradeLong      (const uint8_t* p, std::size_t len) noexcept;
    void dispatchTradeShort     (const uint8_t* p, std::size_t len) noexcept;
    void dispatchTradingStatus  (const uint8_t* p, std::size_t len) noexcept;
    void dispatchUnitClear      (const uint8_t* p, std::size_t len) noexcept;
    void dispatchGapMsg         (const uint8_t* p, std::size_t len) noexcept;

    // =========================================================================
    // Callbacks
    // =========================================================================
    AddLongCb      on_add_long_;
    AddShortCb     on_add_short_;
    AddExpandedCb  on_add_exp_;
    ExecLongCb     on_exec_long_;
    ExecShortCb    on_exec_short_;
    ReduceLongCb   on_red_long_;
    ReduceShortCb  on_red_short_;
    DeleteOrderCb  on_delete_;
    ModifyLongCb   on_mod_long_;
    ModifyShortCb  on_mod_short_;
    TradeLongCb    on_trade_long_;
    TradeShortCb   on_trade_sh_;
    TradingStatusCb on_trading_st_;
    UnitClearCb    on_unit_clear_;
    GapMsgCb       on_gap_;

    // Statistics.
    uint64_t parsed_count_  = 0u;
    uint64_t unknown_count_ = 0u;
    uint32_t last_seq_      = 0u;
};

// AGENT: done
