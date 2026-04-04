// ============================================================================
// fix_codec.cpp — FIX 4.2 Tag-Value Message Encoding / Decoding
// ============================================================================
// This file implements the fix::Message class methods and the encode()/decode()
// free functions declared in fix_codec.hpp.
//
// Implementation overview:
//
// encode():
//   1.  Build "body" string: iterate fields in insertion order, skipping tags
//       8, 9, and 10 (which are auto-generated).  Each field is serialised as
//       "TAG=VALUE\x01".
//   2.  Compute BodyLength = byte count of the body string.
//   3.  Build header: "8=FIX.4.2\x01" + "9=<BodyLength>\x01"
//   4.  Compute CheckSum over (header + body).
//   5.  Append "10=<CheckSum>\x01" and return the full string.
//
//   Note on BodyLength (FIX 4.2 spec, Appendix B):
//     BodyLength = number of bytes from the first byte of tag 35 through the
//     delimiter of the last body field (the SOH after the last body field value).
//     Header fields 8 and 9 are excluded; trailer field 10 is excluded.
//
//   Note on CheckSum:
//     Sum of ALL bytes from byte 0 of the message ("8") through the SOH
//     immediately before "10=", modulo 256.  Formatted as 3-digit ASCII ("042").
//
// decode():
//   1.  Find the position of "10=" in the raw string to determine the checksum
//       coverage range.
//   2.  Compute the expected checksum over raw[0..pos_of_10).
//   3.  Extract and compare with the received checksum (tag 10 value).
//   4.  Parse all "tag=value\x01" pairs into the Message.
//
// Performance notes:
//   - encode() does two string allocations: body and result.  For the message
//     sizes typical in FIX order routing (< 512 bytes), this is fast enough.
//   - decode() uses string::find and substr.  For production use at high
//     message rates, a zero-copy parser using string_view would be preferred.
//   - Both functions avoid any heap allocation in the hot checksum computation.
// ============================================================================

#include "fix_codec.hpp"
#include "wire_utils.hpp"

#include <algorithm>   // std::find
#include <cctype>      // std::isdigit
#include <cstdio>      // snprintf
#include <ctime>       // time, gmtime, strftime
#include <cstring>     // strlen
#include <sstream>     // ostringstream (for formatPrice)
#include <iomanip>     // setprecision, fixed

