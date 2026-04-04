#pragma once
// ============================================================================
// ouch_messages.hpp — NASDAQ OUCH 4.2 Wire-Format Message Structs
// ============================================================================
// OUCH is the NASDAQ order-entry protocol: clients submit orders, cancels, and
// replaces; the exchange confirms, rejects, executes, and cancels them back.
//
// Transport: SoupBinTCP (TCP with a 2-byte big-endian length prefix per frame).
// Encoding:  All multi-byte integer fields are big-endian on the wire.
//            Character fields are ASCII, left-justified, space-padded.
//
// Two directions of messages:
//   Outbound (client → exchange):  EnterOrder 'O', ReplaceOrder 'U', CancelOrder 'X'
//   Inbound  (exchange → client):  OrderAccepted 'A', OrderRejected 'J',
//                                  OrderExecuted 'E', OrderCanceled 'C',
//                                  OrderReplaced 'U', SystemEvent 'S',
//                                  CancelPending 'P', CancelReject 'I',
//                                  PriorityUpdate 'T', BrokenTrade 'B',
//                                  AIQCanceled 'D'
//
// IMPORTANT: Do NOT use these structs as general-purpose order objects.
//   1. They have no padding — struct layout is exactly the wire bytes.
//   2. Multi-byte fields must be byte-swapped before use (wire::readBE).
//   3. Copy them off the wire into normalised order objects in the OMS.
//
// All structs are wrapped in #pragma pack(push,1) / pop to guarantee that the
// compiler inserts no padding bytes.  This lets the structs be cast directly
// onto a recv'd buffer (after alignment verification) or memcpy'd.
//
// OUCH 4.2 reference: NASDAQ OUCH Protocol Specification, version 4.2.
// Relevant sections:
//   Section 3: Connection and Session Management
//   Section 4: Outbound Messages
//   Section 5: Inbound Messages
//   Appendix A: Field Definitions
// ============================================================================

#include <cstdint>
#include <cstring>      // memcpy, memset, strlen
#include <cstddef>      // size_t
#include "wire_utils.hpp"

#pragma pack(push, 1)

