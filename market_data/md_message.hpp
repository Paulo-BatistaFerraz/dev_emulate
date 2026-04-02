#pragma once
#include <cstdint>

// Normalized internal representation — venue-agnostic.
// Normalizer translates ITCH/PITCH/Pillar → MDMessage.
// Everything downstream sees only this. Never a venue-specific struct.

enum class MDSide : uint8_t { Bid, Ask };

struct MDMessage {
    uint32_t symbol;
    uint64_t timestamp_ns;

    enum class Type : uint8_t {
        Add, Cancel, Modify, Trade, Status
    } type;

    MDSide   side;
    double   price;
    uint32_t qty;
    uint64_t order_id;
};

struct TradeMessage {
    uint32_t symbol;
    uint64_t timestamp_ns;
    double   price;
    uint32_t qty;
    MDSide   aggressor_side;
};