namespace fix {

// ============================================================================
// Section 1: Message class method implementations
// ============================================================================

// ---------------------------------------------------------------------------
// get(Tag) — return field value, throw if absent
// ---------------------------------------------------------------------------
// We deliberately throw std::out_of_range (not a FIX-specific exception)
// because the caller normally checks has() before calling get(), and a
// missing-field exception indicates a programmer error or a malformed message.
// ---------------------------------------------------------------------------

std::string Message::get(Tag t) const
{
    // Delegate to the uint16_t overload
    return get(static_cast<uint16_t>(t));
}

std::string Message::get(uint16_t t) const
{
    auto it = fields_.find(t);
    if (it == fields_.end()) {
        // Include the tag number in the error message to aid debugging
        throw std::out_of_range(
            "fix::Message::get: tag " + std::to_string(t) + " not present");
    }
    return it->second;
}

// ---------------------------------------------------------------------------
// getOr(Tag, default) — return field value or default
// ---------------------------------------------------------------------------

std::string Message::getOr(Tag t, const std::string& default_val) const
{
    return getOr(static_cast<uint16_t>(t), default_val);
}

std::string Message::getOr(uint16_t t, const std::string& default_val) const
{
    auto it = fields_.find(t);
    if (it == fields_.end()) {
        return default_val;
    }
    return it->second;
}

// ---------------------------------------------------------------------------
// set(Tag, string) — upsert a field
// ---------------------------------------------------------------------------
// If the tag already exists in the map, update its value in-place.
// If not, insert a new entry and append the tag to the insertion-order vector.
//
// We maintain insertion order so that encode() can reproduce field order
// deterministically.  This matters for unit tests and for FIX gateways that
// enforce body field ordering.
// ---------------------------------------------------------------------------

void Message::set(Tag t, std::string val)
{
    set(static_cast<uint16_t>(t), std::move(val));
}

void Message::set(uint16_t t, std::string val)
{
    auto [it, inserted] = fields_.emplace(t, std::string{});
    it->second = std::move(val);
    if (inserted) {
        // Record insertion order for new tags
        order_.push_back(t);
    }
    // Note: if tag already existed (inserted == false), order_ is unchanged,
    // preserving the original insertion position.
}

// ---------------------------------------------------------------------------
// has(Tag) — check presence
// ---------------------------------------------------------------------------

bool Message::has(Tag t) const noexcept
{
    return has(static_cast<uint16_t>(t));
}

bool Message::has(uint16_t t) const noexcept
{
    return fields_.count(t) != 0;
}

// ---------------------------------------------------------------------------
// remove(Tag) — delete a field
// ---------------------------------------------------------------------------
// Remove from both the map and the insertion-order vector.
// We use std::remove + erase on the vector (O(n) where n = field count).
// For FIX messages (typically < 50 fields) this is entirely acceptable.
// ---------------------------------------------------------------------------

void Message::remove(Tag t) noexcept
{
    remove(static_cast<uint16_t>(t));
}

void Message::remove(uint16_t t) noexcept
{
    fields_.erase(t);
    order_.erase(std::remove(order_.begin(), order_.end(), t), order_.end());
}

// ============================================================================
// Section 2: Utility helpers (implementations)
// ============================================================================

// ---------------------------------------------------------------------------
// formatPrice() — double → FIX price string
// ---------------------------------------------------------------------------
// FIX prices are plain decimal strings.  We want at least 2 decimal places
// (to look like a price) but no more trailing zeros than necessary.
//
// Approach: print with 6 decimal places, then strip trailing zeros (but
// leave at least 2 decimal places).
//
// Examples:
//   10.0       → "10.00"
//   10.50      → "10.50"
//   10.005     → "10.0050" (after strip → "10.005")
//   150.12345  → "150.1235" (rounded at 6dp)
//   0.0        → "0.00"
// ---------------------------------------------------------------------------

std::string formatPrice(double price) noexcept
{
    // Print 6 decimal places
    char buf[64];
    int n = snprintf(buf, sizeof(buf), "%.6f", price);
    if (n <= 0 || n >= static_cast<int>(sizeof(buf))) {
        return "0.00";
    }

    std::string s(buf);

    // Find the decimal point
    auto dot_pos = s.find('.');
    if (dot_pos == std::string::npos) {
        // No decimal point (shouldn't happen with %.6f) — add one
        s += ".00";
        return s;
    }

    // Strip trailing zeros after the decimal point, preserving minimum 2dp
    // Minimum length to preserve: dot_pos + 1 (dot) + 2 (minimum 2dp) = dot_pos + 3
    std::size_t min_len = dot_pos + 3;  // e.g. "10.00" for dot at pos 2

    std::size_t last = s.size();
    while (last > min_len && s[last - 1] == '0') {
        --last;
    }
    s.resize(last);
    return s;
}

// ---------------------------------------------------------------------------
// formatInt() — uint64 → string (no locale formatting)
// ---------------------------------------------------------------------------

std::string formatInt(uint64_t v) noexcept
{
    // std::to_string is locale-independent for integers and always works
    return std::to_string(v);
}

// ---------------------------------------------------------------------------
// currentSendingTime() — current UTC time as FIX timestamp string
// ---------------------------------------------------------------------------
// Format: "YYYYMMDD-HH:MM:SS.sss"
// We use time() / gmtime() for portability.  Resolution is seconds; the
// millisecond field is always "000" unless the platform provides a sub-second
// clock (we don't bother here — production code would use std::chrono).
// ---------------------------------------------------------------------------

std::string currentSendingTime() noexcept
{
    std::time_t now = std::time(nullptr);
    if (now == static_cast<std::time_t>(-1)) {
        return "19700101-00:00:00.000";
    }
    std::tm tm_buf{};

    // gmtime_r (POSIX) or gmtime_s (MSVC) for thread safety
#if defined(_MSC_VER) || defined(__MINGW32__) || defined(__MINGW64__)
    if (gmtime_s(&tm_buf, &now) != 0) {
        return "19700101-00:00:00.000";
    }
    const std::tm* ptm = &tm_buf;
#else
    const std::tm* ptm = gmtime_r(&now, &tm_buf);
    if (!ptm) {
        return "19700101-00:00:00.000";
    }
#endif

    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%04d%02d%02d-%02d:%02d:%02d.000",
        ptm->tm_year + 1900,
        ptm->tm_mon + 1,
        ptm->tm_mday,
        ptm->tm_hour,
        ptm->tm_min,
        ptm->tm_sec);
    if (n <= 0 || n >= static_cast<int>(sizeof(buf))) {
        return "19700101-00:00:00.000";
    }
    return std::string(buf);
}

// ============================================================================
// Section 3: encode() — Message → FIX Wire Format
// ============================================================================
// Algorithm:
//
//  Step 1: Assemble the "body" — every field except tags 8, 9, 10.
//          We iterate the insertion-order vector so the body fields appear in
//          the order they were set on the Message.  This is important for:
//            (a) deterministic unit test output
//            (b) FIX gateways that require tag 35 to be the first body field
//
//  Step 2: Compute BodyLength = body.size().
//
//  Step 3: Assemble the header string:
//            "8=FIX.4.2\x01" + "9=<BodyLength>\x01"
//
//  Step 4: Compute the checksum over (header + body).
//            checksum = sum of all bytes in (header + body), mod 256.
//
//  Step 5: Format the checksum as a 3-digit zero-padded ASCII string.
//
//  Step 6: Return header + body + "10=<checksum>\x01"
//
// Important edge cases:
//   - If the caller sets tag 8, 9, or 10 on the Message, they are silently
//     skipped in the body.  encode() always regenerates them.
//   - The BeginString is always "FIX.4.2" — this codec does not support other
//     FIX versions.
// ============================================================================

