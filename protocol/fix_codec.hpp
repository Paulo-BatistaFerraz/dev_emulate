#pragma once
// ============================================================================
// fix_codec.hpp — FIX 4.2 Tag-Value Message Encoding / Decoding
// ============================================================================
// FIX (Financial Information eXchange) 4.2 is the dominant order routing and
// post-trade messaging protocol for equities, options, and FX.
//
// This codec handles the FIX tag-value wire format:
//   "8=FIX.4.2\x01 9=123\x01 35=D\x01 ... 10=042\x01"
//
// where:
//   - Fields are "tag=value" pairs delimited by SOH (ASCII 1 / '\x01')
//   - Tag 8  (BeginString) is always first: "8=FIX.4.2"
//   - Tag 9  (BodyLength) is always second: byte count from tag 35 to just
//             before the "10=" checksum field
//   - Tag 10 (CheckSum) is always last: 3-digit ASCII sum mod 256
//
// Design:
//   - Message stores fields in an unordered_map<uint16_t, string>.
//     This gives O(1) get/set/has with a simple API.
//     The map does NOT preserve insertion order; encode() therefore applies
//     a defined ordering: 8, 9, body fields (in insertion order), 10.
//     In practice FIX parsers are required to accept fields in any order
//     within the body, so unordered storage is spec-compliant.
//
//   - encode() is noexcept: it builds the wire string and computes checksum
//     automatically.  Callers never touch tags 8, 9, or 10 directly.
//
//   - decode() throws BadChecksum (a std::runtime_error subclass) if the
//     received checksum does not match.  All other errors (malformed fields,
//     missing tags) are silently ignored — parsers must tolerate partial
//     messages in some FIX gateway implementations.
//
//   - Convenience constructors cover the most common message types:
//       NewOrderSingle (35=D), OrderCancelRequest (35=F),
//       OrderCancelReplaceRequest (35=G), ExecutionReport (35=8)
//
// Thread safety:
//   Message objects are NOT thread-safe.  Each thread must own its own
//   Message instance.  encode() and decode() produce/consume std::string
//   which is safe to pass between threads after the call completes.
//
// FIX 4.2 reference: https://www.fixprotocol.org/specifications/fix4.2
// ============================================================================

#include <string>
#include <unordered_map>
#include <vector>
#include <cstdint>
#include <stdexcept>
#include <cstdio>       // snprintf

namespace fix {

// ============================================================================
// Section 1: FIX Tag Enumeration
// ============================================================================
// These are the FIX 4.2 standard tag numbers used by this codec.  The enum
// base type is uint16_t to allow comparison with raw parsed tags without
// casting.
//
// Tags not listed here are still valid — Message::set(uint16_t, string)
// accepts any tag number.  The enum just provides named constants for the
// most common tags to avoid magic numbers in calling code.
// ============================================================================

/// Standard FIX 4.2 tag numbers (partial list).
enum Tag : uint16_t {
    // -- Session-level (always present) --
    BeginString  =   8,   ///< "FIX.4.2" — protocol version
    BodyLength   =   9,   ///< Byte count of body (tags 35 to just before "10=")
    MsgType      =  35,   ///< Message type: 'D'=NewOrderSingle, '8'=ExecReport, etc.
    SenderCompID =  49,   ///< Unique ID of the message sender
    TargetCompID =  56,   ///< Unique ID of the intended message recipient
    MsgSeqNum    =  34,   ///< Message sequence number (1-based, per session)
    SendingTime  =  52,   ///< UTC timestamp: YYYYMMDD-HH:MM:SS.sss
    CheckSum     =  10,   ///< 3-digit checksum (always last field)

    // -- Order entry --
    Account      =   1,   ///< Account identifier
    HandlInst    =  21,   ///< Handling instruction: 1=manual, 2=auto-private, 3=auto-public
    ClOrdID      =  11,   ///< Client-assigned order ID (unique per session)
    OrigClOrdID  =  41,   ///< ClOrdID of the order being cancelled or replaced
    Symbol       =  55,   ///< Security symbol
    Side         =  54,   ///< '1'=buy, '2'=sell, '5'=short, '6'=short-exempt
    OrderQty     =  38,   ///< Order quantity
    OrdType      =  40,   ///< '1'=market, '2'=limit, '3'=stop, '4'=stop-limit
    Price        =  44,   ///< Limit price (for OrdType='2' or '4')
    TimeInForce  =  59,   ///< '0'=day, '1'=GTC, '3'=IOC, '4'=FOK, '6'=GTX
    TransactTime =  60,   ///< Time the order transaction occurred (UTC)

