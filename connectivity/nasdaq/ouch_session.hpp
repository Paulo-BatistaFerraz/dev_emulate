#pragma once
// ============================================================================
// connectivity/nasdaq/ouch_session.hpp
// ============================================================================
// Simulated NASDAQ OUCH 4.2 TCP session.
//
// OUCH 4.2 protocol overview:
//   - Runs over SoupBinTCP (TCP framing with 2-byte big-endian length prefix
//     followed by a 1-byte message type, then the payload).
//   - Client → exchange: EnterOrder ('O'), ReplaceOrder ('U'), CancelOrder ('X')
//   - Exchange → client: OrderAccepted ('A'), OrderRejected ('J'),
//                        OrderExecuted ('E'), OrderCanceled ('C'),
//                        SystemEvent ('S')
//   - All multi-byte integers are big-endian (network byte order) on the wire.
//   - Order tokens are 14-byte ASCII fields, left-justified, space-padded.
//   - A session is identified by username + password + session_id; sequence
//     numbers are tracked per session for gap detection.
//
// Simulation design (no real sockets):
//   - send*() serialize the message and push into sent_messages_.
//   - on_send_ callback (if set) fires with the raw framed bytes —
//     test fixtures can inspect or record them there.
//   - simulate*() methods fire the inbound callbacks, modeling the exchange's
//     asynchronous responses without a live network.
//   - This architecture enables fully deterministic unit tests.
//
// Production extension path:
//   - Replace doSend() with async_write() on a Boost.Asio tcp::socket.
//   - Wire simulate*() to the async_read() dispatch loop after framing.
//   - Everything above ISession is unchanged.
//
// Usage example:
//   OuchSession sess("ndaq-gateway.example.com", 19300);
//   sess.setOnAccepted([](const ouch::OrderAccepted& a) {
//       // update OMS order state to Acked
//   });
//   sess.connect();
//   sess.send(my_limit_order);
//   // later, from exchange read loop:
//   sess.simulateAccepted(accepted_msg);
// ============================================================================

#include "../../interfaces/i_session.hpp"
#include "../../protocol/ouch_messages.hpp"
#include <functional>
#include <vector>
#include <string>
#include <cstdint>
#include <cstddef>

// ============================================================================
// OuchSession
// ============================================================================
// Implements ISession (the Proxy pattern) for the NASDAQ OUCH 4.2 protocol.
// Adds OUCH-specific inbound callbacks and simulation injection helpers.
//
// Template notes:
//   final — not intended for subclassing. Prefer composition if extension
//   is needed. The virtual dispatch overhead is already paid by ISession.
// ============================================================================
class OuchSession final : public ISession {
public:
    // =========================================================================
    // Callback type aliases
    // =========================================================================
    // SendCallback  — invoked after each outbound message is serialized.
    //                 Arg: full framed bytes (SoupBin length + payload).
    //                 Used for test assertions, wire taps, and replay logs.
    //
    // AcceptedCb    — exchange accepted our EnterOrder.
    //                 The accepted message carries the exchange-assigned
    //                 order_ref and confirms all order fields.
    //
    // RejectedCb    — exchange rejected our EnterOrder.
    //                 The rejected message carries a single reason code:
    //                   'T' = not enough shares available
    //                   'Z' = zero shares (bad quantity)
    //                   'D' = order would remove locked market
    //                   'H' = would create a halt
    //                   'Q' = session closed
    //
    // ExecutedCb    — exchange filled (some or all of) our order.
    //                 Called for each partial fill too.
    //
    // CanceledCb    — exchange confirmed a cancel or decrement.
    //                 reason: 'U'=user, 'D'=supervisory, 'E'=exchange closed.
    // =========================================================================
    using SendCallback = std::function<void(const std::vector<uint8_t>&)>;
    using AcceptedCb   = std::function<void(const ouch::OrderAccepted&)>;
    using RejectedCb   = std::function<void(const ouch::OrderRejected&)>;
    using ExecutedCb   = std::function<void(const ouch::OrderExecuted&)>;
    using CanceledCb   = std::function<void(const ouch::OrderCanceled&)>;

    // =========================================================================
    // Constructor
    // =========================================================================
    // host — hostname or IPv4 address of the OUCH gateway.
    //        In simulation this is stored for logging only; no DNS lookup.
    // port — TCP port number.  Typical NASDAQ OUCH ports: 19300, 19301.
    // =========================================================================
    OuchSession(std::string host, uint16_t port);

    // =========================================================================
    // ISession interface
    // =========================================================================

    // send() ---------------------------------------------------------------
    // Serialize an IOrder as an OUCH EnterOrder ('O') message and transmit.
    //
    // OUCH field mapping from IOrder:
    //   order_token  ← id() formatted as 14-char decimal string
    //   side         ← 'B' for buy, 'S' for sell (determined by sign of qty
    //                  or a convention; real OMS sets a side field on the order)
    //   shares       ← qty field (IOrder provides no direct qty getter;
    //                  this implementation reads from the concrete order via
    //                  a helper — see impl notes in ouch_session.cpp)
    //   symbol       ← symbol() converted to 8-char padded ASCII
    //   price        ← 0 for market orders (price not accessible via IOrder
    //                  base; production adds virtual price() to IOrder)
    //   time_in_force← 99998 (day order) by default
    //   firm         ← "FIRM" (placeholder; set from config in production)
    //   display      ← 'Y' (displayed)
    //   capacity     ← 'A' (agency)
    //   intermarket_sweep ← 'N'
    //   min_qty      ← 0
    //   cross_type   ← 'N'
    //   customer_type← ' '
    //
    // If not connected, the call is silently dropped.  Production: queue it.
    void send(const IOrder& order) override;

