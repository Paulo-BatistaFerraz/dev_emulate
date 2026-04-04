#pragma once
// =============================================================================
// risk/checks/rate_limit_check.hpp
// =============================================================================
//
// Token-bucket rate limiter for outbound order flow.
//
// STUB — Intern task DEV-005: implement the token bucket algorithm below.
//
// CONTEXT: WHY RATE LIMITS MATTER
// --------------------------------
// Exchanges impose strict message rate limits on their participants.
// Exceeding these limits results in:
//   - Connection throttling (your session is slowed)
//   - Order rejection with a rate-limit error code
//   - Session disconnect in severe cases
//   - Potential exchange fines for repeated violations
//
// Typical limits:
//   - NASDAQ: 10,000 messages/second sustained, burst allowed
//   - NYSE: 5,000 messages/second
//   - CME: varies by product, typically 1,000-10,000/second
//
// A trading system must self-throttle BELOW the exchange limit to avoid
// hitting the exchange's enforcer. This check is that self-throttle.
//
// TOKEN BUCKET ALGORITHM (FOR INTERN — DEV-005)
// -----------------------------------------------
// The token bucket is the standard algorithm for rate limiting with burst
// allowance. Here's how it works:
//
//   Imagine a bucket that holds up to `capacity` tokens.
//   The bucket starts full.
//   Each order sent CONSUMES one token from the bucket.
//   The bucket REFILLS at `rate` tokens per second, continuously.
//   If the bucket is EMPTY when an order arrives: REJECT the order.
//
//   This allows short bursts (up to `capacity` orders at once) while
//   enforcing a long-term rate of `rate` orders/second.
//
// Parameters for this implementation:
//   capacity = max_rate_per_sec_ (same as rate — no separate burst parameter)
//   rate     = max_rate_per_sec_ tokens per second
//
// State machine:
//   tokens_         : current token count (0.0 to max_rate_per_sec_)
//   last_refill_ns_ : timestamp of last refill (nanoseconds, steady_clock)
//
// Update rule (called at the start of each check()):
//   elapsed_ns = now() - last_refill_ns_
//   tokens_    = min(capacity, tokens_ + rate * elapsed_ns / 1e9)
//   last_refill_ns_ = now()
//
// Consume rule:
//   if tokens_ >= 1.0:
//       tokens_ -= 1.0
//       return Pass
//   else:
//       return Reject
//
// IMPLEMENTATION STEPS (DEV-005)
// --------------------------------
// 1. Implement the constructor:
//      RateLimitCheck(uint32_t max_rate_per_sec)
//          : max_rate_per_sec_(max_rate_per_sec)
//          , tokens_(static_cast<double>(max_rate_per_sec))  // start full
//          , last_refill_ns_(now_ns())  // seed the clock
//    Add a private helper: static uint64_t now_ns() noexcept
//      { return std::chrono::steady_clock::now().time_since_epoch().count(); }
//
// 2. Add token bucket state as private members (see TODO below).
//
// 3. Implement check():
//      a. Compute elapsed_ns = now_ns() - last_refill_ns_
//      b. Refill: tokens_ = min(capacity, tokens_ + rate * elapsed / 1e9)
//      c. Update last_refill_ns_ = now_ns()
//      d. if tokens_ >= 1.0: tokens_ -= 1.0; return Pass
//      e. return Reject
//
// 4. Register in risk/pre_trade_checks.cpp:
//      - Uncomment the rate_check_ member in pre_trade_checks.hpp
//      - Add pipeline_.addCheck(&rate_check_) between position and kill switch
//      - See: // DEV-005 comment in pre_trade_checks.cpp
//
// 5. Add unit test: tests/risk/test_risk_pipeline.cpp::RateLimitRejectsAboveLimit
//      - Create check with max_rate_per_sec = 100
//      - Call check() 101 times in rapid succession
//      - The 101st call should return Reject
//      - Wait 1 second, then call again — should return Pass (bucket refilled)
//
// REFERENCE
// ----------
// See risk/checks/position_check.hpp for the IRiskCheck pattern to follow.
// See interfaces/i_risk_check.hpp for the RiskResult enum and RiskContext struct.
//
// =============================================================================

#include "../../interfaces/i_risk_check.hpp"
#include <cstdint>

// Token-bucket rate limiter check.
// Rejects orders when the token bucket is empty.
// Bucket refills at max_rate_per_sec_ tokens/second.
class RateLimitCheck final : public IRiskCheck {
public:
    // Constructor: stores rate and initializes bucket state (DEV-005: implement this)
    explicit RateLimitCheck(uint32_t max_rate_per_sec);

    // Check: refill bucket, consume 1 token if available, else Reject.
    RiskResult  check(const IOrder& order, const RiskContext& ctx) noexcept override;

    const char* name() const noexcept override { return "RateLimitCheck"; }

private:
    // Rate configuration
    uint32_t max_rate_per_sec_;

    // TODO (INTERN DEV-005): add token bucket state here:
    //
    //   double   tokens_;
    //     Current available tokens. Range: [0.0, max_rate_per_sec_].
    //     Starts at max_rate_per_sec_ (full bucket).
    //     Decremented by 1.0 on each passed order.
    //     Incremented by (rate * elapsed_seconds) on each check() call.
    //     Capped at max_rate_per_sec_ (bucket can't overflow).
    //
    //   uint64_t last_refill_ns_;
    //     Timestamp of last refill (nanoseconds, steady_clock epoch).
    //     Initialized to now() in constructor.
    //     Updated to now() after each refill computation in check().
    //
    // Why double for tokens_?
    //   Because refill is computed as a continuous rate over time.
    //   In a 10ms interval at 1000 orders/sec, you'd refill 10 tokens.
    //   Fractional tokens accumulate correctly with double arithmetic.
    //   Integer tokens would be too coarse for sub-millisecond timing.
    //
    // Why steady_clock?
    //   System clock can jump backward (NTP adjustment) — catastrophic for
    //   a rate limiter. steady_clock is monotonically increasing.
};

// AGENT: done
