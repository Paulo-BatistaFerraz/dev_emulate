// =============================================================================
// telemetry/latency_probe.cpp
// =============================================================================
//
// Implementation file for latency_probe_summary_impl() — the helper used by
// LatencyProbe<MaxSamples>::summary() to build a human-readable report string.
//
// By placing this in a .cpp file rather than fully inlining in the header, we:
//   1. Avoid code bloat when LatencyProbe is instantiated with multiple
//      different MaxSamples values across translation units.
//   2. Keep std::snprintf / std::string construction out of hot-path headers.
//   3. Allow the compiler to inline the hot-path methods (record, reset) while
//      keeping reporting code in a separate, optimisation-independent TU.
//
// =============================================================================
// DESIGN RATIONALE: WHY SNPRINTF OVER std::to_string OR std::format
// =================================================================
//
// std::to_string generates separate heap allocations and string concatenations.
// For a summary that assembles 9 fields, that is 9 temporary strings and at
// least 9 potential heap allocs.  In a telemetry reporting path (called at 1 Hz)
// this is acceptable, but snprintf into a stack buffer is cleaner and more
// predictable.
//
// std::format (C++20) is the ideal long-term choice but requires C++20 and
// some implementations (libstdc++ < 12) are still incomplete.  This codebase
// targets C++17, so we use snprintf.
//
// std::ostringstream is the idiomatic C++17 approach but is significantly
// slower than snprintf for numeric formatting and produces harder-to-predict
// allocation patterns.
//
// =============================================================================
// LATENCY REPORTING BEST PRACTICES
// ==================================
//
// RULE 1: Never report metrics from the hot-path thread.
//   The hot-path thread must spend 100% of its time processing market data.
//   Any call to printf, write(), socket send, or even std::string construction
//   may cause a cache miss or system call that adds microseconds to your
//   processing pipeline.
//
//   Instead: have the hot-path thread atomically update counters and write
//   to a lock-free ring buffer.  A separate "reporter" thread (lower priority,
//   not on an isolated CPU) drains the ring buffer and formats reports.
//
// RULE 2: Use separate probes per logical stage.
//   One probe per stage lets you pinpoint which part of the pipeline is
//   misbehaving.  If you have one aggregate "total latency" probe, you cannot
//   distinguish a book update regression from a risk check regression.
//
//   Recommended probe granularity:
//     • feed_parse_ns       — wire byte arrival → parsed struct
//     • book_update_ns      — parsed message → updated book state
//     • signal_eval_ns      — book state → trading signal decision
//     • risk_check_ns       — signal → risk-approved order
//     • order_encode_ns     — order struct → encoded bytes on socket buffer
//     • round_trip_ns       — order send → exchange acknowledgement
//
// RULE 3: Report at 1–10 Hz.
//   More frequent reporting increases overhead and produces noisy dashboards.
//   Less frequent reporting misses short-lived spikes.  5 seconds (HealthReporter
//   default) is a sensible balance.
//
// RULE 4: Reset probes after reporting.
//   If you don't reset, old "good" samples dilute new "bad" samples, masking
//   regressions.  The sliding window semantics of LatencyProbe handle this
//   automatically if MaxSamples matches your reporting window size.
//
// RULE 5: Log raw percentile values, not just averages.
//   Every monitoring system (Prometheus, InfluxDB, Grafana) can display
//   multiple metrics per probe.  Always export at least p50, p99, p999.
//
// =============================================================================
// INTERPRETING SPECIFIC LATENCY PATTERNS
// =======================================
//
// PATTERN: p50 stable, p999 spiky
//   Cause: OS jitter.  The hot path is efficient but occasionally interrupted.
//   Fix: isolcpus= kernel parameter, irqbalance disabled, interrupt affinity
//        locked away from the feed handler CPU.
//
// PATTERN: p50 increasing over time, p999 not changing
//   Cause: Memory pressure / cache thrashing.  Working set is growing.
//   Fix: Check for unbounded containers in hot path, enable huge pages,
//        reduce cross-NUMA memory access.
//
// PATTERN: All percentiles spike simultaneously, then recover
//   Cause: Market data burst (e.g., opening auction, earnings release).
//   The system is CPU-bound during burst.  Either: add capacity, use kernel
//   bypass (DPDK/AF_XDP), or reduce work per message.
//   Fix: Profile message handler, eliminate branches, tighten inner loops.
//
// PATTERN: p99 stable during normal trading, spike at 09:30 and 16:00 EST
//   Cause: Opening/closing auctions generate 5–10× message rate.
//   This is expected.  Alert thresholds should be time-of-day adjusted.
//
// PATTERN: min() increases after a code change
//   Cause: You added overhead to the common path (e.g., a branch, an extra
//   hash lookup, a function call that wasn't inlined).
//   Fix: Check compiler output (-O3 -march=native), verify inlining, use
//        profile-guided optimisation (PGO).
//
// PATTERN: stddev >> mean (CV > 2)
//   Cause: Bimodal distribution — two distinct paths through the code with
//   very different latencies.  Common when a "fast path" skips validation
//   but the "slow path" does extra work.
//   Fix: Profile to identify the two modes, consider making slow path async.
//
// =============================================================================
// LATENCY BUDGET ANALYSIS — WORKED EXAMPLE
// =========================================
//
// Suppose you have measured the following at a co-located Chicago server
// (CME Group Globex venue):
//
//   Stage                 p50    p99     p999
//   -----------------------------------------
//   feed_parse_ns         95     180     850
//   book_update_ns        62     130     490
//   signal_eval_ns        120    250     1200
//   risk_check_ns         45     110     380
//   order_encode_ns       55     130     420
//
//   Sum of p50:  377 ns
//   Sum of p99:  800 ns
//   Sum of p999: 3340 ns (3.3 µs)
//
// The "total wire-to-wire" latency is NOT simply the sum of individual p99s.
// Percentiles are not additive in the general case.  The correct approach is:
//
//   1. Measure end-to-end with a single bracket spanning all stages.
//   2. Use the stage-level probes to apportion blame when p99(total) is high.
//
// In practice, the end-to-end p99 is usually 1.2–2× the sum of individual p99s
// due to correlation (a cache miss that hurts book_update also hurts signal_eval
// since the book data they both use is now not in cache).
//
// If the end-to-end p99 is 4× the sum of stage p99s, you likely have a
// concurrency issue (lock contention, false sharing) adding hidden latency.
//
// =============================================================================
// UNDERSTANDING THE "TICK-TO-TRADE" METRIC
// =========================================
//
// "Tick-to-trade" (T2T) is the industry-standard latency metric for HFT firms.
// It measures the elapsed time from:
//   T0: NIC receives first byte of a market data packet (hardware timestamp)
//   T1: NIC sends first byte of the resulting order packet
//
// T2T = (T1 - T0) expressed in nanoseconds.
//
// This is measured using hardware timestamps from the NIC (not software
// timestamps), which eliminates OS scheduling jitter from the measurement.
// Solarflare (now AMD Xilinx) NICs provide sub-100ns hardware timestamping.
//
// Typical T2T values for co-located systems (2024):
//   Top-tier FPGA HFT firm:        50–150 ns   (FPGA bypasses host CPU)
//   Software HFT on DPDK:          500 ns–2 µs (kernel-bypass, C++, RDTSC)
//   Software HFT on kernel sockets: 5–50 µs    (system call overhead)
//   Typical algo trading system:   50–500 µs   (acceptable for most strategies)
//
// LatencyProbe is designed to measure the software portion of T2T.
// The FPGA pre-processing (if any) is measured separately via the FPGA's
// internal counters, which is outside the scope of this module.
//
// =============================================================================
// HDR HISTOGRAM — WHEN TO UPGRADE FROM LatencyProbe
// ==================================================
//
// Upgrade to HdrHistogram when:
//   1. Your sample rate exceeds 500,000/second (sorting 500k samples every
//      second is 500k * log2(500k) ≈ 4.5 billion comparisons — too slow).
//   2. You need lossless recording across a wide dynamic range (1 ns to 1 hr).
//   3. You need to merge histograms across threads without a mutex (HdrHistogram
//      supports lock-free writer + snapshot reader via phase-counting).
//   4. You need to store histograms to disk for post-mortem analysis
//      (HdrHistogram has a compact binary serialisation format).
//
// HdrHistogram header-only C++ port: https://github.com/hdrhistogram/HdrHistogram_c
//
// Basic HdrHistogram usage for comparison:
//
//   #include "hdr/hdr_histogram.h"
//   hdr_histogram* hist = nullptr;
//   hdr_init(1, 3'600'000'000LL, 3, &hist);  // 1ns to 1hr, 0.1% resolution
//   hdr_record_value(hist, latency_ns);
//   printf("p99: %lld ns\n", hdr_value_at_percentile(hist, 99.0));
//   hdr_close(hist);
//
// For this codebase, LatencyProbe is the right choice because:
//   • The feed handler processes ~100k messages/second peak
//   • Reporting interval is 5 seconds (500k samples per window)
//   • We can afford O(500k log 500k) sort every 5 seconds (takes ~50ms)
//   • We want zero dependencies in the header
//
// =============================================================================