    // -- Execution report --
    ExecID       =  17,   ///< Exchange-assigned execution ID (unique per exec)
    OrdStatus    =  39,   ///< '0'=new, '1'=partial, '2'=filled, '4'=cancelled, '8'=rejected
    ExecType     = 150,   ///< '0'=new, '1'=partial, '2'=fill, '4'=cancel, '8'=reject, 'F'=trade
    LeavesQty    = 151,   ///< Remaining open quantity
    CumQty       =  14,   ///< Cumulative filled quantity
    AvgPx        =   6,   ///< Average fill price

    // -- Cancel / replace --
    CxlRejResponseTo = 434, ///< '1'=cancel, '2'=replace

    // -- Session control --
    TestReqID    = 112,   ///< Used in TestRequest / Heartbeat to echo back
    HeartBtInt   = 108,   ///< Heartbeat interval in seconds (in Logon)
    EncryptMethod =  98,  ///< Encryption method: 0=none (required in Logon)
    BeginSeqNo   =   7,   ///< First sequence number in ResendRequest
    EndSeqNo     =  16,   ///< Last sequence number in ResendRequest (0=infinity)
    GapFillFlag  = 123,   ///< 'Y' if SequenceReset is a gap fill
    NewSeqNo     =  36,   ///< New sequence number in SequenceReset

    // -- Security identification --
    SecurityID   =  48,   ///< Exchange-assigned security identifier
    IDSource     =  22,   ///< Source of SecurityID: '1'=CUSIP, '4'=ISIN, '8'=Exchange

    // -- Text / free-form --
    Text         =  58,   ///< Free-text description (e.g., rejection reason)

    // -- Misc --
    RefSeqNum    =  45,   ///< Reference sequence number in Reject or ResendRequest
    RefTagID     = 371,   ///< Tag number in field that caused session-level Reject
    SessionRejectReason = 373, ///< Reason for session-level Reject
    PossResend   =  97,   ///< 'Y' if message may be a duplicate
    ResetSeqNumFlag = 141, ///< 'Y' to reset sequence numbers in Logon
    MaxFloor     = 111,   ///< Iceberg quantity (displayed portion)
    ExecBroker   =  76,   ///< Broker executing the order
    OrderCapacity = 528,  ///< 'A'=agency, 'P'=principal, 'R'=riskless
    ExDestination =  100, ///< Execution destination (exchange / ECN)
};

// ============================================================================
// Section 2: FIX Message Type String Constants
// ============================================================================
// These are the values used in tag 35=MsgType.  They are single-char or
// two-char ASCII strings, NOT integers.
// ============================================================================

// Session-level messages (both sides)
static constexpr const char* MT_HEARTBEAT          = "0";   ///< Tag 35=0
static constexpr const char* MT_TEST_REQUEST        = "1";   ///< Tag 35=1
static constexpr const char* MT_RESEND_REQUEST      = "2";   ///< Tag 35=2
static constexpr const char* MT_REJECT              = "3";   ///< Tag 35=3 (session-level)
static constexpr const char* MT_SEQUENCE_RESET      = "4";   ///< Tag 35=4
static constexpr const char* MT_LOGOUT              = "5";   ///< Tag 35=5
static constexpr const char* MT_LOGON               = "A";   ///< Tag 35=A

// Application messages — client → exchange
static constexpr const char* MT_NEW_ORDER_SINGLE    = "D";   ///< Tag 35=D
static constexpr const char* MT_ORDER_CANCEL_REQ    = "F";   ///< Tag 35=F
static constexpr const char* MT_ORDER_CANCEL_REPLACE = "G";  ///< Tag 35=G (a.k.a. OrderAmend)
static constexpr const char* MT_ORDER_STATUS_REQ    = "H";   ///< Tag 35=H

// Application messages — exchange → client
static constexpr const char* MT_EXECUTION_REPORT    = "8";   ///< Tag 35=8
static constexpr const char* MT_CANCEL_REJECT       = "9";   ///< Tag 35=9 (order cancel reject)

// ============================================================================
// Section 3: BadChecksum Exception
// ============================================================================
// decode() throws this when the received tag-10 checksum does not match the
// computed checksum.  Callers should catch this and either drop the message
// or request a resend.
// ============================================================================

/// Exception thrown by decode() when checksum verification fails.
struct BadChecksum : std::runtime_error {
    explicit BadChecksum(const std::string& msg)
        : std::runtime_error(msg) {}
};

// ============================================================================
// Section 4: Message Class
// ============================================================================
// Message is a container for FIX tag-value pairs.  Tags are uint16_t keys;
// values are strings.
//
// Usage pattern (encode):
//   fix::Message m;
//   m.set(fix::Tag::MsgType, "D");
//   m.set(fix::Tag::ClOrdID, "order-001");
//   m.set(fix::Tag::Symbol,  "AAPL");
//   m.set(fix::Tag::Side,    "1");
//   m.set(fix::Tag::OrderQty, "100");
//   m.set(fix::Tag::OrdType,  "2");
//   m.set(fix::Tag::Price,    "150.00");
//   std::string wire = fix::encode(m);
//
// Usage pattern (decode):
//   fix::Message m = fix::decode(raw_string);
//   std::string type = m.get(fix::Tag::MsgType);  // "D"
// ============================================================================

class Message {
public:
    // -----------------------------------------------------------------------
    // Constructors / assignment
    // -----------------------------------------------------------------------

