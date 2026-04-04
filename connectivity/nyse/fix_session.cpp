// ============================================================================
// connectivity/nyse/fix_session.cpp
// ============================================================================
// Implementation of FixSession — simulated NYSE FIX 4.2 order entry session.
//
// FIX 4.2 message structure recap:
//   Every FIX message is a sequence of tag=value pairs delimited by ASCII SOH
//   (byte value 0x01, represented here as '\x01').
//
//   Complete message format:
//     "8=FIX.4.2\x01"          BeginString — must be first
//     "9=<body_length>\x01"    BodyLength — byte count from after this field
//                               to the end of the last field before "10="
//     "35=<msg_type>\x01"      MsgType — first field of body
//     ... body fields ...
//     "10=<checksum>\x01"      CheckSum — must be last; 3-digit decimal
//
//   Body length calculation:
//     Count bytes from the first byte of "35=..." through the last byte of
//     the last body field's terminating SOH.  Do NOT include "8=FIX.4.2\x01"
//     or "9=<body_length>\x01" or "10=..." in the body length.
//
//   Checksum calculation:
//     Sum of all byte values from "8=..." through (and including) the SOH
//     after the last body field, modulo 256.  Does NOT include "10=".
//
// Implementation notes:
//   - buildHeader() writes BeginString, then a placeholder BodyLength field
//     (9=000000\x01 — 9 chars wide, overwritten later), then the session-level
//     tags (35, 49, 56, 34, 52).
//   - finalizeMessage() recomputes BodyLength and appends "10=<checksum>\x01".
//   - appendTag() is a variadic helper that formats "tag=value\x01".
//   - All outbound messages go through doSend(), which records them and fires
//     the on_send_ callback.
// ============================================================================

#include "fix_session.hpp"
#include "../../protocol/wire_utils.hpp"

#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <chrono>
#include <string>
#include <cassert>

// SOH delimiter used in all FIX messages.
static constexpr char SOH = '\x01';

// ============================================================================
// FixSession — constructor
// ============================================================================
FixSession::FixSession(Config cfg)
    : cfg_(std::move(cfg))
    , seq_num_(cfg_.seq_num_start)
    , last_send_time_(std::time(nullptr))
{}

// ============================================================================
// appendTag() overloads — internal helpers
// ============================================================================
// These are the workhorse functions.  Every FIX field is "tag=value\x01".
// Three overloads handle const char*, uint64_t, double, and char.
// ============================================================================

/*static*/
void FixSession::appendTag(std::string& buf, int tag, const char* value) noexcept
{
    // Format: "<tag>=<value>\x01"
    char tmp[256];
    const int n = std::snprintf(tmp, sizeof(tmp), "%d=%s%c", tag, value, SOH);
    if (n > 0 && static_cast<std::size_t>(n) < sizeof(tmp)) {
        buf.append(tmp, static_cast<std::size_t>(n));
    }
}

/*static*/
void FixSession::appendTag(std::string& buf, int tag, uint64_t value) noexcept
{
    char tmp[64];
    const int n = std::snprintf(tmp, sizeof(tmp), "%d=%" PRIu64 "%c",
                                tag, value, SOH);
    if (n > 0 && static_cast<std::size_t>(n) < sizeof(tmp)) {
        buf.append(tmp, static_cast<std::size_t>(n));
    }
}

/*static*/
void FixSession::appendTag(std::string& buf, int tag, double value) noexcept
{
    // FIX price fields: up to 4 decimal places, no trailing zeros.
    char tmp[64];
    const int n = std::snprintf(tmp, sizeof(tmp), "%d=%.4f%c", tag, value, SOH);
    if (n > 0 && static_cast<std::size_t>(n) < sizeof(tmp)) {
        buf.append(tmp, static_cast<std::size_t>(n));
    }
}

/*static*/
void FixSession::appendTag(std::string& buf, int tag, char value) noexcept
{
    char tmp[32];
    const int n = std::snprintf(tmp, sizeof(tmp), "%d=%c%c", tag, value, SOH);
    if (n > 0 && static_cast<std::size_t>(n) < sizeof(tmp)) {
        buf.append(tmp, static_cast<std::size_t>(n));
    }
}

