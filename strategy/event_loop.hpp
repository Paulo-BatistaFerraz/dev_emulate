#pragma once
#include "../interfaces/i_market_data_listener.hpp"
#include "../interfaces/i_execution_algo.hpp"
#include "../interfaces/i_session.hpp"
#include "../interfaces/i_risk_check.hpp"
#include "../risk/risk_pipeline.hpp"

// The EventLoop.
// Holds interfaces ONLY. Zero concrete includes.
// Changing venue:  swap ISession*  at startup — loop unchanged.
// Changing algo:   swap IExecutionAlgo* at startup — loop unchanged.
// Adding risk:     register new IRiskCheck — loop unchanged.
//
// This file is the proof that the architecture works.
// If you find yourself adding a concrete #include here — stop.
// You've broken a pattern boundary.

class EventLoop : public IMarketDataListener {
public:
    EventLoop(IExecutionAlgo& algo,
              ISession&       session,
              RiskPipeline&   risk,
              RiskContext&    risk_ctx)
        : algo_(algo)
        , session_(session)
        , risk_(risk)
        , risk_ctx_(risk_ctx) {}

    // Called by Dispatcher on every normalized tick (hot path)
    void onBook(const MDMessage& msg) noexcept override {
        algo_.onBook(msg);
    }

    void onTrade(const TradeMessage&) noexcept override {}

    // Called by alpha model when signal fires (off hot path)
    void onSignal(double alpha) {
        algo_.onSignal(alpha);
    }

    // Called by OMS on fill
    void onFill(const FillEvent& fill) {
        algo_.onFill(fill);
    }

private:
    // INTERN: DEV-007 — EventLoop calls algo_.onBook() synchronously on the feed thread.
    // Wire in SpscQueue<MDMessage, 4096> from infra/threading/spsc_queue.hpp:
    //   onBook()   (feed thread):     queue_.push(msg)
    //   process()  (strategy thread): while(queue_.pop(msg)) algo_.onBook(msg)
    // Launch a std::thread in main.cpp that calls loop.process() in a spin loop.

    IExecutionAlgo& algo_;
    ISession&       session_;
    RiskPipeline&   risk_;
    RiskContext&    risk_ctx_;
};