std::string encode(const Message& msg) noexcept
{
    // FIX SOH (Start of Header) delimiter — ASCII 0x01
    static constexpr char SOH = '\x01';

    // -------------------------------------------------------------------------
    // Step 1: Build the body string (all fields except 8, 9, 10)
    // -------------------------------------------------------------------------
    // We pre-reserve a reasonable buffer to avoid repeated reallocations.
    // A typical FIX order message has ~15 fields averaging ~10 chars each,
    // so 512 bytes is a good starting point.

    std::string body;
    body.reserve(512);

    // Iterate fields in insertion order
    for (uint16_t tag : msg.insertionOrder()) {
        // Skip the three auto-generated framing tags
        if (tag == static_cast<uint16_t>(Tag::BeginString)) continue;
        if (tag == static_cast<uint16_t>(Tag::BodyLength))  continue;
        if (tag == static_cast<uint16_t>(Tag::CheckSum))    continue;

        // Retrieve the value (must exist since it's in the order vector)
        const auto& fields = msg.fields();
        auto it = fields.find(tag);
        if (it == fields.end()) continue;   // should not happen

        // Append "TAG=VALUE\x01"
        body += std::to_string(tag);
        body += '=';
        body += it->second;
        body += SOH;
    }

    // Also handle any fields NOT in the insertion order vector (shouldn't occur
    // with the current Message implementation, but defensive coding is important
    // for a protocol codec that will see malformed inputs):
    // (Intentionally skipped — we trust the Message invariant that every entry
    //  in fields_ also appears in order_.)

    // -------------------------------------------------------------------------
    // Step 2: Compute BodyLength
    // -------------------------------------------------------------------------
    // FIX 4.2 spec: BodyLength = byte count from tag 35 to the SOH of the
    // last body field (inclusive), i.e. body.size().
    const std::size_t body_length = body.size();

    // -------------------------------------------------------------------------
    // Step 3: Build the header
    // -------------------------------------------------------------------------
    // "8=FIX.4.2\x01" + "9=<body_length>\x01"
    // We format body_length as a plain decimal string (no leading zeros per spec).

    std::string header;
    header.reserve(32);
    header = "8=FIX.4.2";
    header += SOH;
    header += "9=";
    header += std::to_string(body_length);
    header += SOH;

    // -------------------------------------------------------------------------
    // Step 4 & 5: Compute checksum over (header + body)
    // -------------------------------------------------------------------------
    // We compute in two passes to avoid concatenating a potentially large string
    // just for checksum purposes.

    uint32_t checksum_accum = 0;
    for (unsigned char c : header) { checksum_accum += c; }
    for (unsigned char c : body)   { checksum_accum += c; }
    const uint8_t checksum_val = static_cast<uint8_t>(checksum_accum % 256u);

    // Format as 3-digit zero-padded string
    char cs_buf[8];
    snprintf(cs_buf, sizeof(cs_buf), "%03u", static_cast<unsigned>(checksum_val));

    // -------------------------------------------------------------------------
    // Step 6: Assemble and return the complete wire message
    // -------------------------------------------------------------------------

    std::string result;
    result.reserve(header.size() + body.size() + 16);
    result = std::move(header);
    result += body;
    result += "10=";
    result += cs_buf;
    result += SOH;

    return result;
}

// ============================================================================
// Section 4: decode() — FIX Wire Format → Message
// ============================================================================
// Algorithm:
//
//  Step 1: Find the "10=" substring to determine the checksum coverage boundary.
//          Everything before "10=" is checksummed.  If "10=" is absent, the
//          message is malformed — throw BadChecksum.
//
//  Step 2: Compute the expected checksum over raw[0..pos_of_10).
//
//  Step 3: Parse all "tag=value\x01" pairs from the full raw string.
//          Malformed pairs (no '=', empty string) are skipped silently.
//
//  Step 4: Compare the parsed tag-10 value with the computed checksum.
//          Throw BadChecksum if they differ.
//
//  Step 5: Return the populated Message.
//
// Edge cases:
//   - Multiple occurrences of the same tag: last value wins (later parse
//     overwrites earlier).  This is lenient behaviour for resent messages.
//   - "10=" might appear in a field value (unlikely in FIX but possible with
//     tag 58 free-text fields).  We search from the end to find the final
//     occurrence, which should be the actual checksum field.
//   - SOH characters in values are technically illegal in FIX 4.2 but we
//     handle them gracefully by treating them as field delimiters.
// ============================================================================