// ============================================================================
// currentTimeStr() — format current UTC time as FIX SendingTime
// ============================================================================
// FIX tag 52 / 60 format: YYYYMMDD-HH:MM:SS.sss
// We use std::chrono for millisecond precision.
// ============================================================================
/*static*/
std::string FixSession::currentTimeStr() noexcept
{
    // Get current time with millisecond precision.
    const auto now = std::chrono::system_clock::now();
    const auto ms  = std::chrono::duration_cast<std::chrono::milliseconds>(
                         now.time_since_epoch()) % 1000;
    const std::time_t t = std::chrono::system_clock::to_time_t(now);

    struct std::tm tm_buf{};
#if defined(_WIN32)
    gmtime_s(&tm_buf, &t);
#else
    gmtime_r(&t, &tm_buf);
#endif

    char buf[32];
    std::snprintf(buf, sizeof(buf),
                  "%04d%02d%02d-%02d:%02d:%02d.%03d",
                  tm_buf.tm_year + 1900,
                  tm_buf.tm_mon  + 1,
                  tm_buf.tm_mday,
                  tm_buf.tm_hour,
                  tm_buf.tm_min,
                  tm_buf.tm_sec,
                  static_cast<int>(ms.count()));
    return std::string(buf);
}

// ============================================================================
// clOrdIdStr() — format ClOrdId as FIX ClOrdID string
// ============================================================================
/*static*/
std::string FixSession::clOrdIdStr(ClOrdId id) noexcept
{
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%" PRIu64, id);
    return std::string(buf);
}

// ============================================================================
// buildHeader() — append FIX standard header fields to buf
// ============================================================================
// Appends in order:
//   8  = BeginString  "FIX.4.2"
//   9  = BodyLength   placeholder (exactly 6 digit chars, overwritten later)
//   35 = MsgType      (first field of the body — body starts here)
//   49 = SenderCompID
//   56 = TargetCompID
//   34 = MsgSeqNum    (current seq_num_, then incremented)
//   52 = SendingTime
//
// Returns the byte offset where the body begins (just after the BodyLength tag).
// This offset is used by finalizeMessage() to compute the true body length.
//
// NOTE: We pre-reserve 64 bytes for the BodyLength field as "9=      \x01"
//       (6-digit placeholder). finalizeMessage() overwrites this in-place.
// ============================================================================
void FixSession::buildHeader(std::string& buf, char msg_type) noexcept
{
    // BeginString — always first.
    appendTag(buf, 8, "FIX.4.2");

    // BodyLength placeholder: "9=000000\x01" — exactly 10 bytes.
    // finalizeMessage() will overwrite the 6-digit number in-place.
    buf += "9=000000";
    buf += SOH;
    // body_start is the current end of buf — everything from here counts
    // toward BodyLength.

    // MsgType — first field of body.
    appendTag(buf, 35, msg_type);

    // SenderCompID and TargetCompID.
    appendTag(buf, 49, cfg_.sender_comp_id.c_str());
    appendTag(buf, 56, cfg_.target_comp_id.c_str());

    // MsgSeqNum — use and increment.
    appendTag(buf, 34, seq_num_);
    ++seq_num_;

    // SendingTime.
    appendTag(buf, 52, currentTimeStr().c_str());
}

// ============================================================================
// finalizeMessage() — compute BodyLength and CheckSum, append "10=..."
// ============================================================================
// body_start: byte offset (into buf) where the body begins.
//             Everything from buf[body_start] through the last SOH before
//             "10=" counts as body length.
//
// Steps:
//   1. Compute body_length = buf.size() - body_start.
//   2. Overwrite the placeholder "000000" in the BodyLength field.
//   3. Compute checksum over the entire message so far (excluding "10=").
//   4. Append "10=<checksum>\x01".
// ============================================================================
void FixSession::finalizeMessage(std::string& buf, std::size_t body_start) noexcept
{
    // -------------------------------------------------------------------------
    // Step 1: Body length = number of bytes from body_start to current end.
    // -------------------------------------------------------------------------
    const std::size_t body_len = buf.size() - body_start;

    // -------------------------------------------------------------------------
    // Step 2: Overwrite the BodyLength placeholder.
    // The placeholder "9=000000\x01" starts at position:
    //   (length of "8=FIX.4.2\x01") = 11 bytes.
    // The six-digit number occupies bytes [11+2 .. 11+2+5] = [13..18].
    // "9=000000\x01" = positions 11 to 20 (inclusive), so "000000" is at 13..18.
    // -------------------------------------------------------------------------
    static constexpr std::size_t kBodyLenOffset = 13u;  // "8=FIX.4.2\x019=" is 13 chars
    if (buf.size() > kBodyLenOffset + 6u) {
        char len_str[8]{};
        std::snprintf(len_str, sizeof(len_str), "%06zu", body_len);
        std::memcpy(&buf[kBodyLenOffset], len_str, 6u);
    }

    // -------------------------------------------------------------------------
    // Step 3: Compute FIX checksum over everything currently in buf.
    // The checksum covers the entire message except the "10=..." field itself.
    // -------------------------------------------------------------------------
    const uint8_t cksum = wire::fixChecksum(buf.c_str(), buf.size());

    // -------------------------------------------------------------------------
    // Step 4: Append "10=<3-digit-checksum>\x01".
    // -------------------------------------------------------------------------
    char cs_str[12];
    std::snprintf(cs_str, sizeof(cs_str), "10=%03d%c", static_cast<int>(cksum), SOH);
    buf += cs_str;
}

