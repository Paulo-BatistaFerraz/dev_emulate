#pragma once
#include "../market_data/md_message.hpp"

// Strategy contract.
// The EventLoop holds one IExecutionAlgo* and calls into it on every tick.
// Swapping TWAP for Sniper = swap the pointer. EventLoop never changes.
//
// Implementors: TwapAlgo, SniperAlgo, PegAlgo
//
// Rule: onBook runs on the hot path — keep it lean.
//       Heavy computation belongs in onSignal, called off-path.

struct FillEvent {
    uint64_t order_id;
    uint32_t filled_qty;
    double   fill_price;
};

struct IExecutionAlgo {
    virtual void onBook(const MDMessage& msg)   = 0;
    virtual void onFill(const FillEvent& fill)  = 0;
    virtual void onSignal(double alpha)         = 0;
    virtual void onSessionDown()                = 0;

    virtual ~IExecutionAlgo() = default;
};