Message decode(const std::string& raw)
{
    // FIX SOH delimiter
    static constexpr char SOH = '\x01';

    // -------------------------------------------------------------------------
    // Step 1: Find the position of the checksum field "10=..."
    // -------------------------------------------------------------------------
    // We search for "\x0110=" (SOH followed by "10=") to find the start of the
    // trailer checksum field.  This avoids false matches on "10=" appearing in
    // field values (e.g., in Tag::Text).
    //
    // If this is the first field in the message (no preceding SOH), we also
    // check if the message starts with "10=".

    const std::string checksum_marker = std::string{SOH} + "10=";
    std::size_t checksum_field_start = raw.rfind(checksum_marker);

    std::size_t checksum_coverage_end = 0;  // bytes to checksum = raw[0..this)

    if (checksum_field_start != std::string::npos) {
        // The checksum coverage includes the SOH before "10=".
        // That SOH is at checksum_field_start.
        checksum_coverage_end = checksum_field_start + 1;  // include the preceding SOH
    } else if (raw.size() >= 3 && raw.substr(0, 3) == "10=") {
        // Degenerate case: message starts with checksum (shouldn't happen)
        checksum_coverage_end = 0;
    } else {
        // No checksum field found at all
        throw BadChecksum("fix::decode: tag 10 (CheckSum) not found in message");
    }

    // -------------------------------------------------------------------------
    // Step 2: Compute expected checksum
    // -------------------------------------------------------------------------

    uint32_t accum = 0;
    for (std::size_t i = 0; i < checksum_coverage_end; ++i) {
        accum += static_cast<uint8_t>(raw[i]);
    }
    const uint8_t expected_cs = static_cast<uint8_t>(accum % 256u);

    // -------------------------------------------------------------------------
    // Step 3: Parse all tag=value pairs
    // -------------------------------------------------------------------------
    // Split on SOH, then split each field on the first '='.

    Message msg;

    std::size_t pos = 0;
    const std::size_t raw_len = raw.size();

    while (pos < raw_len) {
        // Find the next SOH
        std::size_t soh_pos = raw.find(SOH, pos);
        if (soh_pos == std::string::npos) {
            // No trailing SOH — take the rest of the string as the final field
            soh_pos = raw_len;
        }

        // Extract the field substring: raw[pos..soh_pos)
        const std::size_t field_len = soh_pos - pos;

        if (field_len > 0) {
            // Find the '=' separator
            std::size_t eq_pos = raw.find('=', pos);

            if (eq_pos != std::string::npos && eq_pos < soh_pos) {
                // Extract tag (numeric substring before '=')
                const std::size_t tag_len = eq_pos - pos;

                if (tag_len > 0) {
                    // Parse tag number — must be all digits
                    uint32_t tag_num = 0;
                    bool valid_tag = true;

                    for (std::size_t i = pos; i < eq_pos; ++i) {
                        unsigned char c = static_cast<unsigned char>(raw[i]);
                        if (c < '0' || c > '9') {
                            valid_tag = false;
                            break;
                        }
                        tag_num = tag_num * 10 + (c - '0');
                    }

                    if (valid_tag && tag_num > 0 && tag_num <= 65535) {
                        // Extract value (everything between '=' and SOH)
                        const std::size_t val_start = eq_pos + 1;
                        const std::size_t val_len   = soh_pos - val_start;

                        std::string value = raw.substr(val_start, val_len);

                        msg.set(static_cast<uint16_t>(tag_num), std::move(value));
                    }
                    // else: invalid tag number — skip field silently
                }
                // else: empty tag (just "=value") — skip silently
            }
            // else: no '=' found in this field — skip silently
        }

        // Advance past the SOH
        pos = (soh_pos < raw_len) ? soh_pos + 1 : raw_len;
    }

    // -------------------------------------------------------------------------
    // Step 4: Verify checksum
    // -------------------------------------------------------------------------

    if (!msg.has(Tag::CheckSum)) {
        throw BadChecksum("fix::decode: tag 10 (CheckSum) field not parsed");
    }

    const std::string& received_cs_str = msg.get(Tag::CheckSum);

    // Parse the 3-digit received checksum
    if (received_cs_str.size() != 3) {
        throw BadChecksum(
            "fix::decode: tag 10 value '" + received_cs_str +
            "' is not a 3-digit checksum");
    }

    uint32_t received_cs_num = 0;
    for (char c : received_cs_str) {
        if (c < '0' || c > '9') {
            throw BadChecksum(
                "fix::decode: tag 10 value '" + received_cs_str +
                "' contains non-digit character");
        }
        received_cs_num = received_cs_num * 10 + static_cast<uint32_t>(c - '0');
    }

    const uint8_t received_cs = static_cast<uint8_t>(received_cs_num);

    if (received_cs != expected_cs) {
        char err_buf[128];
        snprintf(err_buf, sizeof(err_buf),
            "fix::decode: checksum mismatch: expected %03u, received %03u",
            static_cast<unsigned>(expected_cs),
            static_cast<unsigned>(received_cs));
        throw BadChecksum(std::string(err_buf));
    }

    // -------------------------------------------------------------------------
    // Step 5: Return the decoded message
    // -------------------------------------------------------------------------

    return msg;
}

