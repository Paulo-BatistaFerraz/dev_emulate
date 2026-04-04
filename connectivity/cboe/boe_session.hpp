#pragma once
// ============================================================================
// connectivity/cboe/boe_session.hpp
// ============================================================================
// Simulated CBOE BOE (Binary Order Entry) 2.x order session.
//
// CBOE BOE 2.x overview:
//   BOE is CBOE's binary order entry protocol, used on CBOE BZX, BYX,
//   EDGX, and EDGA exchanges.  It is a TCP-based binary protocol (unlike
//   FIX which is ASCII tag-value).
//
//   BOE message framing:
//     Each message is preceded by a 2-byte little-endian message length
//     (CBOE BOE uses LITTLE-endian, unlike most other exchange protocols).
//     The message type is a 1-byte value at byte 0 of the payload.
//
//   Outbound (client → exchange) messages:
//     0x01 — LoginRequest      establish a session
//     0x02 — LogoutRequest     graceful session close
//     0x08 — NewOrder          submit a new order
//     0x09 — CancelOrder       cancel an existing order
//     0x0A — ModifyOrder       modify price/qty of an existing order
//
//   Inbound (exchange → client) messages:
//     0x24 — LoginResponse     session established or rejected
//     0x25 — LogoutNotification session terminated
//     0x2B — NewOrderAcknowledged  order accepted by matching engine
//     0x2C — NewOrderRejected  order rejected
//     0x2D — OrderExecuted     fill (full or partial)
//     0x2E — OrderCancelled    cancel confirmed
//     0x2F — OrderModified     modify confirmed
//     0x30 — OrderCancelRejected  cancel was rejected (too late, unknown)
//     0x31 — OrderModifyRejected  modify was rejected
//
//   BOE2 binary encoding:
//     All integers are LITTLE-endian (this is unusual and worth noting).
//     Prices: uint64_t, in units of 1/10000 of a cent (i.e., ×10^8 per dollar).
//     Quantities: uint32_t.
//     ClOrdIds: 8-byte binary field (we use uint64_t directly).
//     Symbols: 8-byte ASCII, space-padded right.
//
// Simulation design:
//   Same pattern as OuchSession and FixSession:
//   - send/cancel/cancelReplace serialize to BOE wire format, push to log.
//   - on_send_ fires with raw bytes.
//   - simulate*() fire inbound callbacks.
//   - Test helpers: sentCount(), sentMessages(), clearSent().
// ============================================================================

#include "../../interfaces/i_session.hpp"
#include <functional>
#include <vector>
#include <string>
#include <cstdint>
#include <cstddef>

