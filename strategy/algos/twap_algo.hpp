#pragma once
#include "../../interfaces/i_execution_algo.hpp"
#include "../../interfaces/i_session.hpp"

// Strategy: TwapAlgo
// Slices a parent order into equal time-weighted child orders.
// EventLoop holds IExecutionAlgo* — it never knows this is TWAP.

class TwapAlgo final : public IExecutionAlgo {
public:
    TwapAlgo(ISession& session, uint32_t total_qty, uint32_t slices)
        : session_(session)
        , total_qty_(total_qty)
        , slice_qty_(total_qty / slices)
        , slices_remaining_(slices) {}

    void onBook(const MDMessage& msg) override {
        // Update best bid/ask for child order pricing
        if (msg.type == MDMessage::Type::Add) {
            if (msg.side == MDSide::Ask) best_ask_ = msg.price;
            else                         best_bid_ = msg.price;
        }
    }

    void onFill(const FillEvent& fill) override {
        filled_qty_ += fill.filled_qty;
    }

    void onSignal(double /*alpha*/) override {
        // Signal fires on the slice timer — send next child if slices remain
        if (slices_remaining_ == 0) return;
        // TODO: construct child order via OrderFactory, run through RiskPipeline
        --slices_remaining_;
    }

    void onSessionDown() override {
        // Halt slicing — session will reconnect via SessionManager
    }

private:
    ISession& session_;
    uint32_t  total_qty_;
    uint32_t  slice_qty_;
    uint32_t  slices_remaining_;
    uint32_t  filled_qty_ = 0;
    double    best_bid_   = 0.0;
    double    best_ask_   = 0.0;
};