// ============================================================================
// Section 5: newOrderSingle() factory
// ============================================================================
// FIX 4.2 NewOrderSingle (35=D):
//   Required fields (per spec):
//     8  = FIX.4.2        (BeginString — added by encode())
//     9  = <body_length>  (BodyLength  — added by encode())
//     35 = D              (MsgType)
//     49 = <sender>       (SenderCompID)
//     56 = <target>       (TargetCompID)
//     34 = <seq>          (MsgSeqNum)
//     52 = <time>         (SendingTime)
//     11 = <cl_ord_id>    (ClOrdID)
//     21 = 1              (HandlInst: 1=manual, 2=auto-private, 3=auto-public)
//     55 = <symbol>       (Symbol)
//     54 = <side>         (Side)
//     60 = <time>         (TransactTime)
//     38 = <qty>          (OrderQty)
//     40 = <ord_type>     (OrdType)
//     44 = <price>        (Price — required for limit orders)
//     59 = <tif>          (TimeInForce)
//     1  = TEST           (Account — optional but commonly required by exchanges)
//     10 = <checksum>     (CheckSum — added by encode())
//
// Field ordering follows the FIX 4.2 spec recommended order for the body.
// Most FIX engines accept any order but we match the spec for clean test output.
// ============================================================================

Message newOrderSingle(
    const std::string& sender,
    const std::string& target,
    const std::string& cl_ord_id,
    const std::string& symbol,
    char               side,
    uint32_t           qty,
    double             price,
    char               ord_type,
    char               time_in_force,
    uint32_t           seq_num,
    const std::string& sending_time)
{
    Message m;

    // Session header fields (in FIX required order)
    m.set(Tag::MsgType,      "D");                            // NewOrderSingle
    m.set(Tag::SenderCompID, sender);
    m.set(Tag::TargetCompID, target);
    m.set(Tag::MsgSeqNum,    formatInt(seq_num));
    m.set(Tag::SendingTime,  sending_time);

    // Application body fields
    m.set(Tag::ClOrdID,      cl_ord_id);
    m.set(Tag::HandlInst,    "1");                            // auto-private
    m.set(Tag::Account,      "TEST");                        // default test account
    m.set(Tag::Symbol,       symbol);
    m.set(Tag::Side,         std::string(1, side));           // '1' or '2'
    m.set(Tag::TransactTime, sending_time);                   // time of order creation
    m.set(Tag::OrderQty,     formatInt(qty));
    m.set(Tag::OrdType,      std::string(1, ord_type));       // '1'=mkt, '2'=limit

    // Price is required for limit orders; optional for market orders
    if (ord_type == '2' || ord_type == '4') {
        // Limit or stop-limit: include price
        m.set(Tag::Price, formatPrice(price));
    }

    m.set(Tag::TimeInForce,  std::string(1, time_in_force));  // '0'=day, '3'=IOC, etc.

    return m;
}

/// Overload with default sender/target
Message newOrderSingle(
    const std::string& cl_ord_id,
    const std::string& symbol,
    char               side,
    uint32_t           qty,
    double             price,
    char               ord_type,
    char               time_in_force)
{
    return newOrderSingle(
        "EMULATOR",               // default sender
        "EXCHANGE",               // default target
        cl_ord_id,
        symbol,
        side,
        qty,
        price,
        ord_type,
        time_in_force,
        1,                        // default seq num
        "19700101-00:00:00.000"  // default sending time
    );
}

// ============================================================================
// Section 6: orderCancelRequest() factory
// ============================================================================
// FIX 4.2 OrderCancelRequest (35=F):
//   Required fields:
//     35 = F              (MsgType)
//     49, 56, 34, 52      (session header)
//     41 = <orig_cl_ord>  (OrigClOrdID — the ID of the order being cancelled)
//     11 = <cl_ord_id>    (ClOrdID     — new unique ID for this cancel request)
//     55 = <symbol>       (Symbol)
//     54 = <side>         (Side — must match original order)
//     60 = <time>         (TransactTime)
//
// Note: OrderQty is optional in the cancel request.  Some exchanges require it.
// We omit it here; callers can add it if needed:
//   m.set(fix::Tag::OrderQty, "100");
//
// The exchange responds with:
//   ExecutionReport (35=8) with OrdStatus=4 on success, or
//   OrderCancelReject (35=9) on failure.
// ============================================================================

Message orderCancelRequest(
    const std::string& sender,
    const std::string& target,
    const std::string& orig_cl_ord_id,
    const std::string& cl_ord_id,
    const std::string& symbol,
    char               side,
    uint32_t           seq_num,
    const std::string& sending_time)
{
    Message m;

    // Session header
    m.set(Tag::MsgType,      "F");                       // OrderCancelRequest
    m.set(Tag::SenderCompID, sender);
    m.set(Tag::TargetCompID, target);
    m.set(Tag::MsgSeqNum,    formatInt(seq_num));
    m.set(Tag::SendingTime,  sending_time);

    // Application body — order identification
    m.set(Tag::OrigClOrdID,  orig_cl_ord_id);            // ID of order to cancel
    m.set(Tag::ClOrdID,      cl_ord_id);                 // new ID for this cancel req
    m.set(Tag::Symbol,       symbol);
    m.set(Tag::Side,         std::string(1, side));
    m.set(Tag::TransactTime, sending_time);

    return m;
}

