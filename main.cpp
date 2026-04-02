#include "market_data/dispatcher.hpp"
#include "market_data/md_message.hpp"
#include "risk/risk_pipeline.hpp"
#include "risk/checks/position_check.hpp"
#include "risk/checks/kill_switch_check.hpp"
#include "strategy/event_loop.hpp"
#include "strategy/algos/twap_algo.hpp"
#include "infra/logging/binary_logger.hpp"

// Wiring file. This is the ONLY place concrete types are named.
// Everything below main sees only interfaces.
//
// Adding a new venue:  change the ISession* line. Nothing else.
// Adding a new algo:   change the IExecutionAlgo* line. Nothing else.
// Adding a risk check: add one line to risk_pipeline. Nothing else.
//
// If you find yourself adding concrete types outside this file — stop.

int main() {
    // --- Risk pipeline (Chain of Responsibility) ---
    RiskContext    risk_ctx{ .net_position = 0, .notional_exposure = 0,
                             .order_rate_per_sec = 0, .kill_switch_armed = false };
    PositionCheck  pos_check(1'000'000.0);
    KillSwitchCheck ks_check;
    RiskPipeline   risk;
    risk.addCheck(&pos_check);
    risk.addCheck(&ks_check);   // always last

    // --- Session (Proxy) ---
    // TODO: replace with NasdaqOuchSession, NyseFIXSession, etc.
    // ISession* session = new NasdaqOuchSession(config);

    // --- Execution algo (Strategy) ---
    // TODO: read algo type from config, use AlgoFactory
    // IExecutionAlgo* algo = AlgoFactory::create(config.algo_type, *session);

    // --- Market data dispatcher (Observer hub) ---
    Dispatcher dispatcher;
    // dispatcher.subscribe(&position_tracker);
    // dispatcher.subscribe(&pnl_calculator);
    // dispatcher.subscribe(&event_loop);

    // --- Event loop ---
    // EventLoop loop(*algo, *session, risk, risk_ctx);
    // dispatcher.subscribe(&loop);

    // --- Run ---
    // feed_handler.run(dispatcher);   // blocks, processes ticks

    return 0;
}
