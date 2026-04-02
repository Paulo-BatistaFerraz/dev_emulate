#pragma once
#include "../market_data/md_message.hpp"

// Observer contract.
// Anyone who wants market data ticks implements this.
// The Dispatcher holds a list of these — it does NOT know who they are.
//
// Implementors: PositionTracker, PnlCalculator, EventLoop, RiskPipeline
//
// Rule: onBook/onTrade must be noexcept — they run on the hot path.
//       Any exception here would terminate the feed. Log and absorb.

struct IMarketDataListener {
    virtual void onBook(const MDMessage& msg) noexcept = 0;
    virtual void onTrade(const TradeMessage& msg) noexcept = 0;
    virtual ~IMarketDataListener() = default;
};