// ============================================================================
// doSend() — single egress point
// ============================================================================
void FixSession::doSend(const std::string& msg) noexcept
{
    sent_messages_.push_back(msg);
    last_send_time_ = std::time(nullptr);
    if (on_send_) on_send_(msg);
}

// ============================================================================
// connect() — send FIX Logon (35=A) and mark session as connected
// ============================================================================
// FIX Logon body tags (beyond standard header):
//   98 = EncryptMethod   0 = none
//   108= HeartBtInt      heartbeat_interval (seconds)
//   141= ResetSeqNumFlag Y = start fresh
// ============================================================================
void FixSession::connect()
{
    if (connected_) return;
    connected_ = true;

    std::printf("[FixSession] connecting to %s:%u as %s → %s\n",
                cfg_.host.c_str(),
                static_cast<unsigned>(cfg_.port),
                cfg_.sender_comp_id.c_str(),
                cfg_.target_comp_id.c_str());

    std::string msg;
    msg.reserve(256);
    buildHeader(msg, 'A');   // 35=A Logon

    // Logon body fields.
    appendTag(msg, 98,  "0");          // EncryptMethod=None
    appendTag(msg, 108, static_cast<uint64_t>(cfg_.heartbeat_interval));
    appendTag(msg, 141, "Y");          // ResetSeqNumFlag — start fresh

    const std::size_t body_start = msg.find("35=");
    finalizeMessage(msg, body_start);

    doSend(msg);
}

// ============================================================================
// disconnect() — send FIX Logout (35=5) and mark session as disconnected
// ============================================================================
void FixSession::disconnect()
{
    if (!connected_) return;

    std::string msg;
    msg.reserve(256);
    buildHeader(msg, '5');   // 35=5 Logout

    // Optional text reason.
    appendTag(msg, 58, "Normal session end");

    const std::size_t body_start = msg.find("35=");
    finalizeMessage(msg, body_start);
    doSend(msg);

    connected_ = false;
    std::printf("[FixSession] disconnected from %s:%u\n",
                cfg_.host.c_str(), static_cast<unsigned>(cfg_.port));
}

// ============================================================================
// sendHeartbeat() — transmit FIX Heartbeat (35=0)
// ============================================================================
// FIX heartbeat: sent when no outbound message has been sent for
// HeartBtInt seconds, and in response to a TestRequest.
// ============================================================================
void FixSession::sendHeartbeat() noexcept
{
    if (!connected_) return;

    std::string msg;
    msg.reserve(256);
    buildHeader(msg, '0');   // 35=0 Heartbeat

    const std::size_t body_start = msg.find("35=");
    finalizeMessage(msg, body_start);
    doSend(msg);
}

// ============================================================================
// isHeartbeatDue() — returns true if heartbeat_interval has elapsed
// ============================================================================
bool FixSession::isHeartbeatDue() const noexcept
{
    const std::time_t now  = std::time(nullptr);
    const std::time_t diff = now - last_send_time_;
    return diff >= static_cast<std::time_t>(cfg_.heartbeat_interval);
}

// ============================================================================
// send() — build and transmit FIX NewOrderSingle (35=D)
// ============================================================================
// Key body tags:
//   11  = ClOrdID        client order id (decimal ClOrdId)
//   21  = HandlInst      2 = automated, no intervention
//   55  = Symbol         uint32 formatted as decimal
//   54  = Side           1=Buy, 2=Sell (bit 63 of id heuristic)
//   38  = OrderQty       100 (simulation default)
//   40  = OrdType        1=Market (price not available via IOrder)
//   59  = TimeInForce    0=Day
//   60  = TransactTime   current UTC time
//   1   = Account        from config
// ============================================================================
void FixSession::send(const IOrder& order)
{
    if (!connected_) {
        std::printf("[FixSession] send() called while disconnected — dropping\n");
        return;
    }

    std::string msg;
    msg.reserve(512);
    buildHeader(msg, 'D');   // 35=D NewOrderSingle

    // ClOrdID — must be unique per order per session.
    appendTag(msg, 11,  clOrdIdStr(order.id()).c_str());

    // HandlInst — 2=auto, no broker intervention.
    appendTag(msg, 21, '2');

    // Symbol — format symbol() uint32 as decimal string.
    {
        char sym[16]{};
        std::snprintf(sym, sizeof(sym), "%u", order.symbol());
        appendTag(msg, 55, sym);
    }

    // Side — 1=Buy, 2=Sell.
    const char side = (order.id() >> 63u) ? '2' : '1';
    appendTag(msg, 54, side);

    // OrderQty — simulation default 100.
    appendTag(msg, 38, static_cast<uint64_t>(100u));

    // OrdType — 1=Market (IOrder has no price() method; production: 2=Limit).
    appendTag(msg, 40, '1');

    // TimeInForce — 0=Day.
    appendTag(msg, 59, '0');

    // TransactTime.
    appendTag(msg, 60, currentTimeStr().c_str());

    // Account.
    if (!cfg_.account.empty()) {
        appendTag(msg, 1, cfg_.account.c_str());
    }

    const std::size_t body_start = msg.find("35=");
    finalizeMessage(msg, body_start);
    doSend(msg);
}

