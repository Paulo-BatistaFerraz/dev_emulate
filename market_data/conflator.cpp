// market_data/conflator.cpp
//
// Conflator implementation: per-symbol token bucket rate limiter.
//
// Token bucket algorithm summary:
//   - Each symbol has a bucket with `tokens` (initially = max_rate_hz_).
//   - On each message:
//       1. Compute elapsed time since last refill.
//       2. Refill: tokens = min(max_rate_hz_, tokens + elapsed * max_rate_hz_)
//       3. If tokens >= 1.0: consume one token, return true (pass).
//          If tokens <  1.0: return false (drop/conflate).
//
// The burst capacity equals max_rate_hz_ tokens (one full second of credits).
// This means:
//   - After a period of silence, a symbol can immediately send up to
//     max_rate_hz_ messages before throttling kicks in.
//   - In steady state at exactly max_rate_hz_ msgs/sec, all messages pass.
//   - At 2x max_rate_hz_, roughly half the messages pass.
//
// Why token bucket vs. sliding window:
//   - Token bucket is simpler to implement and provides natural burst handling.
//   - Sliding window is more precise about "X messages in last N ms" but
//     requires storing a history of timestamps.
//   - For market data conflation, token bucket is industry standard.
//     The exchange itself uses similar mechanisms on their multicast channels.
//
// Why NOT leaky bucket:
//   - Leaky bucket smooths output to a constant rate, which is useful for
//     traffic shaping toward a downstream limited consumer.
//   - Token bucket allows bursting, which is what we want — when a symbol
//     is quiet and then gets news, we want the first N updates to pass through
//     immediately, not be delayed by a smooth leak rate.

#include "conflator.hpp"
#include <algorithm>  // std::min
#include <chrono>     // std::chrono::steady_clock
#include <cstdint>
#include <mutex>


// ---------------------------------------------------------------------------
// Constructor
// ---------------------------------------------------------------------------

Conflator::Conflator(uint32_t max_rate_hz)
    : max_rate_hz_(max_rate_hz)
{
    // buckets_ starts empty — buckets are created lazily on first shouldPass()
    // call for each symbol. This avoids pre-allocating state for symbols that
    // are never actually seen on this feed.
    buckets_.reserve(1024);  // Typical symbol universe; avoids rehashing
}


// ---------------------------------------------------------------------------
// Conflator::shouldPass(symbol) — clock-reading overload
// ---------------------------------------------------------------------------
// This is the convenience overload that reads the clock internally.
// In hot-path code where the clock has already been read (e.g., for
// timestamping purposes), prefer the two-argument overload to avoid
// the extra clock read.
bool Conflator::shouldPass(uint32_t symbol) noexcept {
    // Read the monotonic clock in nanoseconds.
    // std::chrono::steady_clock is guaranteed monotonic (never goes backward),
    // which is essential for the token refill calculation. Using system_clock
    // would be wrong — NTP adjustments could make it go backward and cause
    // the refill to underflow.
    const auto now = std::chrono::steady_clock::now();
    const uint64_t now_ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            now.time_since_epoch()
        ).count()
    );

    return shouldPass(symbol, now_ns);
}


