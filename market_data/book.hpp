#pragma once
#include <array>
#include <cstdint>

// Order book: price level arrays for bid and ask sides.
// Fixed-size arrays — no heap allocation on the hot path.
// Price levels stored sorted: bids descending, asks ascending.

static constexpr std::size_t MAX_LEVELS = 10;

struct PriceLevel {
    double   price  = 0.0;
    uint32_t qty    = 0;
    uint32_t orders = 0;

    bool empty() const noexcept { return qty == 0; }
};

struct Book {
    uint32_t symbol = 0;
    uint64_t last_update_ns = 0;

    std::array<PriceLevel, MAX_LEVELS> bids{};  // [0] = best bid
    std::array<PriceLevel, MAX_LEVELS> asks{};  // [0] = best ask

    double bestBid() const noexcept { return bids[0].price; }
    double bestAsk() const noexcept { return asks[0].price; }
    double midpoint() const noexcept { return (bestBid() + bestAsk()) / 2.0; }
    double spread()   const noexcept { return bestAsk() - bestBid(); }

    bool crossed() const noexcept {
        return bestBid() > 0 && bestAsk() > 0 && bestBid() >= bestAsk();
    }
};