// ============================================================================
// BOE 2.x message type constants
// ============================================================================
namespace boe {

static constexpr uint8_t kLoginRequest          = 0x01u;
static constexpr uint8_t kLogoutRequest         = 0x02u;
static constexpr uint8_t kNewOrder              = 0x08u;
static constexpr uint8_t kCancelOrder           = 0x09u;
static constexpr uint8_t kModifyOrder           = 0x0Au;
static constexpr uint8_t kLoginResponse         = 0x24u;
static constexpr uint8_t kLogoutNotification    = 0x25u;
static constexpr uint8_t kOrderAcknowledged     = 0x2Bu;
static constexpr uint8_t kOrderRejected         = 0x2Cu;
static constexpr uint8_t kOrderExecuted         = 0x2Du;
static constexpr uint8_t kOrderCancelled        = 0x2Eu;
static constexpr uint8_t kOrderModified         = 0x2Fu;
static constexpr uint8_t kCancelRejected        = 0x30u;
static constexpr uint8_t kModifyRejected        = 0x31u;

// ============================================================================
// BOE wire structs (little-endian fields)
// ============================================================================
// IMPORTANT: All multi-byte integers are little-endian in BOE.
// This is the OPPOSITE of ITCH and OUCH.
// Always use wire::bswap*() / hton*() with MDFH_BIG_ENDIAN awareness,
// or explicitly use __builtin_bswap*() and swap on little-endian hosts.
// ============================================================================

#pragma pack(push, 1)

// ── Outbound messages (client → exchange) ────────────────────────────────

// LoginRequest (0x01) — 62 bytes
struct LoginRequest {
    uint8_t  msg_type = kLoginRequest;
    char     session_sub_id[4];     // 4-char session sub-ID
    char     username[4];           // 4-char username
    char     password[10];          // 10-char password
    uint8_t  num_param_groups;      // number of optional parameter groups
    uint32_t sequence_number;       // LE: last received sequence number
    char     session_id[10];        // 10-char session identifier
    char     padding[29];           // alignment padding to 62 bytes
};

// LogoutRequest (0x02) — 2 bytes
struct LogoutRequest {
    uint8_t  msg_type = kLogoutRequest;
    uint8_t  reason;                // 0=user logout, 1=admin logout
};

// NewOrder (0x08) — 78 bytes (standard fields)
struct NewOrder {
    uint8_t  msg_type = kNewOrder;
    uint8_t  match_type;            // 0=continuous, 1=opening
    char     cl_ord_id[20];         // client order id (ASCII, space-padded)
    char     symbol[8];             // 8-char padded ticker
    char     side;                  // 'B'=buy, 'S'=sell, 'T'=short, 'E'=exempt
    uint32_t order_qty;             // LE: shares
    uint8_t  ord_type;              // 1=market, 2=limit, 3=stop, 4=stop-limit
    uint8_t  tif;                   // 0=day, 3=IOC, 5=GTC
    uint64_t price;                 // LE: fixed-point, units = 1/10000 of a cent
    uint8_t  display;               // 'Y'=visible, 'N'=hidden
    uint8_t  capacity;              // 'A'=agency, 'M'=market-maker, 'P'=principal
    uint8_t  iso;                   // 0=not ISO, 1=ISO
    uint32_t min_qty;               // LE: minimum fill quantity
    uint8_t  route_inst;            // routing instruction
    char     account[16];           // 16-char account identifier
    char     clearing_firm[4];      // 4-char clearing firm
    char     padding[2];
};

// CancelOrder (0x09) — 36 bytes
struct CancelOrder {
    uint8_t  msg_type = kCancelOrder;
    char     cl_ord_id[20];         // original order's cl_ord_id
    char     symbol[8];             // required for cancel (matches order)
    char     side;                  // required
    uint32_t orig_qty;              // LE: original order qty (for validation)
    uint32_t cancel_qty;            // LE: qty to cancel (0 = all)
};

// ModifyOrder (0x0A) — 52 bytes
struct ModifyOrder {
    uint8_t  msg_type = kModifyOrder;
    char     cl_ord_id[20];         // original order's cl_ord_id
    char     new_cl_ord_id[20];     // new unique cl_ord_id for the modification
    uint32_t new_qty;               // LE: new quantity
    uint64_t new_price;             // LE: new price (fixed-point /10000 cents)
    uint8_t  padding;
};

// ── Inbound messages (exchange → client) ─────────────────────────────────

// OrderAcknowledged (0x2B) — 52 bytes
struct OrderAcknowledged {
    uint8_t  msg_type = kOrderAcknowledged;
    uint64_t timestamp;             // LE: nanoseconds since midnight
    char     cl_ord_id[20];         // our original cl_ord_id echoed back
    char     order_id[8];           // exchange-assigned order id (ASCII)
    char     symbol[8];
    char     side;
    uint32_t order_qty;             // LE
    uint64_t price;                 // LE
    uint8_t  ord_type;
    uint8_t  tif;
};

// OrderRejected (0x2C) — 44 bytes
struct OrderRejected {
    uint8_t  msg_type = kOrderRejected;
    uint64_t timestamp;             // LE
    char     cl_ord_id[20];
    uint16_t reject_reason;         // LE: reason code
    char     text[14];              // human-readable reason
};

// OrderExecuted (0x2D) — 57 bytes
struct OrderExecuted {
    uint8_t  msg_type = kOrderExecuted;
    uint64_t timestamp;             // LE
    char     cl_ord_id[20];
    char     exec_id[12];           // exchange execution ID
    uint32_t last_qty;              // LE: shares in this fill
    uint64_t last_price;            // LE: execution price (fixed-point)
    char     liquidity_flag;        // 'A'=added, 'R'=removed, 'X'=ISO
};

// OrderCancelled (0x2E) — 44 bytes
struct OrderCancelled {
    uint8_t  msg_type = kOrderCancelled;
    uint64_t timestamp;             // LE
    char     cl_ord_id[20];
    uint32_t cancelled_qty;         // LE: shares cancelled
    uint8_t  reason;                // 0=user, 1=admin, 2=exchange
};

// OrderModified (0x2F) — 48 bytes
struct OrderModified {
    uint8_t  msg_type = kOrderModified;
    uint64_t timestamp;             // LE
    char     cl_ord_id[20];
    char     new_cl_ord_id[20];
    uint32_t new_qty;               // LE
    uint64_t new_price;             // LE
};

#pragma pack(pop)

// Price conversion helpers for BOE.
// BOE prices: uint64_t in units of 1/10000 of a cent → divide by 10^8 for dollars.
[[nodiscard]] inline double toPrice(uint64_t wire) noexcept {
    return static_cast<double>(wire) / 1e8;
}
[[nodiscard]] inline uint64_t fromPrice(double price) noexcept {
    return static_cast<uint64_t>(price * 1e8 + 0.5);
}

} // namespace boe

