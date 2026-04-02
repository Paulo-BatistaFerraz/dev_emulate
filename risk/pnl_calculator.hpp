#pragma once
#include "../interfaces/i_market_data_listener.hpp"
class PnlCalculator : public IMarketDataListener {
public:
    void onFill(uint32_t symbol, double qty, double price, bool is_buy) noexcept;
    double realizedPnl()   const noexcept { return realized_pnl_; }
    double unrealizedPnl() const noexcept { return unrealized_pnl_; }
    double totalPnl()      const noexcept { return realized_pnl_ + unrealized_pnl_; }
    void onBook (const MDMessage&    msg) noexcept override;
    void onTrade(const TradeMessage& msg) noexcept override;
private:
    double realized_pnl_   = 0.0;
    double unrealized_pnl_ = 0.0;
};
