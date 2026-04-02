#pragma once
#include <unordered_map>
#include "../interfaces/i_market_data_listener.hpp"
#include "../interfaces/i_order.hpp"

// Real-time net position per symbol.
// Subscribes to the Dispatcher as an IMarketDataListener for price updates.
// Updated by OMS on fills — not by market data directly.

class PositionTracker : public IMarketDataListener {
public:
    // Called by OMS on fill event
    void onFill(Symbol sym, int32_t signed_qty, double fill_price) noexcept;

    double netPosition(Symbol sym) const noexcept {
        auto it = positions_.find(sym);
        return it != positions_.end() ? it->second.net_qty : 0.0;
    }

    double notionalExposure(Symbol sym) const noexcept;

    // IMarketDataListener — used to update mark prices for unrealized P&L
    void onBook (const MDMessage&   msg) noexcept override;
    void onTrade(const TradeMessage& msg) noexcept override;

private:
    struct Position {
        double net_qty    = 0;
        double avg_cost   = 0;
        double mark_price = 0;
    };

    std::unordered_map<Symbol, Position> positions_;
};