/// Overload with default sender/target
Message orderCancelRequest(
    const std::string& orig_cl_ord_id,
    const std::string& cl_ord_id,
    const std::string& symbol,
    char               side)
{
    return orderCancelRequest(
        "EMULATOR",
        "EXCHANGE",
        orig_cl_ord_id,
        cl_ord_id,
        symbol,
        side,
        1,
        "19700101-00:00:00.000"
    );
}

// ============================================================================
// Section 7: orderCancelReplaceRequest() factory
// ============================================================================
// FIX 4.2 OrderCancelReplaceRequest (35=G):
//
//   Also called OrderAmendRequest or "cancel/replace".  This is an atomic
//   operation: the exchange cancels the existing order and immediately
//   creates a new one with the updated parameters.
//
//   Required fields:
//     35 = G              (MsgType)
//     49, 56, 34, 52      (session header)
//     41 = <orig_cl_ord>  (OrigClOrdID — ID of order being replaced)
//     11 = <cl_ord_id>    (ClOrdID     — new ID for replacement order)
//     21 = 1              (HandlInst)
//     55 = <symbol>       (Symbol)
//     54 = <side>         (Side)
//     60 = <time>         (TransactTime)
//     38 = <new_qty>      (OrderQty)
//     40 = <ord_type>     (OrdType)
//     44 = <new_price>    (Price — for limit orders)
//     59 = <tif>          (TimeInForce)
//
//   Note on priority:
//     If the new price improves the book (lower for buy, higher for sell),
//     the order LOSES its time priority and goes to the back of the queue.
//     If price is unchanged and quantity decreases, priority is preserved.
//     This is identical to how OUCH ReplaceOrder works.
//
//   The exchange responds with:
//     ExecutionReport (35=8) with ExecType='5' (Replace) on success, or
//     OrderCancelReject (35=9) on failure.
// ============================================================================

Message orderCancelReplaceRequest(
    const std::string& sender,
    const std::string& target,
    const std::string& orig_cl_ord_id,
    const std::string& cl_ord_id,
    const std::string& symbol,
    char               side,
    uint32_t           new_qty,
    double             new_price,
    char               ord_type,
    char               time_in_force,
    uint32_t           seq_num,
    const std::string& sending_time)
{
    Message m;

    // Session header
    m.set(Tag::MsgType,      "G");                       // OrderCancelReplaceRequest
    m.set(Tag::SenderCompID, sender);
    m.set(Tag::TargetCompID, target);
    m.set(Tag::MsgSeqNum,    formatInt(seq_num));
    m.set(Tag::SendingTime,  sending_time);

    // Order identification
    m.set(Tag::OrigClOrdID,  orig_cl_ord_id);
    m.set(Tag::ClOrdID,      cl_ord_id);
    m.set(Tag::HandlInst,    "1");
    m.set(Tag::Account,      "TEST");
    m.set(Tag::Symbol,       symbol);
    m.set(Tag::Side,         std::string(1, side));
    m.set(Tag::TransactTime, sending_time);

    // New order parameters
    m.set(Tag::OrderQty,     formatInt(new_qty));
    m.set(Tag::OrdType,      std::string(1, ord_type));

    if (ord_type == '2' || ord_type == '4') {
        m.set(Tag::Price, formatPrice(new_price));
    }

    m.set(Tag::TimeInForce, std::string(1, time_in_force));

    return m;
}

/// Overload with default sender/target
Message orderCancelReplaceRequest(
    const std::string& orig_cl_ord_id,
    const std::string& cl_ord_id,
    const std::string& symbol,
    char               side,
    uint32_t           new_qty,
    double             new_price)
{
    return orderCancelReplaceRequest(
        "EMULATOR",
        "EXCHANGE",
        orig_cl_ord_id,
        cl_ord_id,
        symbol,
        side,
        new_qty,
        new_price,
        '2',     // limit
        '0',     // day
        1,
        "19700101-00:00:00.000"
    );
}

