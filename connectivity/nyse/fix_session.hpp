#pragma once
// ============================================================================
// connectivity/nyse/fix_session.hpp
// ============================================================================
// Simulated NYSE FIX 4.2 order entry session.
//
// FIX 4.2 overview:
//   Financial Information eXchange protocol, version 4.2.
//   Tag-value format: each field is "<tag>=<value>\x01" (SOH delimiter).
//   Messages begin with "8=FIX.4.2\x019=<body_length>\x0135=<msg_type>\x01..."
//   and end with "10=<checksum>\x01".
//
//   Standard header tags:
//     8  = BeginString   ("FIX.4.2")
//     9  = BodyLength    (byte count from tag 35 through tag 10's '=', exclusive)
//     35 = MsgType       (D=NewOrderSingle, F=OrderCancelRequest, G=CancelReplace)
//     49 = SenderCompID  (us)
//     56 = TargetCompID  (NYSE)
//     34 = MsgSeqNum     (monotonically increasing per session)
//     52 = SendingTime   (YYYYMMDD-HH:MM:SS.sss)
//     10 = CheckSum      (3-digit sum of all bytes mod 256)
//
//   Order-entry message types:
//     D  — NewOrderSingle  (send a new order)
//     F  — OrderCancelRequest (cancel an existing order)
//     G  — OrderCancelReplaceRequest (modify an existing order)
//     8  — ExecutionReport (inbound: fill / ack / reject)
//     9  — OrderCancelReject (inbound: cancel or replace was rejected)
//     0  — Heartbeat (bidirectional: sent if no traffic for HeartBtInt seconds)
//     A  — Logon
//     5  — Logout
//
//   Key FIX tags used here:
//     1   = Account
//     11  = ClOrdID      (our client order id — string representation)
//     21  = HandlInst    (1=manual, 2=auto-private, 3=auto-public)
//     38  = OrderQty
//     40  = OrdType      (1=Market, 2=Limit)
//     41  = OrigClOrdID  (for cancel and replace)
//     44  = Price
//     54  = Side         (1=Buy, 2=Sell)
//     55  = Symbol       (ticker string)
//     59  = TimeInForce  (0=Day, 3=IOC, 7=AtTheClose)
//     60  = TransactTime (execution timestamp)
//
// Simulation design:
//   - No real TCP socket.  Outbound messages are serialized into a string
//     buffer and pushed to sent_messages_.  The on_send_ callback fires.
//   - Inbound messages (ExecutionReport, etc.) are injected via simulate*()
//     methods, which fire the corresponding typed callbacks.
//   - seq_num_ is auto-incremented for every outbound message.
//   - Heartbeat tracking: a heartbeat is "due" every heartbeat_interval_s_
//     seconds.  sendHeartbeat() sends a FIX Heartbeat message.
//   - Logon/Logout messages are built and sent by connect()/disconnect().
//
// Production extension:
//   - Replace doSend() with async_write on a Boost.Asio socket.
//   - Wire simulate*() to the read loop that calls a FIX session state machine.
//   - Add a proper FIX session FSM (LOGON → ACTIVE → LOGOUT → DISCONNECTED).
// ============================================================================

#include "../../interfaces/i_session.hpp"
#include "../../protocol/fix_codec.hpp"
#include <functional>
#include <string>
#include <vector>
#include <cstdint>
#include <cstddef>
#include <ctime>

// ============================================================================
// FIX ExecutionReport — parsed inbound message
// ============================================================================
// Represents the fields we extract from a FIX tag-35='8' message.
// All strings are null-terminated C strings (lengths bounded by FIX limits).
// ============================================================================
struct FixExecReport {
    char     cl_ord_id[24];    // tag 11 — our client order ID
    char     exec_id[24];      // tag 17 — exchange execution ID
    char     exec_type;        // tag 150 — '0'=New, '1'=PartFill, '2'=Fill,
                               //           '4'=Cancelled, '8'=Rejected
    char     ord_status;       // tag 39  — '0'=New, '1'=PartFill, '2'=Filled,
                               //           '4'=Cancelled, '8'=Rejected
    uint32_t last_qty;         // tag 32  — shares in this fill
    double   last_price;       // tag 31  — price of this fill
    uint32_t leaves_qty;       // tag 151 — remaining open quantity
    uint32_t cum_qty;          // tag 14  — cumulative filled quantity
    char     text[64];         // tag 58  — free text / reject reason
};

// ============================================================================
// FIX OrderCancelReject — parsed inbound message
// ============================================================================
struct FixCancelReject {
    char cl_ord_id[24];        // tag 11  — the ClOrdID that was rejected
    char orig_cl_ord_id[24];   // tag 41  — the original order
    char cxl_rej_reason[4];    // tag 102 — '0'=too late, '1'=unknown order
    char text[64];             // tag 58  — free text
};

// ============================================================================
// FixSession — NYSE FIX 4.2 simulated order session
// ============================================================================
class FixSession final : public ISession {
public:
    // =========================================================================
    // Callback types
    // =========================================================================
    using SendCallback    = std::function<void(const std::string&)>;
    using ExecReportCb    = std::function<void(const FixExecReport&)>;
    using CancelRejectCb  = std::function<void(const FixCancelReject&)>;
    using HeartbeatCb     = std::function<void()>;
    using LogonCb         = std::function<void()>;
    using LogoutCb        = std::function<void()>;

