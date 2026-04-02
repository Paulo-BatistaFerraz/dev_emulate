#pragma once
#include "../interfaces/i_execution_algo.hpp"
#include "../interfaces/i_session.hpp"
// SniperAlgo: takes liquidity aggressively when spread is favorable
class SniperAlgo final : public IExecutionAlgo {
public:
    SniperAlgo(ISession& session, uint32_t target_qty)
        : session_(session), target_qty_(target_qty) {}
    void onBook  (const MDMessage& msg) override;
    void onFill  (const FillEvent& f)   override;
    void onSignal(double alpha)         override;
    void onSessionDown()                override;
private:
    ISession& session_;
    uint32_t  target_qty_;
    uint32_t  filled_qty_ = 0;
};
// PegAlgo: posts at best bid/ask, reprices on book updates
class PegAlgo final : public IExecutionAlgo {
public:
    PegAlgo(ISession& session, uint32_t target_qty)
        : session_(session), target_qty_(target_qty) {}
    void onBook  (const MDMessage& msg) override;
    void onFill  (const FillEvent& f)   override;
    void onSignal(double alpha)         override;
    void onSessionDown()                override;
private:
    ISession& session_;
    uint32_t  target_qty_;
    uint32_t  filled_qty_ = 0;
    double    pegged_price_ = 0.0;
};
