#pragma once
#include <vector>
#include "../interfaces/i_market_data_listener.hpp"

// The Observer hub.
// Feed handler publishes here. Dispatcher fans out to all subscribers.
// The feed handler has zero knowledge of who's downstream.
//
// Thread safety: subscribe() is called at startup only (single-threaded).
//               dispatch() is called on the feed thread (hot path, no locks).
//
// Usage:
//   dispatcher.subscribe(&position_tracker);
//   dispatcher.subscribe(&pnl_calculator);
//   dispatcher.subscribe(&event_loop);
//   // ... from the feed thread:
//   dispatcher.dispatch(msg);

class Dispatcher {
public:
    void subscribe(IMarketDataListener* listener) {
        listeners_.push_back(listener);
    }

    void dispatch(const MDMessage& msg) noexcept {
        for (auto* l : listeners_) l->onBook(msg);
    }

    void dispatchTrade(const TradeMessage& msg) noexcept {
        for (auto* l : listeners_) l->onTrade(msg);
    }

    std::size_t listenerCount() const noexcept {
        return listeners_.size();
    }

private:
    // Raw pointers: lifetime managed externally.
    // Listeners must outlive the Dispatcher.
    std::vector<IMarketDataListener*> listeners_;
};
