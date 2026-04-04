// market_data/conflator.hpp
//
// Conflator: per-symbol token bucket rate limiter for market data updates.
//
// Problem it solves:
//   During fast markets (earnings, macro events, halts/resumes), a single
//   symbol can flood the system with thousands of updates per second. A
//   strategy consuming those updates cannot realistically act on every one.
//   The Conflator allows a configurable maximum update rate per symbol,
//   dropping messages that exceed the rate.
//
//   This is distinct from the Dispatcher's conflation (which merges pending
//   updates of the SAME type) — this Conflator is a pure rate gate based on
//   a token bucket algorithm.
//
// Token bucket algorithm:
//   Each symbol gets its own token bucket. The bucket holds tokens that
//   represent "permission to send one update." Tokens accumulate at
//   max_rate_hz tokens per second, up to a maximum of max_rate_hz (the burst
//   capacity equals one second of tokens — no more). Each message that passes
//   consumes one token.
//
//   If a symbol's bucket is empty, the update is dropped. The caller can
//   choose to either discard the message or coalesce it with the next
//   passing message (for the latter, see the Dispatcher's pending_ field).
//
// Example:
//   Conflator c(100);  // 100 updates/sec max per symbol
//   for each update:
//     if (c.shouldPass(symbol)) dispatch(update);
//     else drop_or_coalesce(update);
//
// Thread safety:
//   shouldPass() is protected by a std::mutex (mu_). Multiple threads can
//   safely call shouldPass() concurrently. The lock granularity is per-Conflator
//   instance, not per-symbol, which means concurrent updates to DIFFERENT symbols
//   on the same Conflator instance will serialize on the lock.
//
//   For maximum throughput in a multi-symbol environment, consider one
//   Conflator per symbol (no sharing) or use a fine-grained per-bucket lock.
//
// Rate=0 behavior:
//   max_rate_hz = 0 means no rate limit — all messages pass. The token bucket
//   is not consulted. Use this for debugging or when the feed is too slow to
//   need conflation.

#pragma once
#include <cstdint>
#include <unordered_map>
#include <chrono>
#include <mutex>

class Conflator {
public:
    // Constructor.
    // max_rate_hz: maximum number of updates per second per symbol.
    //   - 0 means no rate limiting (pass-through mode).
    //   - Typical values: 100 for slow strategies, 10000 for fast ones.
    explicit Conflator(uint32_t max_rate_hz);

    // shouldPass: check if an update for this symbol should be delivered.
    // Uses chrono::steady_clock to get the current time.
    // Returns true if the symbol's token bucket has a token available.
    // Returns false if the rate limit has been exceeded (token bucket empty).
    [[nodiscard]] bool shouldPass(uint32_t symbol) noexcept;

    // shouldPass: same as above but with an explicit timestamp.
    // Prefer this overload in hot-path code where you're already reading
    // the clock (saves one clock read per message).
    // now_ns: current time in nanoseconds (monotonic clock).
    [[nodiscard]] bool shouldPass(uint32_t symbol, uint64_t now_ns) noexcept;

    // reset: clear all token buckets.
    // Useful at session boundaries or in tests.
    void reset() noexcept;

private:
    // Per-symbol token bucket state.
    struct Bucket {
        double   tokens;          // Current token count (fractional allowed)
        uint64_t last_refill_ns;  // Nanosecond timestamp of last refill
    };

    uint32_t max_rate_hz_;                          // Max updates/sec per symbol
    std::unordered_map<uint32_t, Bucket> buckets_;  // Per-symbol buckets
    std::mutex mu_;                                  // Protects buckets_
};

// AGENT: done