    // cancel() -------------------------------------------------------------
    // Build and transmit an OUCH CancelOrder ('X') message for the given id.
    // shares=0 in CancelOrder means "cancel entire remaining quantity".
    // If not connected, silently drops.
    void cancel(ClOrdId id) override;

    // cancelReplace() -------------------------------------------------------
    // Build and transmit an OUCH ReplaceOrder ('U') message.
    // existing_token ← derived from id (same format as send)
    // replacement_token ← id with "_R" suffix convention (see impl)
    // new_price → price field (fixed-point /10000)
    // new_qty   → shares field
    // If not connected, silently drops.
    void cancelReplace(ClOrdId id, double new_price, uint32_t new_qty) override;

    // isConnected() ---------------------------------------------------------
    // Returns true between connect() and disconnect() calls.
    [[nodiscard]] bool isConnected() const noexcept override { return connected_; }

    // connect() -------------------------------------------------------------
    // Marks session as connected.  Logs "OuchSession: connected to host_:port_".
    // In production: establishes TCP connection and sends SoupBinTCP Login.
    void connect()    override;

    // disconnect() ----------------------------------------------------------
    // Marks session as disconnected.
    // In production: sends SoupBinTCP Logout and closes socket.
    void disconnect() override;

    // =========================================================================
    // Simulation: inject inbound messages (as if from the exchange)
    // =========================================================================
    // These are the "test seam" — call them to simulate exchange responses
    // without a real network.  In production they are called by the read loop.
    // =========================================================================

    // simulateAccepted() — fire the on_accepted_ callback with msg.
    void simulateAccepted(const ouch::OrderAccepted& msg) noexcept;

    // simulateRejected() — fire the on_rejected_ callback with msg.
    void simulateRejected(const ouch::OrderRejected& msg) noexcept;

    // simulateExecuted() — fire the on_executed_ callback with msg.
    void simulateExecuted(const ouch::OrderExecuted& msg) noexcept;

    // simulateCanceled() — fire the on_canceled_ callback with msg.
    void simulateCanceled(const ouch::OrderCanceled& msg) noexcept;

    // =========================================================================
    // Callback setters
    // =========================================================================
    // Each setter takes ownership of the callable (move semantics).
    // Setting a callback to nullptr disables it (no-op on inbound messages).
    // =========================================================================
    void setOnSend    (SendCallback cb) noexcept { on_send_     = std::move(cb); }
    void setOnAccepted(AcceptedCb   cb) noexcept { on_accepted_ = std::move(cb); }
    void setOnRejected(RejectedCb   cb) noexcept { on_rejected_ = std::move(cb); }
    void setOnExecuted(ExecutedCb   cb) noexcept { on_executed_ = std::move(cb); }
    void setOnCanceled(CanceledCb   cb) noexcept { on_canceled_ = std::move(cb); }

    // =========================================================================
    // Test / inspection helpers
    // =========================================================================

    // sentCount() — number of messages in the outbound log.
    [[nodiscard]] std::size_t sentCount() const noexcept {
        return sent_messages_.size();
    }

    // sentMessages() — ordered list of all transmitted wire bytes.
    // Each vector is one complete SoupBinTCP frame (length prefix + payload).
    [[nodiscard]] const std::vector<std::vector<uint8_t>>&
    sentMessages() const noexcept { return sent_messages_; }

    // clearSent() — reset the outbound log (between test cases).
    void clearSent() noexcept { sent_messages_.clear(); }

    // host() / port() — configured endpoint accessors.
    [[nodiscard]] const std::string& host() const noexcept { return host_; }
    [[nodiscard]] uint16_t           port() const noexcept { return port_; }

private:
    // =========================================================================
    // Internal helpers
    // =========================================================================

    // doSend() — single egress point.
    //   1. Appends buf to sent_messages_.
    //   2. Fires on_send_ if set.
    // noexcept: std::vector::push_back may throw on OOM; in a hot-path trading
    // system we'd pre-allocate. For simulation we accept the latency.
    void doSend(const std::vector<uint8_t>& buf) noexcept;

    // buildToken() — write ClOrdId as zero-padded 14-char OUCH order token.
    // Format: decimal digits, space-padded on the right to exactly 14 bytes.
    // tok is a 14-byte char array (not null-terminated — OUCH convention).
    static void buildToken(char (&tok)[14], ClOrdId id) noexcept;

    // =========================================================================
    // State
    // =========================================================================
    std::string host_;           // remote hostname / IP
    uint16_t    port_;           // remote port
    bool        connected_ = false;

    // =========================================================================
    // Callbacks
    // =========================================================================
    SendCallback on_send_;
    AcceptedCb   on_accepted_;
    RejectedCb   on_rejected_;
    ExecutedCb   on_executed_;
    CanceledCb   on_canceled_;

    // =========================================================================
    // Sent-message log
    // =========================================================================
    // Each entry: 2-byte big-endian SoupBin payload length + OUCH payload bytes.
    // Grows unbounded — call clearSent() between tests if needed.
    std::vector<std::vector<uint8_t>> sent_messages_;
};

// AGENT: done