// ============================================================================
// BoeSession — CBOE BOE 2.x simulated order session
// ============================================================================
class BoeSession final : public ISession {
public:
    // =========================================================================
    // Callback types
    // =========================================================================
    using SendCallback      = std::function<void(const std::vector<uint8_t>&)>;
    using AcknowledgedCb    = std::function<void(const boe::OrderAcknowledged&)>;
    using RejectedCb        = std::function<void(const boe::OrderRejected&)>;
    using ExecutedCb        = std::function<void(const boe::OrderExecuted&)>;
    using CancelledCb       = std::function<void(const boe::OrderCancelled&)>;
    using ModifiedCb        = std::function<void(const boe::OrderModified&)>;

    // =========================================================================
    // Constructor
    // =========================================================================
    BoeSession(std::string host, uint16_t port);

    // =========================================================================
    // ISession interface
    // =========================================================================
    void send(const IOrder& order) override;
    void cancel(ClOrdId id)        override;
    void cancelReplace(ClOrdId id, double new_price, uint32_t new_qty) override;

    [[nodiscard]] bool isConnected() const noexcept override { return connected_; }
    void connect()    override;
    void disconnect() override;

    // =========================================================================
    // Simulation injection
    // =========================================================================
    void simulateAcknowledged(const boe::OrderAcknowledged& msg) noexcept;
    void simulateRejected    (const boe::OrderRejected&     msg) noexcept;
    void simulateExecuted    (const boe::OrderExecuted&     msg) noexcept;
    void simulateCancelled   (const boe::OrderCancelled&    msg) noexcept;
    void simulateModified    (const boe::OrderModified&     msg) noexcept;

    // =========================================================================
    // Callback setters
    // =========================================================================
    void setOnSend        (SendCallback   cb) noexcept { on_send_    = std::move(cb); }
    void setOnAcknowledged(AcknowledgedCb cb) noexcept { on_ack_     = std::move(cb); }
    void setOnRejected    (RejectedCb     cb) noexcept { on_rej_     = std::move(cb); }
    void setOnExecuted    (ExecutedCb     cb) noexcept { on_exec_    = std::move(cb); }
    void setOnCancelled   (CancelledCb    cb) noexcept { on_cancel_  = std::move(cb); }
    void setOnModified    (ModifiedCb     cb) noexcept { on_modify_  = std::move(cb); }

    // =========================================================================
    // Test helpers
    // =========================================================================
    [[nodiscard]] std::size_t sentCount() const noexcept {
        return sent_messages_.size();
    }
    [[nodiscard]] const std::vector<std::vector<uint8_t>>&
    sentMessages() const noexcept { return sent_messages_; }
    void clearSent() noexcept { sent_messages_.clear(); }

    [[nodiscard]] const std::string& host() const noexcept { return host_; }
    [[nodiscard]] uint16_t           port() const noexcept { return port_; }

private:
    // =========================================================================
    // Internal helpers
    // =========================================================================

    // framedLE() — wrap BOE payload in a 2-byte little-endian length prefix.
    // BOE uses LE for the frame length (opposite of OUCH SoupBinTCP).
    static std::vector<uint8_t> framedLE(const void* payload,
                                         std::size_t  payload_len) noexcept;

    // buildClOrdId() — format a ClOrdId as a 20-byte BOE cl_ord_id field.
    // Format: decimal string, right-padded with spaces to 20 bytes.
    static void buildClOrdId(char (&out)[20], ClOrdId id) noexcept;

    // doSend() — append to log, fire on_send_.
    void doSend(const std::vector<uint8_t>& buf) noexcept;

    // =========================================================================
    // State
    // =========================================================================
    std::string host_;
    uint16_t    port_;
    bool        connected_ = false;

    // =========================================================================
    // Callbacks
    // =========================================================================
    SendCallback   on_send_;
    AcknowledgedCb on_ack_;
    RejectedCb     on_rej_;
    ExecutedCb     on_exec_;
    CancelledCb    on_cancel_;
    ModifiedCb     on_modify_;

    // Sent-message log.
    std::vector<std::vector<uint8_t>> sent_messages_;
};

// AGENT: done