// ============================================================================
// cancel() — build and transmit FIX OrderCancelRequest (35=F)
// ============================================================================
// Key body tags:
//   41  = OrigClOrdID    original order's ClOrdID
//   11  = ClOrdID        new unique ID for this cancel request
//   55  = Symbol         (required by FIX 4.2 even for cancel)
//   54  = Side
//   60  = TransactTime
// ============================================================================
void FixSession::cancel(ClOrdId id)
{
    if (!connected_) {
        std::printf("[FixSession] cancel() called while disconnected — dropping\n");
        return;
    }

    std::string msg;
    msg.reserve(256);
    buildHeader(msg, 'F');   // 35=F OrderCancelRequest

    // OrigClOrdID — the order being cancelled.
    appendTag(msg, 41,  clOrdIdStr(id).c_str());

    // ClOrdID for this cancel request (use id | bit62 as a synthetic new id).
    const ClOrdId cancel_id = id | (1ull << 62u);
    appendTag(msg, 11,  clOrdIdStr(cancel_id).c_str());

    // Symbol — FIX 4.2 requires this.  Format symbol as decimal (simulation).
    // We don't have the symbol from just an id; use "UNK" for simulation.
    appendTag(msg, 55, "UNK");

    // Side — same heuristic as send().
    const char side = (id >> 63u) ? '2' : '1';
    appendTag(msg, 54, side);

    // TransactTime.
    appendTag(msg, 60, currentTimeStr().c_str());

    const std::size_t body_start = msg.find("35=");
    finalizeMessage(msg, body_start);
    doSend(msg);
}

// ============================================================================
// cancelReplace() — build FIX OrderCancelReplaceRequest (35=G)
// ============================================================================
// Key body tags:
//   41  = OrigClOrdID    original order's ClOrdID
//   11  = ClOrdID        new unique ID for the replacement
//   55  = Symbol
//   54  = Side
//   38  = OrderQty       new_qty
//   40  = OrdType        2=Limit (price provided)
//   44  = Price          new_price
//   59  = TimeInForce    0=Day
//   60  = TransactTime
// ============================================================================
void FixSession::cancelReplace(ClOrdId id, double new_price, uint32_t new_qty)
{
    if (!connected_) {
        std::printf("[FixSession] cancelReplace() while disconnected — dropping\n");
        return;
    }

    std::string msg;
    msg.reserve(512);
    buildHeader(msg, 'G');   // 35=G OrderCancelReplaceRequest

    // OrigClOrdID — order being replaced.
    appendTag(msg, 41, clOrdIdStr(id).c_str());

    // New ClOrdID — must be unique.  Use id | bit61 as synthetic replace id.
    const ClOrdId replace_id = id | (1ull << 61u);
    appendTag(msg, 11, clOrdIdStr(replace_id).c_str());

    // Symbol.
    appendTag(msg, 55, "UNK");

    // Side.
    const char side = (id >> 63u) ? '2' : '1';
    appendTag(msg, 54, side);

    // New quantity.
    appendTag(msg, 38, static_cast<uint64_t>(new_qty));

    // OrdType = 2=Limit (we have a price).
    appendTag(msg, 40, '2');

    // New price.
    appendTag(msg, 44, new_price);

    // TimeInForce = Day.
    appendTag(msg, 59, '0');

    // TransactTime.
    appendTag(msg, 60, currentTimeStr().c_str());

    const std::size_t body_start = msg.find("35=");
    finalizeMessage(msg, body_start);
    doSend(msg);
}

// ============================================================================
// Simulation injection methods
// ============================================================================

void FixSession::simulateExecReport(const FixExecReport& rpt) noexcept
{
    if (on_exec_) on_exec_(rpt);
}

void FixSession::simulateCancelReject(const FixCancelReject& rej) noexcept
{
    if (on_cancel_rej_) on_cancel_rej_(rej);
}

void FixSession::simulateHeartbeat() noexcept
{
    if (on_heartbeat_) on_heartbeat_();
}

void FixSession::simulateLogon() noexcept
{
    if (on_logon_) on_logon_();
}

void FixSession::simulateLogout() noexcept
{
    if (on_logout_) on_logout_();
}

// AGENT: done