    Message() = default;
    Message(const Message&) = default;
    Message(Message&&) noexcept = default;
    Message& operator=(const Message&) = default;
    Message& operator=(Message&&) noexcept = default;

    // -----------------------------------------------------------------------
    // Field access
    // -----------------------------------------------------------------------

    /// Return the value of tag `t`.
    /// Throws std::out_of_range if tag is not present.
    [[nodiscard]] std::string get(Tag t) const;

    /// Return the value of a raw tag number.
    /// Throws std::out_of_range if tag is not present.
    [[nodiscard]] std::string get(uint16_t t) const;

    /// Return the value of tag `t`, or `default_val` if not present.
    [[nodiscard]] std::string getOr(Tag t, const std::string& default_val) const;

    /// Return the value of a raw tag number, or `default_val` if not present.
    [[nodiscard]] std::string getOr(uint16_t t, const std::string& default_val) const;

    /// Set tag `t` to `val`.  Overwrites any existing value.
    void set(Tag t, std::string val);

    /// Set a raw tag number to `val`.
    void set(uint16_t t, std::string val);

    /// Return true if tag `t` is present.
    [[nodiscard]] bool has(Tag t) const noexcept;

    /// Return true if a raw tag number is present.
    [[nodiscard]] bool has(uint16_t t) const noexcept;

    /// Remove tag `t` if present.  No-op if not present.
    void remove(Tag t) noexcept;

    /// Remove a raw tag number if present.
    void remove(uint16_t t) noexcept;

    /// Clear all fields.
    void clear() noexcept { fields_.clear(); order_.clear(); }

    /// Return all fields (read-only).  Note: map iteration order is unspecified.
    [[nodiscard]] const std::unordered_map<uint16_t, std::string>& fields() const noexcept
    { return fields_; }

    /// Return the number of fields stored (including all user-set tags).
    [[nodiscard]] std::size_t size() const noexcept { return fields_.size(); }

    // -----------------------------------------------------------------------
    // Insertion-order tracking
    // -----------------------------------------------------------------------
    // FIX requires certain fields to appear in a specific order (8, 9 first;
    // 10 last).  Within the body, most implementations accept any order.
    // We track insertion order so encode() can reproduce it for repeatability
    // in tests and for gateways that enforce body ordering.
    // -----------------------------------------------------------------------