    // =========================================================================
    // Configuration
    // =========================================================================
    struct Config {
        std::string sender_comp_id;     // tag 49 — our ID (e.g., "FIRM_OMS")
        std::string target_comp_id;     // tag 56 — NYSE gateway ID
        std::string host;               // TCP host (informational)
        uint16_t    port = 0;           // TCP port (informational)
        uint32_t    heartbeat_interval  = 30;   // seconds
        uint64_t    seq_num_start       = 1;    // initial outbound sequence number
        std::string account;            // tag 1 — default account
    };

    // =========================================================================
    // Constructor
    // =========================================================================
    explicit FixSession(Config cfg);

    // =========================================================================
    // ISession interface
    // =========================================================================

    // send() — build and transmit a FIX NewOrderSingle (35=D).
    void send(const IOrder& order) override;

    // cancel() — build and transmit a FIX OrderCancelRequest (35=F).
    void cancel(ClOrdId id) override;

    // cancelReplace() — build and transmit FIX OrderCancelReplaceRequest (35=G).
    void cancelReplace(ClOrdId id, double new_price, uint32_t new_qty) override;

    // isConnected() — true between connect() and disconnect().
    [[nodiscard]] bool isConnected() const noexcept override { return connected_; }

    // connect() — send FIX Logon (35=A) and mark connected.
    void connect() override;

    // disconnect() — send FIX Logout (35=5) and mark disconnected.
    void disconnect() override;

    // =========================================================================
    // Heartbeat
    // =========================================================================
    // sendHeartbeat() — transmit a FIX Heartbeat (35=0).
    // Should be called if no outbound message has been sent for
    // heartbeat_interval seconds.
    void sendHeartbeat() noexcept;

    // isHeartbeatDue() — returns true if we should send a heartbeat.
    // Checks elapsed time since last outbound message.
    [[nodiscard]] bool isHeartbeatDue() const noexcept;

    // =========================================================================
    // Simulation: inject inbound messages
    // =========================================================================
    void simulateExecReport  (const FixExecReport&   rpt) noexcept;
    void simulateCancelReject(const FixCancelReject& rej) noexcept;
    void simulateHeartbeat   () noexcept;
    void simulateLogon       () noexcept;
    void simulateLogout      () noexcept;

    // =========================================================================
    // Callback setters
    // =========================================================================
    void setOnSend        (SendCallback   cb) noexcept { on_send_    = std::move(cb); }
    void setOnExecReport  (ExecReportCb   cb) noexcept { on_exec_    = std::move(cb); }
    void setOnCancelReject(CancelRejectCb cb) noexcept { on_cancel_rej_ = std::move(cb); }
    void setOnHeartbeat   (HeartbeatCb    cb) noexcept { on_heartbeat_  = std::move(cb); }
    void setOnLogon       (LogonCb        cb) noexcept { on_logon_   = std::move(cb); }
    void setOnLogout      (LogoutCb       cb) noexcept { on_logout_  = std::move(cb); }

    // =========================================================================
    // Inspection / test helpers
    // =========================================================================
    [[nodiscard]] std::size_t sentCount() const noexcept {
        return sent_messages_.size();
    }

    [[nodiscard]] const std::vector<std::string>& sentMessages() const noexcept {
        return sent_messages_;
    }

    void clearSent() noexcept { sent_messages_.clear(); }

    [[nodiscard]] uint64_t seqNum() const noexcept { return seq_num_; }

    [[nodiscard]] const Config& config() const noexcept { return cfg_; }

private:
    // =========================================================================
    // Internal helpers
    // =========================================================================

    // buildStandardHeader() — append required FIX header tags to buf.
    // Fills: BeginString, BodyLength (placeholder), MsgType, SenderCompID,
    //        TargetCompID, MsgSeqNum, SendingTime.
    // Returns offset where body starts (used to compute BodyLength later).
    void buildHeader(std::string& buf, char msg_type) noexcept;

    // finalizeMessage() — compute BodyLength and CheckSum, close the message.
    // body_start: offset into buf where the body begins (after BeginString + BodyLen).
    void finalizeMessage(std::string& buf, std::size_t body_start) noexcept;

    // appendTag() — helper to append "tag=value\x01" to a FIX buffer.
    static void appendTag(std::string& buf, int tag, const char* value) noexcept;
    static void appendTag(std::string& buf, int tag, uint64_t value)    noexcept;
    static void appendTag(std::string& buf, int tag, double value)       noexcept;
    static void appendTag(std::string& buf, int tag, char value)         noexcept;

    // doSend() — push to sent_messages_ and fire on_send_.
    void doSend(const std::string& msg) noexcept;

    // currentTimeStr() — return "YYYYMMDD-HH:MM:SS.sss" for tag 52/60.
    static std::string currentTimeStr() noexcept;

    // clOrdIdStr() — format a ClOrdId as a FIX ClOrdID string (decimal).
    static std::string clOrdIdStr(ClOrdId id) noexcept;

    // =========================================================================
    // State
    // =========================================================================
    Config   cfg_;
    uint64_t seq_num_;          // outbound sequence number (auto-increments)
    bool     connected_ = false;
    std::time_t last_send_time_ = 0;  // for heartbeat detection

    // =========================================================================
    // Callbacks
    // =========================================================================
    SendCallback    on_send_;
    ExecReportCb    on_exec_;
    CancelRejectCb  on_cancel_rej_;
    HeartbeatCb     on_heartbeat_;
    LogonCb         on_logon_;
    LogoutCb        on_logout_;

    // =========================================================================
    // Sent-message log
    // =========================================================================
    std::vector<std::string> sent_messages_;
};

// AGENT: done