// ---------------------------------------------------------------------------
// Conflator::shouldPass(symbol, now_ns) — explicit timestamp overload
// ---------------------------------------------------------------------------
// Core implementation of the token bucket algorithm.
//
// Thread safety:
//   Acquires mu_ for the entire operation. This ensures that concurrent calls
//   for the same symbol do not race on the bucket state.
//   The lock is released automatically when the std::lock_guard goes out of scope.
//
// Performance note:
//   The mutex here is a std::mutex (OS-level). For very high frequency calls
//   (>1M calls/sec to shouldPass across all threads), consider:
//     a) Per-symbol spinlocks (faster if contention is low, wasteful if high)
//     b) Per-symbol std::atomic<double> tokens with CAS loop (lock-free)
//     c) Thread-local Conflator instances (no sharing = no lock needed)
//   For our use case (single feed thread per symbol set), std::mutex is fine.
bool Conflator::shouldPass(uint32_t symbol, uint64_t now_ns) noexcept {
    // Acquire exclusive access to the buckets map.
    std::lock_guard<std::mutex> lock(mu_);

    // ------------------------------------------------------------------
    // Pass-through mode: max_rate_hz_ == 0 means no rate limiting.
    // Return true immediately without touching the bucket state.
    // ------------------------------------------------------------------
    if (max_rate_hz_ == 0) {
        return true;
    }

    // ------------------------------------------------------------------
    // Get or create the token bucket for this symbol.
    // Lazy initialization: buckets are created with full tokens on first use.
    // A new symbol starting at max_rate_hz_ tokens means its first burst of
    // max_rate_hz_ messages passes through immediately — correct behavior.
    // ------------------------------------------------------------------
    auto [it, inserted] = buckets_.try_emplace(
        symbol,
        Bucket{
            static_cast<double>(max_rate_hz_),  // Initial tokens: full bucket
            now_ns                               // last_refill = now (avoid huge first refill)
        }
    );
    Bucket& bucket = it->second;

    // ------------------------------------------------------------------
    // If this is a brand-new bucket, it already has full tokens.
    // Skip the refill step and go directly to the consume step.
    // ------------------------------------------------------------------
    if (!inserted) {
        // Existing bucket: compute how many tokens to add since last refill.

        // elapsed_sec: time since last refill in fractional seconds.
        // Guard against clock going backward (should not happen with steady_clock,
        // but defensive programming is required for noexcept code).
        const double elapsed_ns = (now_ns >= bucket.last_refill_ns)
                                      ? static_cast<double>(now_ns - bucket.last_refill_ns)
                                      : 0.0;
        const double elapsed_sec = elapsed_ns * 1e-9;  // ns → seconds

        // Refill: add tokens proportional to elapsed time.
        // Clamp at max_rate_hz_ (the bucket cannot hold more than one second
        // of tokens — this prevents infinite burst after long silence).
        const double new_tokens = bucket.tokens + elapsed_sec * static_cast<double>(max_rate_hz_);
        bucket.tokens = std::min(static_cast<double>(max_rate_hz_), new_tokens);

        // Update the last refill timestamp.
        bucket.last_refill_ns = now_ns;
    }

    // ------------------------------------------------------------------
    // Consume one token if available.
    // A token represents permission to pass one message through.
    // We require at least 1.0 tokens (integer token boundary) to pass.
    // ------------------------------------------------------------------
    if (bucket.tokens >= 1.0) {
        bucket.tokens -= 1.0;
        return true;   // Message passes
    }

    // Token bucket empty: this message is throttled.
    return false;
}


// ---------------------------------------------------------------------------
// Conflator::reset
// ---------------------------------------------------------------------------
// Clear all token buckets. New buckets will be created on next shouldPass call.
//
// Use cases:
//   - End of trading session / start of new session
//   - Symbol universe change (halts, IPOs, delistings)
//   - Testing: reset state between test cases
//   - Emergency: clear conflation state during gap recovery
void Conflator::reset() noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    buckets_.clear();
    // Reserve capacity again to avoid repeated rehashing after reset.
    buckets_.reserve(1024);
}


// ---------------------------------------------------------------------------
// Implementation notes
// ---------------------------------------------------------------------------
//
// Bucket initialization debate:
//   We initialize new buckets with tokens = max_rate_hz_ (full bucket).
//   Alternative: tokens = 1.0 (one message immediately, then accumulate).
//   The full-bucket approach is better for trading systems: when a new symbol
//   appears (IPO, cross-listing, first tick of the day), we don't want to
//   throttle its initial burst. It's been "quiet" — it gets full credit.
//   The 1-token approach is better for preventing initial bursts from unknown
//   sources. For market data, full-bucket is preferred.
//
// Token granularity:
//   We use double for tokens. This allows fractional tokens, which is necessary
//   for sub-second refills to accumulate correctly. For example, at 100 Hz:
//   If refill happens every 1ms, each refill adds 0.1 tokens. After 10ms,
//   1.0 tokens are accumulated and one message passes. With integer tokens,
//   you'd need to accumulate for the full 10ms before getting a token, causing
//   1-10ms of delay beyond the intended rate. Float gives smooth refill.
//
// Clock overhead:
//   std::chrono::steady_clock::now() is ~20-50 ns on modern x86 (one RDTSC
//   plus some bookkeeping). In the single-argument shouldPass(), this is the
//   dominant cost. In hot-path code, read the clock once and pass it to all
//   shouldPass() calls for that batch.
//
// Unordered_map rehash:
//   We reserve 1024 buckets on construction and after reset(). For a typical
//   equity feed covering 3,000-8,000 symbols, this will rehash once or twice.
//   For NASDAQ TotalView (all symbols), reserve 10,000. Rehashing under lock
//   will cause a latency spike — pre-size appropriately.
//
// Alternative: lock-free per-symbol atomics
//   If mu_ becomes a bottleneck (profiler shows >1% CPU in lock contention),
//   replace std::mutex with a per-bucket std::atomic approach:
//     struct Bucket {
//         std::atomic<uint64_t> tokens_fixed;   // fixed-point, 16 fractional bits
//         std::atomic<uint64_t> last_refill_ns;
//     };
//   CAS loop on tokens_fixed for compare-and-subtract. Eliminates the mutex
//   entirely at the cost of more complex code and a slightly larger Bucket struct.
//
// Rate accuracy:
//   The token bucket provides approximate rate limiting. Under CPU load, the
//   refill timestamps may be delayed, which could allow slightly more than
//   max_rate_hz_ messages per second. This is acceptable — we're trading
//   precision for latency (no sleep/delay in the hot path).

// AGENT: done