// ============================================================================
// Section 8: executionReport() factory
// ============================================================================
// FIX 4.2 ExecutionReport (35=8):
//
//   This is the exchange's primary response to order actions.  One ExecReport
//   is sent for each of: order accepted (new), partial fill, full fill,
//   cancel confirmed, replace confirmed, reject.
//
//   Required fields:
//     35  = 8             (MsgType)
//     49, 56, 34, 52      (session header)
//     37  = <order_id>    (OrderID — exchange-assigned order identifier)
//     11  = <cl_ord_id>   (ClOrdID)
//     17  = <exec_id>     (ExecID — unique per execution event)
//     55  = <symbol>      (Symbol)
//     54  = <side>        (Side)
//     39  = <ord_status>  (OrdStatus: 0=new,1=partial,2=filled,4=cancel,8=reject)
//     150 = <exec_type>   (ExecType: same codes as OrdStatus + F=trade)
//     151 = <leaves_qty>  (LeavesQty: remaining open quantity)
//     14  = <cum_qty>     (CumQty: total filled quantity)
//     6   = <avg_px>      (AvgPx: average fill price; "0" if no fills)
//     60  = <time>        (TransactTime)
//
//   Optional (but commonly required by FIX engines):
//     40  = <ord_type>    (OrdType — echoed from original order)
//     38  = <orig_qty>    (OrderQty — original order quantity)
//
//   For fills, also set:
//     31  = <last_px>     (LastPx — price of THIS execution)
//     32  = <last_qty>    (LastShares — quantity of THIS execution)
//
// ExecType vs OrdStatus:
//   OrdStatus describes the current state of the order.
//   ExecType  describes WHY this execution report was generated.
//   They are often the same ('0'=new, '4'=cancel) but diverge for trades:
//     ExecType = 'F' (trade), OrdStatus = '1' (partial) or '2' (filled).
//
// AvgPx:
//   For the first execution report (new order, cancel, reject), avg_px = 0.
//   For fills: avg_px = total consideration / cum_qty.
//   The caller is responsible for tracking and passing the correct avg_px.
// ============================================================================

Message executionReport(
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
    uint32_t           seq_num,
    const std::string& sending_time)
{
    Message m;

    // Session header
    m.set(Tag::MsgType,      "8");                       // ExecutionReport
    m.set(Tag::SenderCompID, sender);
    m.set(Tag::TargetCompID, target);
    m.set(Tag::MsgSeqNum,    formatInt(seq_num));
    m.set(Tag::SendingTime,  sending_time);

    // Application body — execution identification
    m.set(Tag::ExecID,       exec_id);
    m.set(Tag::ClOrdID,      cl_ord_id);
    m.set(Tag::OrdStatus,    std::string(1, ord_status));
    m.set(Tag::ExecType,     std::string(1, exec_type));

    // Symbol and side
    m.set(Tag::Symbol,       symbol);
    m.set(Tag::Side,         std::string(1, side));

    // Quantities
    m.set(Tag::LeavesQty,    formatInt(leaves_qty));
    m.set(Tag::CumQty,       formatInt(cum_qty));

    // Average price (0.00 if no fills)
    m.set(Tag::AvgPx,        formatPrice(avg_px));

    // TransactTime — time the execution occurred
    m.set(Tag::TransactTime, sending_time);

    return m;
}

/// Overload with default sender/target
Message executionReport(
    const std::string& cl_ord_id,
    const std::string& exec_id,
    char               ord_status,
    char               exec_type,
    uint32_t           leaves_qty,
    uint32_t           cum_qty,
    double             avg_px)
{
    return executionReport(
        "EXCHANGE",   // exchange sends exec reports
        "EMULATOR",
        cl_ord_id,
        exec_id,
        "UNKNOWN",   // symbol unknown without original order context
        '1',         // buy by default
        ord_status,
        exec_type,
        leaves_qty,
        cum_qty,
        avg_px,
        1,
        "19700101-00:00:00.000"
    );
}

// ============================================================================
// Section 9: logon() factory
// ============================================================================
// FIX 4.2 Logon (35=A):
//
//   The Logon message is the first message exchanged on a new FIX session.
//   Both parties send a Logon and must receive a Logon in response before
//   exchanging application messages.
//
//   Required fields:
//     35  = A             (MsgType)
//     98  = 0             (EncryptMethod: 0=none — required by most FIX engines)
//     108 = <heartbeat>   (HeartBtInt: heartbeat interval in seconds)
//
//   Optional but common:
//     141 = Y/N           (ResetSeqNumFlag: 'Y' to reset sequence numbers)
//     553 = <username>    (Username — for password-protected sessions)
//     554 = <password>    (Password — for password-protected sessions)
//
//   Note on ResetSeqNumFlag:
//     If 'Y', both sides reset their sequence numbers to 1 starting with
//     this message (which itself has MsgSeqNum=1).  Used on session start.
//     If 'N' (or absent), sequence numbers continue from their last values.
// ============================================================================

Message logon(
    const std::string& sender,
    const std::string& target,
    uint32_t           heartbeat_int_s,
    bool               reset_seq_nums,
    uint32_t           seq_num)
{
    Message m;

    m.set(Tag::MsgType,       "A");                      // Logon
    m.set(Tag::SenderCompID,  sender);
    m.set(Tag::TargetCompID,  target);
    m.set(Tag::MsgSeqNum,     formatInt(seq_num));
    m.set(Tag::SendingTime,   currentSendingTime());
    m.set(Tag::EncryptMethod, "0");                      // no encryption
    m.set(Tag::HeartBtInt,    formatInt(heartbeat_int_s));

    if (reset_seq_nums) {
        m.set(Tag::ResetSeqNumFlag, "Y");
    }

    return m;
}

