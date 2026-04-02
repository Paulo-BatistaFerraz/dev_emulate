#pragma once
#include <cstdint>

// NASDAQ TotalView-ITCH 5.0 — raw wire format structs.
// All fields are big-endian on the wire. Use wire_utils.hpp to swap.
// Structs are packed — no padding inserted by the compiler.
// Never pass these by value into business logic. Normalize first via Normalizer.

#pragma pack(push, 1)

namespace itch {

// System Event (S)
struct SystemEvent {
    char     msg_type = 'S';
    uint16_t stock_locate;
    uint16_t tracking_number;
    uint64_t timestamp;       // nanoseconds since midnight
    char     event_code;      // O=start, C=end, A=halt, R=resume, B=breadth, E=end
};

// Add Order (A) — no MPID
struct AddOrder {
    char     msg_type = 'A';
    uint16_t stock_locate;
    uint16_t tracking_number;
    uint64_t timestamp;
    uint64_t order_ref;
    char     side;            // B=buy, S=sell
    uint32_t shares;
    char     stock[8];        // space-padded, not null-terminated
    uint32_t price;           // fixed-point: divide by 10000 for dollars
};

// Add Order with MPID (F)
struct AddOrderMPID {
    char     msg_type = 'F';
    uint16_t stock_locate;
    uint16_t tracking_number;
    uint64_t timestamp;
    uint64_t order_ref;
    char     side;
    uint32_t shares;
    char     stock[8];
    uint32_t price;
    char     attribution[4]; // market participant ID
};

// Order Executed (E)
struct OrderExecuted {
    char     msg_type = 'E';
    uint16_t stock_locate;
    uint16_t tracking_number;
    uint64_t timestamp;
    uint64_t order_ref;
    uint32_t executed_shares;
    uint64_t match_number;
};

// Order Executed with Price (C)
struct OrderExecutedPrice {
    char     msg_type = 'C';
    uint16_t stock_locate;
    uint16_t tracking_number;
    uint64_t timestamp;
    uint64_t order_ref;
    uint32_t executed_shares;
    uint64_t match_number;
    char     printable;       // Y=printable trade
    uint32_t execution_price;
};

// Order Cancel (X)
struct OrderCancel {
    char     msg_type = 'X';
    uint16_t stock_locate;
    uint16_t tracking_number;
    uint64_t timestamp;
    uint64_t order_ref;
    uint32_t cancelled_shares;
};

// Order Delete (D)
struct OrderDelete {
    char     msg_type = 'D';
    uint16_t stock_locate;
    uint16_t tracking_number;
    uint64_t timestamp;
    uint64_t order_ref;
};

// Order Replace (U)
struct OrderReplace {
    char     msg_type = 'U';
    uint16_t stock_locate;
    uint16_t tracking_number;
    uint64_t timestamp;
    uint64_t original_order_ref;
    uint64_t new_order_ref;
    uint32_t shares;
    uint32_t price;
};

// Trade (P) — non-cross
struct Trade {
    char     msg_type = 'P';
    uint16_t stock_locate;
    uint16_t tracking_number;
    uint64_t timestamp;
    uint64_t order_ref;
    char     side;
    uint32_t shares;
    char     stock[8];
    uint32_t price;
    uint64_t match_number;
};

// Cross Trade (Q)
struct CrossTrade {
    char     msg_type = 'Q';
    uint16_t stock_locate;
    uint16_t tracking_number;
    uint64_t timestamp;
    uint64_t shares;
    char     stock[8];
    uint32_t cross_price;
    uint64_t match_number;
    char     cross_type;
};

// ITCH price conversion: wire value → double
inline double toPrice(uint32_t wire) noexcept {
    return static_cast<double>(wire) / 10000.0;
}

} // namespace itch

#pragma pack(pop)