namespace ouch {

// ============================================================================
// Constants — time_in_force field values
// ============================================================================
// OUCH encodes time-in-force as a uint32 with magic sentinel values.
// Values 0..99997 are reserved for a specific number of seconds.
// 99998 = "for the duration of pre-market + regular market hours" (GTX)
// 99999 = Immediate-Or-Cancel (IOC): fill immediately or cancel remainder
// ============================================================================

static constexpr uint32_t TIF_IOC         = 0;       ///< Immediate or Cancel
static constexpr uint32_t TIF_MARKET_HOURS = 99999;  ///< Good through market hours
static constexpr uint32_t TIF_GTX         = 99998;   ///< Good through extended hours

// ============================================================================
// Constants — display field values
// ============================================================================
static constexpr char DISPLAY_VISIBLE   = 'Y';   ///< Order is publicly displayed
static constexpr char DISPLAY_HIDDEN    = 'N';   ///< Order is non-displayed (dark)
static constexpr char DISPLAY_MIDPOINT  = 'M';   ///< Mid-point peg, non-displayed
static constexpr char DISPLAY_POST_ONLY = 'P';   ///< Post-only (maker-only), displayed

// ============================================================================
// Constants — capacity field values
// ============================================================================
static constexpr char CAPACITY_AGENCY     = 'A';  ///< Agency order (on behalf of customer)
static constexpr char CAPACITY_PRINCIPAL  = 'P';  ///< Proprietary / principal order
static constexpr char CAPACITY_RISKLESS   = 'R';  ///< Riskless principal (agency fill then match)

// ============================================================================
// Constants — intermarket_sweep field values
// ============================================================================
static constexpr char ISO_NO  = 'N';   ///< Not an Intermarket Sweep Order
static constexpr char ISO_YES = 'Y';   ///< Intermarket Sweep Order (bypass away markets)

// ============================================================================
// Constants — cross_type field values
// ============================================================================
static constexpr char CROSS_NONE        = 'N';   ///< No cross
static constexpr char CROSS_OPEN        = 'O';   ///< Opening cross
static constexpr char CROSS_CLOSE       = 'C';   ///< Closing cross
static constexpr char CROSS_HALT_IPO    = 'H';   ///< Halt/IPO cross
static constexpr char CROSS_SUPPLEMENTAL = 'S';  ///< Supplemental order for cross

// ============================================================================
// Constants — side field values
// ============================================================================
static constexpr char SIDE_BUY          = 'B';   ///< Buy order
static constexpr char SIDE_SELL         = 'S';   ///< Sell order
static constexpr char SIDE_SHORT        = 'T';   ///< Short sale
static constexpr char SIDE_SHORT_EXEMPT = 'E';   ///< Short sale exempt from locate

// ============================================================================
// Constants — liquidity_flag field values (OrderExecuted inbound)
// ============================================================================
static constexpr char LIQ_ADDED          = 'A';  ///< Liquidity added (maker, rebate)
static constexpr char LIQ_REMOVED        = 'R';  ///< Liquidity removed (taker, fee)
static constexpr char LIQ_ISO_TAKER      = 'X';  ///< ISO taker
static constexpr char LIQ_OPENING_CROSS  = 'O';  ///< Opening cross execution
static constexpr char LIQ_CLOSING_CROSS  = 'C';  ///< Closing cross execution
static constexpr char LIQ_HALT_CROSS     = 'H';  ///< Halt/IPO cross execution
static constexpr char LIQ_POST_NO_PREF   = 'P';  ///< Post-only, no preference
static constexpr char LIQ_RETAIL_PRICE   = 'r';  ///< Retail price improvement (taker)
static constexpr char LIQ_RETAIL_MAKER   = 'M';  ///< Retail price improvement maker

// ============================================================================
// Constants — cancel reason field values (OrderCanceled inbound)
// ============================================================================
static constexpr char CANCEL_USER        = 'U';  ///< Canceled at user's request
static constexpr char CANCEL_SUPERVISORY = 'D';  ///< Supervisory cancel (RegNMS / halts)
static constexpr char CANCEL_CLOSED      = 'E';  ///< Exchange closed

// ============================================================================
// Constants — reject reason field values (OrderRejected inbound)
// ============================================================================
static constexpr char REJECT_HALTED      = 'H';  ///< Security halted
static constexpr char REJECT_SHARES      = 'S';  ///< Too many shares (exceeds limit)
static constexpr char REJECT_PRICE       = 'P';  ///< Price outside allowable bands
static constexpr char REJECT_CROSS_TYPE  = 'X';  ///< Invalid cross type
static constexpr char REJECT_TOO_MANY    = 'E';  ///< Too many open orders for firm
static constexpr char REJECT_RESTRICTION = 'T';  ///< Trading restriction in effect
static constexpr char REJECT_FIRM        = 'F';  ///< Firm not authorised for this action
static constexpr char REJECT_UNKNOWN     = 'Z';  ///< Unspecified / catch-all reason

// ============================================================================
// Constants — order_state field values (OrderAccepted inbound)
// ============================================================================
static constexpr char STATE_LIVE = 'L';   ///< Order is live on the book
static constexpr char STATE_DEAD = 'D';   ///< Order did not rest (e.g., IOC fully filled)

// ============================================================================
// Constants — message type identifiers
// ============================================================================
// Outbound (client → exchange)
static constexpr char MSG_ENTER_ORDER   = 'O';
static constexpr char MSG_REPLACE_ORDER = 'U';
static constexpr char MSG_CANCEL_ORDER  = 'X';

// Inbound (exchange → client)
static constexpr char MSG_SYSTEM_EVENT      = 'S';
static constexpr char MSG_ORDER_ACCEPTED    = 'A';
static constexpr char MSG_ORDER_REJECTED    = 'J';
static constexpr char MSG_ORDER_EXECUTED    = 'E';
static constexpr char MSG_ORDER_CANCELED    = 'C';
static constexpr char MSG_ORDER_REPLACED    = 'U';   // same as outbound replace
static constexpr char MSG_CANCEL_PENDING    = 'P';
static constexpr char MSG_CANCEL_REJECT     = 'I';
static constexpr char MSG_PRIORITY_UPDATE   = 'T';
static constexpr char MSG_BROKEN_TRADE      = 'B';
static constexpr char MSG_AIQ_CANCELED      = 'D';

// ============================================================================
// Fixed field sizes (OUCH 4.2 spec, Appendix A)
// ============================================================================
static constexpr std::size_t ORDER_TOKEN_LEN = 14;  ///< Order token (client-assigned ID)
static constexpr std::size_t SYMBOL_LEN      = 8;   ///< Security symbol
static constexpr std::size_t FIRM_LEN        = 4;   ///< MPID / clearing firm

// ============================================================================
// Section 1: Outbound Messages — Client → Exchange
// ============================================================================
// These are messages the client sends to the exchange.  They are placed in
// the SoupBinTCP payload after the 2-byte length prefix.
//
// Wire layout (EnterOrder 'O'):
//   Offset  Size  Field
//      0      1   msg_type = 'O'
//      1     14   order_token       (ASCII left-just space-padded)
//     15      1   side              ('B', 'S', 'T', 'E')
//     16      4   shares            (big-endian uint32)
//     20      8   symbol            (ASCII left-just space-padded)
//     28      4   price             (big-endian uint32, price * 10000)
//     32      4   time_in_force     (big-endian uint32)
//     36      4   firm              (ASCII)
//     40      1   display
//     41      1   capacity
//     42      1   intermarket_sweep
//     43      4   min_qty           (big-endian uint32)
//     47      1   cross_type
//     48      1   customer_type
// Total: 49 bytes
// ============================================================================

/// EnterOrder — submit a new order to the exchange.
///
/// The client assigns a unique 14-char `order_token` for this session.
/// The exchange returns OrderAccepted or OrderRejected.
///
/// Field notes:
///   order_token  — left-justified, space-padded to 14 chars.  Must be unique
///                  within the current TCP session.  Use setOrderToken() helper.
///   shares       — number of shares to trade.  Must be > 0.
///   symbol       — exchange-listed security symbol (e.g. "AAPL    ").
///   price        — limit price in fixed-point: $10.0000 = 100000 on wire.
///                  For market orders, set price = 99999999 (OUCH sentinel).
///   time_in_force — how long the order stays on the book:
///                    0     = IOC (immediate or cancel)
///                    99999 = market hours (good through 4:00 PM ET)
///                    99998 = GTX (good through extended hours)
///                    1..99997 = seconds from order entry
///   firm         — 4-char Market Participant ID (MPID) of the submitting firm.
///   display      — 'Y' visible / 'N' non-displayed / 'M' mid-point peg.
///   capacity     — 'A' agency, 'P' principal, 'R' riskless principal.
///   intermarket_sweep — 'Y' if this is an ISO (exempt from away-market check).
///   min_qty      — minimum acceptable execution quantity (0 = no minimum).
///   cross_type   — 'N' regular, 'O' open, 'C' close, 'H' halt/IPO.
///   customer_type — 'R' retail (eligible for price improvement), ' ' other.
struct EnterOrder {
    char     msg_type        = MSG_ENTER_ORDER;
    char     order_token[ORDER_TOKEN_LEN];    ///< Client-assigned unique token
    char     side;                            ///< 'B' buy / 'S' sell / 'T' short / 'E' short-exempt
    uint32_t shares;                          ///< Quantity (big-endian on wire)
    char     symbol[SYMBOL_LEN];              ///< Security symbol, space-padded
    uint32_t price;                           ///< Limit price * 10000 (big-endian)
    uint32_t time_in_force;                   ///< TIF: 0=IOC, 99999=market, 99998=GTX
    char     firm[FIRM_LEN];                  ///< MPID / clearing firm ID
    char     display;                         ///< 'Y' displayed, 'N' non-displayed, 'M' midpoint
    char     capacity;                        ///< 'A' agency, 'P' principal, 'R' riskless
    char     intermarket_sweep;               ///< 'Y' ISO, 'N' regular
    uint32_t min_qty;                         ///< Min execution size (0 = no minimum)
    char     cross_type;                      ///< 'N' regular, 'O' open, 'C' close, 'H' halt/IPO
    char     customer_type;                   ///< 'R' retail eligible for price improvement, ' ' not
    // 1+14+1+4+8+4+4+4+1+1+1+4+1+1 = 49 bytes (OUCH 4.2 spec)
};
static_assert(sizeof(EnterOrder) == 49,
    "EnterOrder must be exactly 49 bytes (OUCH 4.2 spec)");

/// ReplaceOrder — modify the price or quantity of a live order.
///
/// The exchange atomically replaces the existing order (identified by
/// `existing_token`) with a new order (`replacement_token`).  Priority
/// on the book is lost if the price improves or quantity increases.
///
/// The client must provide a fresh `replacement_token` — the old token
/// is invalidated after a successful replace.
///
/// Field notes:
///   existing_token    — token of the order to replace.  Must be live (state 'L').
///   replacement_token — new token for the replaced order.
///   shares            — new quantity.  If smaller, partial cancel + replace.
///   price             — new limit price.  If lower (buy) or higher (sell), priority maintained.
///   time_in_force     — new TIF for the replaced order.
///   display           — new display mode.
///   intermarket_sweep — new ISO flag.
///   min_qty           — new minimum quantity.
///
/// Wire layout:
///   Offset  Size  Field
///      0      1   msg_type = 'U'
///      1     14   existing_token
///     15     14   replacement_token
///     29      4   shares
///     33      4   price
///     37      4   time_in_force
///     41      1   display
///     42      1   intermarket_sweep
///     43      4   min_qty
/// Total: 47 bytes
struct ReplaceOrder {
    char     msg_type         = MSG_REPLACE_ORDER;
    char     existing_token[ORDER_TOKEN_LEN];     ///< Token of order being replaced
    char     replacement_token[ORDER_TOKEN_LEN];  ///< New token for the replacement order
    uint32_t shares;                              ///< New quantity (big-endian)
    uint32_t price;                               ///< New price * 10000 (big-endian)
    uint32_t time_in_force;                       ///< New TIF
    char     display;                             ///< New display mode
    char     intermarket_sweep;                   ///< New ISO flag
    uint32_t min_qty;                             ///< New minimum quantity
};
static_assert(sizeof(ReplaceOrder) == 47,
    "ReplaceOrder must be exactly 47 bytes (OUCH 4.2 spec)");

/// CancelOrder — cancel all or part of a live order.
///
/// If `shares` == 0, the entire remaining quantity is cancelled.
/// If `shares` < remaining quantity, only `shares` are cancelled (partial cancel).
/// If `shares` >= remaining quantity, the entire order is cancelled.
///
/// The exchange responds with OrderCanceled (reason 'U') on success.
///
/// Wire layout:
///   Offset  Size  Field
///      0      1   msg_type = 'X'
///      1     14   order_token
///     15      4   shares  (0 = cancel all)
/// Total: 19 bytes
struct CancelOrder {
    char     msg_type   = MSG_CANCEL_ORDER;
    char     order_token[ORDER_TOKEN_LEN];  ///< Token of order to cancel
    uint32_t shares;                        ///< Shares to cancel (0 = full cancel)
};
static_assert(sizeof(CancelOrder) == 19,
    "CancelOrder must be exactly 19 bytes (OUCH 4.2 spec)");

// ============================================================================
// Section 2: Inbound Messages — Exchange → Client
// ============================================================================
// These are messages the exchange sends back to the client.  They arrive as
// SoupBinTCP frames (2-byte length prefix + payload).
//
// The client must inspect the first byte of the payload to determine message
// type, then dispatch to the appropriate handler.
// ============================================================================

/// SystemEvent — marks session lifecycle events.
///
/// Sent by the exchange to announce session start/end, market open/close, etc.
///
/// event_code values:
///   'S' — Start of Day (session start)
///   'E' — End of Day   (session end)
///
/// Wire layout:
///   Offset  Size  Field
///      0      1   msg_type = 'S'
///      1      4   timestamp  (seconds since midnight, big-endian)
///      5      1   event_code
/// Total: 6 bytes
struct SystemEvent {
    char     msg_type   = MSG_SYSTEM_EVENT;
    uint32_t timestamp;                     ///< Seconds since midnight (big-endian)
    char     event_code;                    ///< 'S' start-of-day, 'E' end-of-day
};
static_assert(sizeof(SystemEvent) == 6,
    "SystemEvent must be exactly 6 bytes (OUCH 4.2 spec)");

/// OrderAccepted — the exchange has accepted and queued the order.
///
/// Sent in response to a successful EnterOrder.  Contains the exchange-assigned
/// `order_ref` (a uint64 reference number used in subsequent messages), plus an
/// echo of all the fields from the EnterOrder for confirmation.
///
/// `order_state`:
///   'L' — order is live (resting on the book or partially filled)
///   'D' — order is dead (IOC that was not fully filled; fully executed)
///
/// `bbo_weight_indicator`:
///   '0' — order is not at or near the BBO
///   '1' — order improves the BBO
///   '2' — order is at the BBO
///   '3' — order is within the spread
///
/// Wire layout:
///   Offset  Size  Field
///      0      1   msg_type = 'A'
///      1      8   timestamp           (nanoseconds since midnight, big-endian)
///      9     14   order_token
///     23      1   side
///     24      4   shares
///     28      8   symbol
///     36      4   price
///     40      4   time_in_force
///     44      4   firm
///     48      1   display
///     49      8   order_ref
///     57      1   capacity
///     58      1   intermarket_sweep
///     59      4   min_qty
///     63      1   cross_type
///     64      1   order_state
///     65      1   bbo_weight_indicator
/// Total: 66 bytes
struct OrderAccepted {
    char     msg_type            = MSG_ORDER_ACCEPTED;
    uint64_t timestamp;                              ///< Nanoseconds since midnight (big-endian)
    char     order_token[ORDER_TOKEN_LEN];           ///< Echo of client order token
    char     side;                                   ///< 'B' buy / 'S' sell / 'T' short
    uint32_t shares;                                 ///< Accepted quantity (big-endian)
    char     symbol[SYMBOL_LEN];                     ///< Symbol (space-padded)
    uint32_t price;                                  ///< Price * 10000 (big-endian)
    uint32_t time_in_force;                          ///< TIF as submitted
    char     firm[FIRM_LEN];                         ///< MPID of submitting firm
    char     display;                                ///< Display mode as accepted
    uint64_t order_ref;                              ///< Exchange-assigned reference (big-endian)
    char     capacity;                               ///< Capacity as accepted
    char     intermarket_sweep;                      ///< ISO flag as accepted
    uint32_t min_qty;                                ///< Min qty as accepted
    char     cross_type;                             ///< Cross type as accepted
    char     order_state;                            ///< 'L' live, 'D' dead
    char     bbo_weight_indicator;                   ///< BBO weight '0'..'3'
};
static_assert(sizeof(OrderAccepted) == 66,
    "OrderAccepted must be exactly 66 bytes (OUCH 4.2 spec)");

/// OrderRejected — the exchange has rejected the order.
///
/// Sent when EnterOrder fails validation.  The `reason` field gives the
/// primary rejection cause, though the exchange may reject for multiple
/// reasons — only the first is reported.
///
/// reason values:
///   'H' — security is halted
///   'S' — too many shares (exceeds firm or market limit)
///   'P' — price outside acceptable bands (e.g., circuit breaker)
///   'X' — invalid cross type for this security
///   'E' — too many open orders for the firm
///   'T' — trading restriction (e.g., pre-open, regulatory halt)
///   'F' — firm not authorised (e.g., no locate for short sale)
///   'Z' — unspecified / unknown rejection
///
/// Wire layout:
///   Offset  Size  Field
///      0      1   msg_type = 'J'
///      1      8   timestamp
///      9     14   order_token
///     23      1   reason
/// Total: 24 bytes
struct OrderRejected {
    char     msg_type   = MSG_ORDER_REJECTED;
    uint64_t timestamp;                     ///< Nanoseconds since midnight (big-endian)
    char     order_token[ORDER_TOKEN_LEN];  ///< Echo of client order token
    char     reason;                        ///< Rejection reason code (see above)
};
static_assert(sizeof(OrderRejected) == 24,
    "OrderRejected must be exactly 24 bytes (OUCH 4.2 spec)");

/// OrderExecuted — a trade has occurred against this order.
///
/// Sent when all or part of the order is matched.  A single order may
/// receive multiple OrderExecuted messages (partial fills).  The
/// `executed_shares` field contains only the quantity for this execution;
/// accumulate CumQty in the OMS.
///
/// `execution_price` is the actual trade price (may differ from the order
/// price for cross orders or price-improvement scenarios).
///
/// `liquidity_flag`:
///   'A' — liquidity added (maker); firm receives a rebate
///   'R' — liquidity removed (taker); firm pays the take fee
///   'X' — ISO taker
///   'O' — opening cross execution
///   'C' — closing cross execution
///   'H' — halt/IPO cross execution
///   'r' — retail price improvement (taker)
///   'M' — retail price improvement (maker)
///
/// `match_number` is a unique cross-reference that links both sides of a
/// trade.  Used for trade reporting and bust/correct reconciliation.
///
/// Wire layout:
///   Offset  Size  Field
///      0      1   msg_type = 'E'
///      1      8   timestamp
///      9     14   order_token
///     23      4   executed_shares
///     27      4   execution_price
///     31      1   liquidity_flag
///     32      8   match_number
/// Total: 40 bytes
struct OrderExecuted {
    char     msg_type       = MSG_ORDER_EXECUTED;
    uint64_t timestamp;                             ///< Nanoseconds since midnight
    char     order_token[ORDER_TOKEN_LEN];          ///< Token of the executed order
    uint32_t executed_shares;                       ///< Shares in THIS execution (big-endian)
    uint32_t execution_price;                       ///< Trade price * 10000 (big-endian)
    char     liquidity_flag;                        ///< 'A' maker / 'R' taker / etc.
    uint64_t match_number;                          ///< Exchange match number (big-endian)
};
static_assert(sizeof(OrderExecuted) == 40,
    "OrderExecuted must be exactly 40 bytes (OUCH 4.2 spec)");

/// OrderCanceled — part or all of the order has been cancelled.
///
/// Sent when a CancelOrder succeeds, or when the exchange cancels the order
/// for administrative reasons (halt, end-of-day sweep, etc.).
///
/// `decremented_shares` is the quantity that was removed from the book.
/// After this message, the remaining quantity = prior_remaining - decremented.
/// If decremented == prior_remaining, the order is fully cancelled.
///
/// reason values:
///   'U' — user-requested cancel (response to CancelOrder)
///   'D' — supervisory cancel (forced by exchange / RegNMS routing)
///   'E' — exchange closed (end-of-day sweep)
///
/// Wire layout:
///   Offset  Size  Field
///      0      1   msg_type = 'C'
///      1      8   timestamp
///      9     14   order_token
///     23      4   decremented_shares
///     27      1   reason
/// Total: 28 bytes
struct OrderCanceled {
    char     msg_type         = MSG_ORDER_CANCELED;
    uint64_t timestamp;                              ///< Nanoseconds since midnight
    char     order_token[ORDER_TOKEN_LEN];           ///< Token of the cancelled order
    uint32_t decremented_shares;                     ///< Qty removed from book (big-endian)
    char     reason;                                 ///< 'U' user, 'D' supervisory, 'E' closed
};
static_assert(sizeof(OrderCanceled) == 28,
    "OrderCanceled must be exactly 28 bytes (OUCH 4.2 spec)");

/// OrderReplaced — the exchange has processed a ReplaceOrder request.
///
/// Sent in response to a successful ReplaceOrder.  Contains the full new state
/// of the order including the exchange-assigned new order_ref.
///
/// The old order_token is now invalid.  All subsequent messages will reference
/// the new `replacement_token`.
///
/// Wire layout:
///   Offset  Size  Field
///      0      1   msg_type = 'U'
///      1      8   timestamp
///      9     14   existing_token     (the old token)
///     23     14   replacement_token  (the new token)
///     37      4   shares             (new quantity)
///     41      4   price              (new price)
///     45      4   time_in_force
///     49      1   display
///     50      8   order_ref          (new exchange reference)
///     58      1   capacity
///     59      1   intermarket_sweep
///     60      4   min_qty
/// Total: 64 bytes
struct OrderReplaced {
    char     msg_type              = MSG_ORDER_REPLACED;
    uint64_t timestamp;                                    ///< Nanoseconds since midnight
    char     existing_token[ORDER_TOKEN_LEN];              ///< Old (invalidated) token
    char     replacement_token[ORDER_TOKEN_LEN];           ///< New token for the order
    uint32_t shares;                                       ///< New quantity (big-endian)
    uint32_t price;                                        ///< New price * 10000 (big-endian)
    uint32_t time_in_force;                                ///< New TIF
    char     display;                                      ///< New display mode
    uint64_t order_ref;                                    ///< New exchange reference number
    char     capacity;                                     ///< Capacity as accepted
    char     intermarket_sweep;                            ///< ISO flag
    uint32_t min_qty;                                      ///< Min qty
};
static_assert(sizeof(OrderReplaced) == 64,
    "OrderReplaced must be exactly 64 bytes (OUCH 4.2 spec)");

/// CancelPending — the exchange has acknowledged a cancel request but not
/// yet processed it.
///
/// Sent when a cancel is queued but the order is still live.  The client
/// should transition the order to "cancel pending" state in the OMS and
/// stop sending further requests against it.  An OrderCanceled message
/// will follow when the cancel is complete.
///
/// Wire layout:
///   Offset  Size  Field
///      0      1   msg_type = 'P'
///      1      8   timestamp
///      9     14   order_token
/// Total: 23 bytes
struct CancelPending {
    char     msg_type   = MSG_CANCEL_PENDING;
    uint64_t timestamp;                      ///< Nanoseconds since midnight
    char     order_token[ORDER_TOKEN_LEN];   ///< Token of the pending-cancel order
};
static_assert(sizeof(CancelPending) == 23,
    "CancelPending must be exactly 23 bytes (OUCH 4.2 spec)");

/// CancelReject — a cancel request was rejected.
///
/// Sent when the exchange cannot process a CancelOrder.  Possible causes:
/// the order has already been cancelled, fully executed, or the token is
/// unknown.
///
/// reason values:
///   'O' — too late to cancel (already in matching engine)
///   'S' — order is already cancelled
///   'E' — order token not found / unknown
///
/// Wire layout:
///   Offset  Size  Field
///      0      1   msg_type = 'I'
///      1      8   timestamp
///      9     14   order_token
///     23      1   reason
/// Total: 24 bytes
struct CancelReject {
    char     msg_type   = MSG_CANCEL_REJECT;
    uint64_t timestamp;                      ///< Nanoseconds since midnight
    char     order_token[ORDER_TOKEN_LEN];   ///< Token of the rejected cancel
    char     reason;                         ///< 'O' too late, 'S' already cancelled
};
static_assert(sizeof(CancelReject) == 24,
    "CancelReject must be exactly 24 bytes (OUCH 4.2 spec)");

/// PriorityUpdate — the order's priority on the book has changed.
///
/// Sent when an order loses or regains time priority, for example after a
/// partial cancel that reduces quantity.
///
/// Wire layout:
///   Offset  Size  Field
///      0      1   msg_type = 'T'
///      1      8   timestamp
///      9     14   order_token
///     23      4   price       (new book price)
///     27      1   display
///     28      8   order_ref   (new exchange reference)
/// Total: 36 bytes
struct PriorityUpdate {
    char     msg_type   = MSG_PRIORITY_UPDATE;
    uint64_t timestamp;                      ///< Nanoseconds since midnight
    char     order_token[ORDER_TOKEN_LEN];   ///< Token of the repriced order
    uint32_t price;                          ///< New price * 10000 (big-endian)
    char     display;                        ///< New display mode
    uint64_t order_ref;                      ///< New exchange reference number
};
static_assert(sizeof(PriorityUpdate) == 36,
    "PriorityUpdate must be exactly 36 bytes (OUCH 4.2 spec)");

/// BrokenTrade — a previously reported execution has been busted.
///
/// Sent when the exchange cancels a trade after the fact (e.g., erroneous
/// trade, regulatory bust).  The `match_number` links back to the original
/// OrderExecuted message.
///
/// reason values:
///   'E' — erroneous trade
///   'C' — consent of parties
///   'S' — supervisory
///   'X' — external (clearing)
///
/// Wire layout:
///   Offset  Size  Field
///      0      1   msg_type = 'B'
///      1      8   timestamp
///      9     14   order_token
///     23      8   match_number
///     31      1   reason
/// Total: 32 bytes
struct BrokenTrade {
    char     msg_type   = MSG_BROKEN_TRADE;
    uint64_t timestamp;                      ///< Nanoseconds since midnight
    char     order_token[ORDER_TOKEN_LEN];   ///< Token of the order with busted trade
    uint64_t match_number;                   ///< Match number of the busted trade
    char     reason;                         ///< Bust reason code
};
static_assert(sizeof(BrokenTrade) == 32,
    "BrokenTrade must be exactly 32 bytes (OUCH 4.2 spec)");

/// AIQCanceled — order quantity reduced by the All-or-None Intermarket Quoting
/// (AIQ) process.
///
/// Sent when part of an order's quantity is cancelled because it conflicts
/// with away-market obligations under RegNMS.
///
/// Wire layout:
///   Offset  Size  Field
///      0      1   msg_type = 'D'
///      1      8   timestamp
///      9     14   order_token
///     23      4   decremented_shares
///     27      4   original_shares
///     31      4   price
///     35      1   display
///     36      8   order_ref
/// Total: 44 bytes
struct AIQCanceled {
    char     msg_type         = MSG_AIQ_CANCELED;
    uint64_t timestamp;                              ///< Nanoseconds since midnight
    char     order_token[ORDER_TOKEN_LEN];           ///< Token of the affected order
    uint32_t decremented_shares;                     ///< Qty removed by AIQ (big-endian)
    uint32_t original_shares;                        ///< Order qty before AIQ (big-endian)
    uint32_t price;                                  ///< Order price * 10000
    char     display;                                ///< Display mode
    uint64_t order_ref;                              ///< Exchange reference number
};
static_assert(sizeof(AIQCanceled) == 44,
    "AIQCanceled must be exactly 44 bytes (OUCH 4.2 spec)");

// ============================================================================
// Section 3: Price Conversion Helpers
// ============================================================================
// OUCH encodes prices as fixed-point uint32 with 4 decimal places.
// $10.0000 = 100000 on the wire.  Max representable: $429496.7295.
//
// These helpers convert between wire format and double.
// ============================================================================

/// Convert OUCH wire price (uint32) to a double in dollars.
/// @param wire  The raw big-endian value AFTER byte-swapping to host order.
/// @return      Price in dollars, e.g. 100000 → 10.0000
[[nodiscard]] inline double ouchToPrice(uint32_t wire) noexcept
{
    return static_cast<double>(wire) / 10000.0;
}

/// Convert a double dollar price to OUCH wire format.
/// Rounds to nearest cent-fraction ($0.0001).
/// @param p  Price in dollars, e.g. 10.0000.
/// @return   Wire uint32 before byte-swapping, e.g. 100000.
[[nodiscard]] inline uint32_t priceToOuch(double p) noexcept
{
    // Add 0.5 for correct rounding to nearest integer tick
    return static_cast<uint32_t>(p * 10000.0 + 0.5);
}

// ============================================================================
// Section 4: Order Token Helpers
// ============================================================================
// The OUCH order_token is a 14-byte ASCII field, left-justified and
// space-padded to exactly 14 characters.  It must be unique within a
// SoupBinTCP session.  Callers typically embed a sequence number.
// ============================================================================

/// Fill an order_token field from a null-terminated string.
/// If `id` is shorter than 14 chars, the remainder is space-padded.
/// If `id` is longer than 14 chars, it is truncated to 14.
///
/// @param field  Pointer to a 14-byte token field in the struct.
/// @param id     Null-terminated source string.
inline void setOrderToken(char* field, const char* id) noexcept
{
    const std::size_t max_len = ORDER_TOKEN_LEN;
    std::size_t len = std::strlen(id);
    if (len > max_len) len = max_len;
    std::memcpy(field, id, len);
    if (len < max_len) {
        std::memset(field + len, ' ', max_len - len);
    }
}

/// Convenience: read order_token as a null-terminated std::string-like buffer.
/// Copies the 14-byte token into `out`, strips trailing spaces, adds '\0'.
/// `out` must be at least 15 bytes.
inline void getOrderToken(char* out, const char* field) noexcept
{
    // Copy all 14 chars
    std::memcpy(out, field, ORDER_TOKEN_LEN);
    // Walk backward to strip trailing spaces
    int end = static_cast<int>(ORDER_TOKEN_LEN) - 1;
    while (end >= 0 && out[end] == ' ') { --end; }
    out[end + 1] = '\0';
}

/// Fill a symbol field (8 bytes) from a null-terminated string.
inline void setSymbol(char* field, const char* sym) noexcept
{
    std::size_t len = std::strlen(sym);
    if (len > SYMBOL_LEN) len = SYMBOL_LEN;
    std::memcpy(field, sym, len);
    if (len < SYMBOL_LEN) {
        std::memset(field + len, ' ', SYMBOL_LEN - len);
    }
}

/// Fill a firm field (4 bytes) from a null-terminated string.
inline void setFirm(char* field, const char* firm) noexcept
{
    std::size_t len = std::strlen(firm);
    if (len > FIRM_LEN) len = FIRM_LEN;
    std::memcpy(field, firm, len);
    if (len < FIRM_LEN) {
        std::memset(field + len, ' ', FIRM_LEN - len);
    }
}

// ============================================================================
// Section 5: Byte-Order Conversion Helpers for Outbound Messages
// ============================================================================
// When building outbound messages, the client must byte-swap all uint fields
// from host order to network order before sending.  These free functions
// perform the conversion in-place (modifying the struct directly).
//
// Call these on a fully-populated struct just before the send() call.
// ============================================================================

/// Byte-swap all multi-byte fields in EnterOrder to network order for sending.
/// Call on a host-order-populated EnterOrder before calling send().
inline void htonEnterOrder(EnterOrder& m) noexcept
{
    m.shares        = wire::hton32(m.shares);
    m.price         = wire::hton32(m.price);
    m.time_in_force = wire::hton32(m.time_in_force);
    m.min_qty       = wire::hton32(m.min_qty);
}

/// Byte-swap all multi-byte fields in ReplaceOrder to network order for sending.
inline void htonReplaceOrder(ReplaceOrder& m) noexcept
{
    m.shares        = wire::hton32(m.shares);
    m.price         = wire::hton32(m.price);
    m.time_in_force = wire::hton32(m.time_in_force);
    m.min_qty       = wire::hton32(m.min_qty);
}

/// Byte-swap all multi-byte fields in CancelOrder to network order for sending.
inline void htonCancelOrder(CancelOrder& m) noexcept
{
    m.shares = wire::hton32(m.shares);
}

// ============================================================================
// Section 6: Byte-Order Conversion Helpers for Inbound Messages
// ============================================================================
// When receiving inbound messages, the client must byte-swap all uint fields
// from network order to host order before reading them.  These free functions
// perform the conversion in-place.
//
// Call these on a freshly-received (memcpy'd) struct before accessing fields.
// ============================================================================

/// Convert a received OrderAccepted from network to host byte order.
inline void ntohOrderAccepted(OrderAccepted& m) noexcept
{
    m.timestamp     = wire::ntoh64(m.timestamp);
    m.shares        = wire::ntoh32(m.shares);
    m.price         = wire::ntoh32(m.price);
    m.time_in_force = wire::ntoh32(m.time_in_force);
    m.order_ref     = wire::ntoh64(m.order_ref);
    m.min_qty       = wire::ntoh32(m.min_qty);
}

/// Convert a received OrderRejected from network to host byte order.
inline void ntohOrderRejected(OrderRejected& m) noexcept
{
    m.timestamp = wire::ntoh64(m.timestamp);
}

/// Convert a received OrderExecuted from network to host byte order.
inline void ntohOrderExecuted(OrderExecuted& m) noexcept
{
    m.timestamp       = wire::ntoh64(m.timestamp);
    m.executed_shares = wire::ntoh32(m.executed_shares);
    m.execution_price = wire::ntoh32(m.execution_price);
    m.match_number    = wire::ntoh64(m.match_number);
}

/// Convert a received OrderCanceled from network to host byte order.
inline void ntohOrderCanceled(OrderCanceled& m) noexcept
{
    m.timestamp          = wire::ntoh64(m.timestamp);
    m.decremented_shares = wire::ntoh32(m.decremented_shares);
}

/// Convert a received OrderReplaced from network to host byte order.
inline void ntohOrderReplaced(OrderReplaced& m) noexcept
{
    m.timestamp     = wire::ntoh64(m.timestamp);
    m.shares        = wire::ntoh32(m.shares);
    m.price         = wire::ntoh32(m.price);
    m.time_in_force = wire::ntoh32(m.time_in_force);
    m.order_ref     = wire::ntoh64(m.order_ref);
    m.min_qty       = wire::ntoh32(m.min_qty);
}

/// Convert a received CancelPending from network to host byte order.
inline void ntohCancelPending(CancelPending& m) noexcept
{
    m.timestamp = wire::ntoh64(m.timestamp);
}

/// Convert a received CancelReject from network to host byte order.
inline void ntohCancelReject(CancelReject& m) noexcept
{
    m.timestamp = wire::ntoh64(m.timestamp);
}

/// Convert a received PriorityUpdate from network to host byte order.
inline void ntohPriorityUpdate(PriorityUpdate& m) noexcept
{
    m.timestamp = wire::ntoh64(m.timestamp);
    m.price     = wire::ntoh32(m.price);
    m.order_ref = wire::ntoh64(m.order_ref);
}

/// Convert a received BrokenTrade from network to host byte order.
inline void ntohBrokenTrade(BrokenTrade& m) noexcept
{
    m.timestamp    = wire::ntoh64(m.timestamp);
    m.match_number = wire::ntoh64(m.match_number);
}

/// Convert a received AIQCanceled from network to host byte order.
inline void ntohAIQCanceled(AIQCanceled& m) noexcept
{
    m.timestamp          = wire::ntoh64(m.timestamp);
    m.decremented_shares = wire::ntoh32(m.decremented_shares);
    m.original_shares    = wire::ntoh32(m.original_shares);
    m.price              = wire::ntoh32(m.price);
    m.order_ref          = wire::ntoh64(m.order_ref);
}

/// Convert a received SystemEvent from network to host byte order.
inline void ntohSystemEvent(SystemEvent& m) noexcept
{
    m.timestamp = wire::ntoh32(m.timestamp);
}

} // namespace ouch

#pragma pack(pop)

// AGENT: done
