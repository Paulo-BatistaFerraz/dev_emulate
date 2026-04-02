#pragma once
#include <cstdint>

// NASDAQ OUCH 4.2 — order entry protocol wire structs.
// Client → exchange (outbound) and exchange → client (inbound).
// All fields big-endian. Pack structs — no padding.

#pragma pack(push, 1)

namespace ouch {

// ── Outbound (client → exchange) ──────────────────────────────────────────

// Enter Order (O)
struct EnterOrder {
    char     msg_type = 'O';
    char     order_token[14];   // client-assigned, unique per session
    char     side;              // B=buy, S=sell, T=short, E=short exempt
    uint32_t shares;
    char     symbol[8];         // space-padded
    uint32_t price;             // fixed-point /10000
    uint32_t time_in_force;     // 0=IOC, 99999=market hours, 99998=day
    char     firm[4];
    char     display;           // Y=displayed, N=non-displayed, M=mid-point
    char     capacity;          // A=agency, P=principal, R=riskless
    char     intermarket_sweep; // Y=ISO, N=not ISO
    uint32_t min_qty;
    char     cross_type;        // N=no cross, O=open, C=close
    char     customer_type;     // R=retail, blank=not retail
};

// Replace Order (U)
struct ReplaceOrder {
    char     msg_type = 'U';
    char     existing_token[14];
    char     replacement_token[14];
    uint32_t shares;
    uint32_t price;
    uint32_t time_in_force;
    char     display;
    char     intermarket_sweep;
    uint32_t min_qty;
};

// Cancel Order (X)
struct CancelOrder {
    char     msg_type = 'X';
    char     order_token[14];
    uint32_t shares;            // shares to cancel (0 = cancel all)
};

// ── Inbound (exchange → client) ───────────────────────────────────────────

// System Event (S)
struct SystemEvent {
    char     msg_type = 'S';
    uint32_t timestamp;
    char     event_code;        // S=start, E=end
};

// Order Accepted (A)
struct OrderAccepted {
    char     msg_type = 'A';
    uint64_t timestamp;
    char     order_token[14];
    char     side;
    uint32_t shares;
    char     symbol[8];
    uint32_t price;
    uint32_t time_in_force;
    char     firm[4];
    char     display;
    uint64_t order_ref;         // exchange-assigned reference
    char     capacity;
    char     intermarket_sweep;
    uint32_t min_qty;
    char     cross_type;
    char     order_state;       // L=live, D=dead
    char     bbо_weight_indicator;
};

// Order Rejected (J)
struct OrderRejected {
    char     msg_type = 'J';
    uint64_t timestamp;
    char     order_token[14];
    char     reason;            // T=not enough shares, Z=no shares, D=would remove
};

// Order Executed (E)
struct OrderExecuted {
    char     msg_type = 'E';
    uint64_t timestamp;
    char     order_token[14];
    uint32_t executed_shares;
    uint32_t execution_price;
    char     liquidity_flag;    // A=added, R=removed, X=ISO, etc.
    uint64_t match_number;
};

// Order Canceled (C)
struct OrderCanceled {
    char     msg_type = 'C';
    uint64_t timestamp;
    char     order_token[14];
    uint32_t decremented_shares;
    char     reason;            // U=user, D=supervisory, E=exchange closed
};

} // namespace ouch

#pragma pack(pop)