    /// Return tags in the order they were first inserted (no duplicates).
    [[nodiscard]] const std::vector<uint16_t>& insertionOrder() const noexcept
    { return order_; }

private:
    std::unordered_map<uint16_t, std::string> fields_;  ///< tag → value map
    std::vector<uint16_t> order_;                        ///< insertion order
};

// ============================================================================
// Section 5: encode() — Message → Wire Format
// ============================================================================
// Builds the full FIX wire string including:
//   1. "8=FIX.4.2\x01"
//   2. "9=<body_length>\x01"
//   3. Body: all fields except 8, 9, 10, in insertion order
//   4. "10=<checksum>\x01"
//
// BodyLength definition (FIX 4.2 spec, section 2.3):
//   The byte count of everything between "9=X\x01" and "10=" (inclusive of
//   the delimiter after BodyLength but NOT including "10=XXX\x01" itself).
//   In practice: length of all body tag=value\x01 pairs, starting from tag 35.
//
// CheckSum definition:
//   Sum of all bytes from the first "8" through the SOH after BodyLength field
//   PLUS all body bytes, mod 256.  Equivalently: sum of ALL bytes from start
//   of message up to (but not including) "10=").
//
// noexcept: this function does not throw.  All failures produce an empty
// string or a partially formed string (should not happen in practice).
// ============================================================================

/// Encode a Message to the FIX 4.2 wire format.
/// Tags 8 (BeginString), 9 (BodyLength), and 10 (CheckSum) are computed
/// automatically and must NOT be set in the Message.
///
/// @param msg  The message to encode.  Must have at least tag 35 set.
/// @return     The complete FIX wire string including framing and checksum.
[[nodiscard]] std::string encode(const Message& msg) noexcept;

// ============================================================================
// Section 6: decode() — Wire Format → Message
// ============================================================================
// Parses a FIX wire string into a Message.
//
// The delimiter '\x01' (SOH) is used to split fields.
// Each field is split on the first '=' character.
// Tags 8, 9, and 10 are included in the returned Message.
//
// Checksum verification:
//   Computes the checksum of everything before "10=" and compares with the
//   received tag-10 value.  Throws BadChecksum if they differ.
//
// Error handling:
//   - Malformed fields (no '=', empty tag, non-numeric tag) are silently skipped.
//   - Missing checksum field: throws BadChecksum("missing tag 10").
//   - Duplicate tags: later value overwrites earlier (last-wins).
// ============================================================================

/// Decode a FIX wire string into a Message.
/// Throws BadChecksum if the checksum is invalid.
///
/// @param raw  The raw FIX wire string (SOH-delimited).
/// @return     Decoded Message with all fields populated.
/// @throws     BadChecksum if tag-10 checksum does not match computed value.
[[nodiscard]] Message decode(const std::string& raw);

// ============================================================================
// Section 7: Convenience Message Constructors
// ============================================================================
// These factory functions build fully-formed Messages for common message types.
// Callers should set SenderCompID (49) and TargetCompID (56) before encoding,
// or pass them to the factory.
//
// All factories set:
//   Tag 8  (BeginString) — NOT set here; encode() adds it automatically
//   Tag 35 (MsgType)     — set appropriately
//   Tag 49 (SenderCompID) — defaults to "EMULATOR"
//   Tag 56 (TargetCompID) — defaults to "EXCHANGE"
//   Tag 34 (MsgSeqNum)   — defaults to "1" (caller must manage sequence numbers)
//   Tag 52 (SendingTime) — defaults to "19700101-00:00:00.000" (caller sets real time)
// ============================================================================

/// Build a NewOrderSingle (35=D) message.
///
/// @param sender         SenderCompID (tag 49)
/// @param target         TargetCompID (tag 56)
/// @param cl_ord_id      Client order ID (tag 11) — must be unique per session
/// @param symbol         Security symbol (tag 55)
/// @param side           '1'=buy, '2'=sell, '5'=short, '6'=short-exempt (tag 54)
/// @param qty            Order quantity (tag 38)
/// @param price          Limit price in dollars; 0.0 if market order (tag 44)
/// @param ord_type       '1'=market, '2'=limit (tag 40)
/// @param time_in_force  '0'=day, '3'=IOC, '4'=FOK, '6'=GTX (tag 59)
/// @param seq_num        Message sequence number (tag 34); defaults to 1
/// @param sending_time   UTC timestamp string (tag 52); defaults to epoch
/// @return               Populated Message ready to encode()
[[nodiscard]] Message newOrderSingle(
    const std::string& sender,
    const std::string& target,
    const std::string& cl_ord_id,
    const std::string& symbol,
    char               side,
    uint32_t           qty,
    double             price,
    char               ord_type       = '2',
    char               time_in_force  = '0',
    uint32_t           seq_num        = 1,
    const std::string& sending_time   = "19700101-00:00:00.000");

/// Overload of newOrderSingle with default sender/target for quick testing.
[[nodiscard]] Message newOrderSingle(
    const std::string& cl_ord_id,
    const std::string& symbol,
    char               side,
    uint32_t           qty,
    double             price,
    char               ord_type       = '2',
    char               time_in_force  = '0');

/// Build an OrderCancelRequest (35=F) message.
///
/// @param sender          SenderCompID
/// @param target          TargetCompID
/// @param orig_cl_ord_id  ClOrdID of the order to cancel (tag 41)
/// @param cl_ord_id       New ClOrdID for this cancel request (tag 11)
/// @param symbol          Security symbol (tag 55)
/// @param side            Side of the original order (tag 54)
/// @param seq_num         Message sequence number
/// @param sending_time    UTC timestamp string
/// @return                Populated Message ready to encode()
[[nodiscard]] Message orderCancelRequest(
    const std::string& sender,
    const std::string& target,
    const std::string& orig_cl_ord_id,
    const std::string& cl_ord_id,
    const std::string& symbol,
    char               side,
    uint32_t           seq_num        = 1,
    const std::string& sending_time   = "19700101-00:00:00.000");

/// Overload with default sender/target.
[[nodiscard]] Message orderCancelRequest(
    const std::string& orig_cl_ord_id,
    const std::string& cl_ord_id,
    const std::string& symbol,
    char               side);

/// Build an OrderCancelReplaceRequest (35=G) message.
///
/// @param sender          SenderCompID
/// @param target          TargetCompID
/// @param orig_cl_ord_id  ClOrdID of the order to replace (tag 41)
/// @param cl_ord_id       New ClOrdID for the replacement (tag 11)
/// @param symbol          Security symbol (tag 55)
/// @param side            Side (tag 54)
/// @param new_qty         New quantity (tag 38)
/// @param new_price       New limit price (tag 44)
/// @param ord_type        Order type (tag 40)
/// @param time_in_force   TIF (tag 59)
/// @param seq_num         Message sequence number
/// @param sending_time    UTC timestamp string
/// @return                Populated Message ready to encode()
[[nodiscard]] Message orderCancelReplaceRequest(
    const std::string& sender,
    const std::string& target,
    const std::string& orig_cl_ord_id,
    const std::string& cl_ord_id,
    const std::string& symbol,
    char               side,
    uint32_t           new_qty,
    double             new_price,
    char               ord_type       = '2',
    char               time_in_force  = '0',
    uint32_t           seq_num        = 1,
    const std::string& sending_time   = "19700101-00:00:00.000");

/// Overload with default sender/target.
[[nodiscard]] Message orderCancelReplaceRequest(
    const std::string& orig_cl_ord_id,
    const std::string& cl_ord_id,
    const std::string& symbol,
    char               side,
    uint32_t           new_qty,
    double             new_price);

/// Build an ExecutionReport (35=8) message.
///
/// @param sender          SenderCompID
/// @param target          TargetCompID
/// @param cl_ord_id       Client order ID being reported on (tag 11)
/// @param exec_id         Exchange execution ID (tag 17)
/// @param symbol          Security symbol (tag 55)
/// @param side            Side (tag 54)
/// @param ord_status      '0'=new, '1'=partial, '2'=filled, '4'=cancelled, '8'=rejected (tag 39)
/// @param exec_type       Same as ord_status in most cases; 'F' for trade (tag 150)
/// @param leaves_qty      Remaining open quantity (tag 151)
/// @param cum_qty         Total filled quantity (tag 14)
/// @param avg_px          Average fill price (tag 6); 0.0 if no fills yet
/// @param seq_num         Message sequence number
/// @param sending_time    UTC timestamp string
/// @return                Populated Message ready to encode()
[[nodiscard]] Message executionReport(
    const std::string& sender,
    const std::string& target,
    const std::string& cl_ord_id,
    const std::string& exec_id,
    const std::string& symbol,
    char               side,
    char               ord_status,
    char               exec_type,
    uint32_t           leaves_qty,
    uint32_t           cum_qty,
    double             avg_px,
    uint32_t           seq_num        = 1,
    const std::string& sending_time   = "19700101-00:00:00.000");

/// Overload with default sender/target.
[[nodiscard]] Message executionReport(
    const std::string& cl_ord_id,
    const std::string& exec_id,
    char               ord_status,
    char               exec_type,
    uint32_t           leaves_qty,
    uint32_t           cum_qty,
    double             avg_px);

/// Build a Logon (35=A) message.
///
/// Required as the first message on a new FIX session.
/// Both sides exchange Logon messages to establish the session.
///
/// @param sender            SenderCompID
/// @param target            TargetCompID
/// @param heartbeat_int_s   Heartbeat interval in seconds (tag 108)
/// @param reset_seq_nums    If true, set tag 141=Y to reset sequence numbers
/// @param seq_num           Message sequence number (tag 34)
/// @return                  Populated Logon Message
[[nodiscard]] Message logon(
    const std::string& sender,
    const std::string& target,
    uint32_t           heartbeat_int_s = 30,
    bool               reset_seq_nums  = false,
    uint32_t           seq_num         = 1);

/// Build a Logout (35=5) message.
///
/// @param sender  SenderCompID
/// @param target  TargetCompID
/// @param text    Optional free-text reason (tag 58)
/// @param seq_num Message sequence number
/// @return        Populated Logout Message
[[nodiscard]] Message logout(
    const std::string& sender,
    const std::string& target,
    const std::string& text    = "",
    uint32_t           seq_num = 1);

/// Build a Heartbeat (35=0) message.
///
/// Sent periodically when no messages have been sent during the heartbeat
/// interval.  If sent in response to a TestRequest, includes TestReqID (112).
///
/// @param sender       SenderCompID
/// @param target       TargetCompID
/// @param test_req_id  If non-empty, echo it back in tag 112
/// @param seq_num      Message sequence number
/// @return             Populated Heartbeat Message
[[nodiscard]] Message heartbeat(
    const std::string& sender,
    const std::string& target,
    const std::string& test_req_id = "",
    uint32_t           seq_num     = 1);

/// Build a TestRequest (35=1) message.
///
/// Sent to verify the counterparty is alive when no messages are received
/// during the heartbeat interval.  The counterparty must respond with a
/// Heartbeat echoing the TestReqID.
///
/// @param sender       SenderCompID
/// @param target       TargetCompID
/// @param test_req_id  Arbitrary string to echo back (tag 112)
/// @param seq_num      Message sequence number
/// @return             Populated TestRequest Message
[[nodiscard]] Message testRequest(
    const std::string& sender,
    const std::string& target,
    const std::string& test_req_id,
    uint32_t           seq_num = 1);

/// Build a ResendRequest (35=2) message.
///
/// Requests retransmission of messages in the range [begin_seq, end_seq].
/// end_seq == 0 means "all messages from begin_seq onward".
///
/// @param sender       SenderCompID
/// @param target       TargetCompID
/// @param begin_seq_no First sequence number to request (tag 7)
/// @param end_seq_no   Last sequence number to request; 0 = infinity (tag 16)
/// @param seq_num      Message sequence number
/// @return             Populated ResendRequest Message
[[nodiscard]] Message resendRequest(
    const std::string& sender,
    const std::string& target,
    uint32_t           begin_seq_no,
    uint32_t           end_seq_no = 0,
    uint32_t           seq_num    = 1);

// ============================================================================
// Section 8: Utility Helpers
// ============================================================================

/// Format a double as a FIX price string with up to 6 decimal places.
/// Trailing zeros after the decimal point are preserved to 2dp minimum.
/// Examples: 10.0 → "10.00", 10.005 → "10.005", 100.0 → "100.00"
[[nodiscard]] std::string formatPrice(double price) noexcept;

/// Format an integer as a string (faster than std::to_string for small ints).
[[nodiscard]] std::string formatInt(uint64_t v) noexcept;

/// Return the current UTC time as a FIX SendingTime string: "YYYYMMDD-HH:MM:SS.sss"
/// Returns epoch string "19700101-00:00:00.000" if the system clock is not available.
[[nodiscard]] std::string currentSendingTime() noexcept;

} // namespace fix

// AGENT: done