#include "latency_probe.hpp"
#include <cstdio>   // snprintf
#include <cstring>  // strlen

// =============================================================================
// latency_probe_summary_impl
// =============================================================================
//
// Builds a human-readable summary string from pre-computed statistics.
// Called by LatencyProbe<N>::summary() after computing all statistics.
//
// All computation (sort, percentile queries, mean, stddev) is done in the
// templated summary() method before this function is called.  This function
// only handles string formatting.
//
// Parameters (all pre-computed by the caller):
//   cnt     — number of samples in the probe at time of call
//   mn      — minimum observed latency (ns)
//   p50_v   — 50th percentile (ns)
//   p95_v   — 95th percentile (ns)
//   p99_v   — 99th percentile (ns)
//   p999_v  — 99.9th percentile (ns)
//   mx      — maximum observed latency (ns)
//   mean_v  — arithmetic mean (ns, as double)
//   stddev_v — sample standard deviation (ns, as double)
//
// Return value:
//   Formatted string, e.g.:
//   "count=50000 min=120ns p50=210ns p95=450ns p99=1200ns p999=8500ns
//    max=12000ns mean=230.4ns stddev=185.2ns"
//
// Thread safety: This function allocates and returns a std::string on the
// heap.  It is NOT safe to call from the hot path.  Call only from reporting
// threads (HealthReporter background thread or explicit flushes).
//
// Latency unit note: All values are in nanoseconds.  For values >= 1,000,000 ns
// (>= 1 ms), the function appends "µs" context in a note to help human readers
// avoid order-of-magnitude errors when scanning logs.
//
std::string latency_probe_summary_impl(
    uint64_t cnt,
    uint64_t mn,
    uint64_t p50_v,
    uint64_t p95_v,
    uint64_t p99_v,
    uint64_t p999_v,
    uint64_t mx,
    double   mean_v,
    double   stddev_v) noexcept
{
    // Stack-allocated buffer.  The format string is bounded:
    //   "count=" + 20 digits
    //   " min=" + 20 digits + "ns"
    //   " p50=" + 20 digits + "ns"
    //   " p95=" + 20 digits + "ns"
    //   " p99=" + 20 digits + "ns"
    //   " p999=" + 20 digits + "ns"
    //   " max=" + 20 digits + "ns"
    //   " mean=" + 24 chars (%.1f)
    //   "ns stddev=" + 24 chars (%.1f) + "ns"
    // Total upper bound: ~250 characters.  512 is safe.
    char buf[512];

    // ---------------------------------------------------------------------------
    // snprintf format rationale:
    //   %llu  — uint64_t (unsigned long long on MSVC and GCC/Linux x64)
    //   %.1f  — one decimal place for mean/stddev (sub-nanosecond resolution
    //            is not meaningful; one decimal shows fractional ns clearly)
    // ---------------------------------------------------------------------------
    int n = std::snprintf(
        buf, sizeof(buf),
        "count=%llu min=%lluns p50=%lluns p95=%lluns p99=%lluns "
        "p999=%lluns max=%lluns mean=%.1fns stddev=%.1fns",
        static_cast<unsigned long long>(cnt),
        static_cast<unsigned long long>(mn),
        static_cast<unsigned long long>(p50_v),
        static_cast<unsigned long long>(p95_v),
        static_cast<unsigned long long>(p99_v),
        static_cast<unsigned long long>(p999_v),
        static_cast<unsigned long long>(mx),
        mean_v,
        stddev_v);

    // snprintf returns the number of characters that would have been written
    // (excluding null terminator).  If n < 0, encoding error; if n >= sizeof(buf),
    // output was truncated.  Both are programmer errors here (buffer is sized
    // conservatively), but we handle them gracefully.
    if (n < 0 || n >= static_cast<int>(sizeof(buf))) {
        return "(latency_probe_summary: format error)";
    }

    // ---------------------------------------------------------------------------
    // Optional: append a human-readable microsecond annotation if p999 > 1ms.
    // This helps operators reading log files notice when tail latency is
    // unexpectedly high.
    //
    // Example output with annotation:
    //   "count=50000 min=120ns p50=210ns p95=450ns p99=1200ns p999=8500ns
    //    max=12000ns mean=230.4ns stddev=185.2ns  [p999=8.5µs WARN: >1µs]"
    //
    // Thresholds:
    //   p999 >    1,000 ns (1 µs)   — worth noting
    //   p999 >   10,000 ns (10 µs)  — possible OS jitter
    //   p999 >  100,000 ns (100 µs) — significant problem
    //   p999 > 1,000,000 ns (1 ms)  — critical alert
    // ---------------------------------------------------------------------------
    if (p999_v > 1'000'000ULL) {
        // p999 > 1ms — critical
        int extra = std::snprintf(
            buf + n, sizeof(buf) - static_cast<std::size_t>(n),
            "  [p999=%.2fms CRITICAL]",
            static_cast<double>(p999_v) / 1'000'000.0);
        (void)extra;  // truncation here is acceptable
    } else if (p999_v > 100'000ULL) {
        // p999 > 100µs — significant
        int extra = std::snprintf(
            buf + n, sizeof(buf) - static_cast<std::size_t>(n),
            "  [p999=%.1fµs WARN]",
            static_cast<double>(p999_v) / 1'000.0);
        (void)extra;
    } else if (p999_v > 10'000ULL) {
        // p999 > 10µs — OS jitter suspected
        int extra = std::snprintf(
            buf + n, sizeof(buf) - static_cast<std::size_t>(n),
            "  [p999=%.1fµs CHECK_OS_JITTER]",
            static_cast<double>(p999_v) / 1'000.0);
        (void)extra;
    }

    return std::string(buf);
}

// =============================================================================
// ADDITIONAL COMMENTARY: LATENCY PROBE USAGE PATTERNS IN PRODUCTION
// ==================================================================
//
// PATTERN 1: Per-Session Probes
// ------------------------------
// Each exchange session (NASDAQ ITCH, NYSE Pillar, CBOE PITCH) has its own
// feed_parse_ns probe.  When sessions are multiplexed on the same CPU, a spike
// in one session's probe immediately isolates the problem without ambiguity.
//
//   struct SessionTelemetry {
//       LatencyProbe<50'000> feed_parse_ns;
//       LatencyProbe<50'000> book_update_ns;
//       uint64_t msgs_processed = 0;
//   };
//
// PATTERN 2: Two-Level Probes (fast path + slow path)
// ----------------------------------------------------
// Some message handlers have a fast path (cache-hit book update) and a slow
// path (new symbol seen, need to allocate book slot).  Track both separately:
//
//   LatencyProbe<100'000> fast_path_ns;  // 95% of messages
//   LatencyProbe<5'000>   slow_path_ns;  // 5% of messages (new symbols)
//
// This lets you see whether optimising the fast path (already good) or slow
// path (happens less often but is much worse) gives the bigger win.
//
// PATTERN 3: Probe Bucketing by Symbol Tier
// ------------------------------------------
// Symbols can be tiered by liquidity/importance:
//   Tier 1: SPX, ES, NQ, QQQ, SPY, top 50 stocks by ADV
//   Tier 2: Next 500 stocks by ADV
//   Tier 3: Remaining symbols
//
// Using separate probes per tier reveals whether your book implementation is
// O(1) in symbol count (it should be) or whether hot symbols get preferential
// cache residency.
//
// PATTERN 4: Correlation Analysis
// ---------------------------------
// Record timestamps alongside latency values to detect time-of-day patterns:
//
//   struct TimestampedSample {
//       uint64_t wall_ns;     // when the measurement was taken
//       uint64_t latency_ns;  // the measured latency
//   };
//
// Then cross-correlate with market activity metrics (message rate, book depth,
// spread) to determine if latency degrades under load.
//
// =============================================================================
// LATENCY PROBE UNIT TESTS — DESIGN NOTES
// ========================================
//
// Testing percentile correctness:
//
//   TEST(LatencyProbe, Percentiles) {
//       LatencyProbe<1000> probe;
//       for (uint64_t i = 1; i <= 1000; ++i) probe.record(i);  // 1..1000
//       EXPECT_EQ(probe.p50(), 500);   // median of 1..1000
//       EXPECT_EQ(probe.p99(), 990);   // 99th percentile of 1..1000
//       EXPECT_EQ(probe.min(), 1);
//       EXPECT_EQ(probe.max(), 1000);
//   }
//
// Testing sliding window semantics:
//
//   TEST(LatencyProbe, SlidingWindow) {
//       LatencyProbe<5> probe;
//       for (uint64_t i = 1; i <= 5; ++i) probe.record(i);   // 1,2,3,4,5
//       probe.record(100);  // overwrites 1: now contains 2,3,4,5,100
//       probe.record(200);  // overwrites 2: now contains 3,4,5,100,200
//       EXPECT_EQ(probe.count(), 5);
//       EXPECT_EQ(probe.min(), 3);
//       EXPECT_EQ(probe.max(), 200);
//   }
//
// Testing reset():
//
//   TEST(LatencyProbe, Reset) {
//       LatencyProbe<100> probe;
//       probe.record(500);
//       probe.reset();
//       EXPECT_EQ(probe.count(), 0);
//       EXPECT_TRUE(probe.empty());
//       EXPECT_EQ(probe.p99(), 0);     // returns 0 when empty
//   }
//
// Performance test (ensure record() is O(1)):
//
//   TEST(LatencyProbe, HotPathOverhead) {
//       LatencyProbe<100'000> probe;
//       auto t0 = TscClock::rdtsc();
//       for (int i = 0; i < 100'000; ++i) probe.record(static_cast<uint64_t>(i));
//       auto t1 = TscClock::rdtsc();
//       // Each record() should be < 10 cycles
//       EXPECT_LT((t1 - t0) / 100'000, 10ULL);
//   }
//
// =============================================================================
// COMMON MISTAKES AND HOW TO AVOID THEM
// ======================================
//
// MISTAKE 1: Calling summary() or p99() in the hot path.
//   Problem: summary() sorts up to 100,000 elements, taking ~50ms.
//   Fix: Call only from the reporting thread.  Store a raw uint64_t counter
//        on the hot path and let the reporter call probe.p99() periodically.
//
// MISTAKE 2: Sharing one LatencyProbe across multiple threads.
//   Problem: Concurrent write to samples_[] is a data race.
//   Fix: Use thread_local LatencyProbe or protect with a mutex (accepting
//        the overhead cost).
//
// MISTAKE 3: Using wall-clock time (system call) inside the hot path.
//   Problem: clock_gettime() takes 20–200 ns — comparable to what you're
//   trying to measure.  The measurement noise swamps the signal.
//   Fix: Use TscClock::rdtsc() (10–20 cycles ≈ 3–7 ns at 3 GHz).
//
// MISTAKE 4: Not accounting for TSC calibration drift.
//   Problem: On servers with deep C-states or Intel SpeedStep, TSC frequency
//   can vary.  Over long periods, TSC→ns conversion accumulates error.
//   Fix: Re-calibrate TscClock periodically (every 30 minutes), or use
//        CLOCK_MONOTONIC_RAW with vDSO for better long-term accuracy.
//
// MISTAKE 5: Comparing probes across different machines.
//   Problem: A probe showing p99=500ns on Machine A vs p99=800ns on Machine B
//   might reflect hardware differences (cache size, NIC latency), not code
//   quality differences.
//   Fix: Always include hostname and CPU model in reports.  Compare same
//        machine before/after code changes.
//
// MISTAKE 6: Not distinguishing the fill phase from the sliding window phase.
//   Problem: In the first MaxSamples records, the probe is filling.  Percentile
//   statistics are less reliable with fewer samples (n < 1000 gives noisy p999).
//   Fix: Ignore statistics until count() >= min_reliable_samples (e.g., 10,000).
//
//   if (probe.count() >= 10'000) {
//       report_metric("book_update_p99", probe.p99());
//   }
//
// =============================================================================

// AGENT: done