// ============================================================================
// Section 10: logout() factory
// ============================================================================
// FIX 4.2 Logout (35=5):
//
//   Sent by either side to terminate the FIX session.  The counterparty
//   should respond with a Logout and then close the TCP connection.
//
//   Optional:
//     58 = <text>   (Text: human-readable reason for logout)
// ============================================================================

Message logout(
    const std::string& sender,
    const std::string& target,
    const std::string& text,
    uint32_t           seq_num)
{
    Message m;

    m.set(Tag::MsgType,      "5");    // Logout
    m.set(Tag::SenderCompID, sender);
    m.set(Tag::TargetCompID, target);
    m.set(Tag::MsgSeqNum,    formatInt(seq_num));
    m.set(Tag::SendingTime,  currentSendingTime());

    if (!text.empty()) {
        m.set(Tag::Text, text);
    }

    return m;
}

// ============================================================================
// Section 11: heartbeat() factory
// ============================================================================
// FIX 4.2 Heartbeat (35=0):
//
//   Sent every HeartBtInt seconds when no other messages have been sent.
//   Also sent in response to a TestRequest — in that case, the TestReqID
//   from the TestRequest must be echoed back in tag 112.
//
//   Required:   session header only
//   Conditional: 112=<test_req_id> if this is a response to TestRequest
// ============================================================================

Message heartbeat(
    const std::string& sender,
    const std::string& target,
    const std::string& test_req_id,
    uint32_t           seq_num)
{
    Message m;

    m.set(Tag::MsgType,      "0");    // Heartbeat
    m.set(Tag::SenderCompID, sender);
    m.set(Tag::TargetCompID, target);
    m.set(Tag::MsgSeqNum,    formatInt(seq_num));
    m.set(Tag::SendingTime,  currentSendingTime());

    if (!test_req_id.empty()) {
        // Echo back the TestReqID to the requester
        m.set(Tag::TestReqID, test_req_id);
    }

    return m;
}

// ============================================================================
// Section 12: testRequest() factory
// ============================================================================
// FIX 4.2 TestRequest (35=1):
//
//   Sent when the counterparty has not sent any messages for HeartBtInt +
//   a tolerance (typically HeartBtInt + 1 second).  The counterparty must
//   respond with a Heartbeat containing the same TestReqID.
//
//   If no Heartbeat is received after a further HeartBtInt + tolerance,
//   the session is considered dead and should be terminated.
//
//   Required: 112=<test_req_id>  (TestReqID — arbitrary string, often a timestamp)
// ============================================================================

Message testRequest(
    const std::string& sender,
    const std::string& target,
    const std::string& test_req_id,
    uint32_t           seq_num)
{
    Message m;

    m.set(Tag::MsgType,      "1");                // TestRequest
    m.set(Tag::SenderCompID, sender);
    m.set(Tag::TargetCompID, target);
    m.set(Tag::MsgSeqNum,    formatInt(seq_num));
    m.set(Tag::SendingTime,  currentSendingTime());
    m.set(Tag::TestReqID,    test_req_id);        // must be non-empty

    return m;
}

// ============================================================================
// Section 13: resendRequest() factory
// ============================================================================
// FIX 4.2 ResendRequest (35=2):
//
//   Sent when a gap in sequence numbers is detected (i.e., a message was
//   expected but not received).  The counterparty should retransmit messages
//   in the requested range.
//
//   If the counterparty no longer has the messages (e.g., they were too old),
//   it sends SequenceReset (35=4) with GapFillFlag='Y' to skip over them.
//
//   Required:
//     7  = <begin_seq_no>   (BeginSeqNo: first sequence number to request)
//     16 = <end_seq_no>     (EndSeqNo:   last seq to request; 0 = all remaining)
//
//   Example: received seq 5 after seq 3 → missing seq 4.
//     BeginSeqNo=4, EndSeqNo=4 (request just the missing message).
//   Example: gap at session start → BeginSeqNo=1, EndSeqNo=0 (request all).
// ============================================================================

Message resendRequest(
    const std::string& sender,
    const std::string& target,
    uint32_t           begin_seq_no,
    uint32_t           end_seq_no,
    uint32_t           seq_num)
{
    Message m;

    m.set(Tag::MsgType,      "2");                       // ResendRequest
    m.set(Tag::SenderCompID, sender);
    m.set(Tag::TargetCompID, target);
    m.set(Tag::MsgSeqNum,    formatInt(seq_num));
    m.set(Tag::SendingTime,  currentSendingTime());
    m.set(Tag::BeginSeqNo,   formatInt(begin_seq_no));
    m.set(Tag::EndSeqNo,     formatInt(end_seq_no));     // 0 = "all remaining"

    return m;
}

} // namespace fix

// AGENT: done
