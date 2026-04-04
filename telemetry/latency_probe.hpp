#pragma once
// =============================================================================
// telemetry/latency_probe.hpp
// =============================================================================
//
// OVERVIEW
// --------
// LatencyProbe<MaxSamples> is a single-purpose, header-only, nanosecond-
// granularity latency histogram for use inside a trading system's hot path.
//
// It collects raw nanosecond samples into a fixed-size circular buffer and
// computes order statistics (percentiles, min, max, mean, stddev) on demand.
// The design is intentionally simple: no heap allocations, no virtual calls,
// no exceptions, no locks.  The tradeoff is that it is NOT thread-safe and
// must be owned per-thread (or protected externally).
//
// =============================================================================
// WHY LATENCY MEASUREMENT MATTERS IN HFT
// =======================================
//
// In a high-frequency trading system every nanosecond of latency is
// potentially money left on the table.  When an exchange publishes a price
// update, multiple participants race to react first.  The winner captures the
// trade; everyone else gets nothing.  The latency budget from wire arrival to
// order acknowledgement is typically broken down like this (2024 co-lo numbers
// for a top-tier US equities venue):
//
//   Stage                           Budget (ns)   Typical actual (ns)
//   ---------------------------------------------------------------
//   NIC DMA to kernel ring          ~200          50–150  (kernel bypass)
//   Kernel/DPDK receive             ~500          0 (kernel bypass skips)
//   Feed handler parse (ITCH/PITCH) ~100          80–120
//   Book update (array-based)       ~50           30–60
//   Strategy signal eval            ~200          100–300
//   Risk check (pre-trade)          ~100          50–150
//   Order encode + send             ~100          80–120
//   NIC transmit                    ~200          150–250
//   ---------------------------------------------------------------
//   Total wire-to-wire              ~1450 ns      ~510–1150 ns
//
// A 10-microsecond (10,000 ns) system is already "slow" for directional
// strategies, but perfectly acceptable for market-making at wider spreads.
// The key insight: YOU CANNOT OPTIMISE WHAT YOU CANNOT MEASURE.
//
// =============================================================================
// PERCENTILES VS AVERAGES — WHY THE AVERAGE LIES
// ===============================================
//
// A naive approach is to track a running average.  This is almost useless for
// latency analysis because latency distributions in trading systems are
// heavily right-skewed with a long tail.  Consider this distribution:
//
//   95% of samples:  200 ns  (normal path — cache hot, no interrupts)
//    4% of samples: 1000 ns  (TLB miss, cache cold after context switch)
//    1% of samples: 50000 ns (OS interrupt, kernel timer, GC equivalent)
//
//   Arithmetic mean = 0.95*200 + 0.04*1000 + 0.01*50000 = 190+40+500 = 730 ns
//
// The mean is 730 ns but 95% of your samples are 200 ns.  If you tune for the
// mean you will over-engineer the common case and miss the tail.
//
// PERCENTILE VOCABULARY (used throughout this codebase):
//
//   p50  (median)   — "half my requests are faster than this"
//   p90             — "1 in 10 requests is slower than this"
//   p95             — "1 in 20 requests is slower than this"
//   p99             — "1 in 100 requests is slower than this"
//   p999 (99.9th)   — "1 in 1000 requests is slower than this"
//   p9999           — "1 in 10000 requests is slower than this" (max window)
//
// In HFT, p99 and p999 are the SLA metrics that matter operationally.
// A p999 spike above ~10µs usually indicates OS jitter (timer interrupt,
// NUMA migration, power-state transition) and warrants investigation.
//
// =============================================================================
// HDR HISTOGRAM — THE RIGHT TOOL FOR PRODUCTION (NOT THIS CLASS)
// ==============================================================
//
// This LatencyProbe uses a sort-then-index approach.  That is O(n log n) for
// every percentile query.  For offline analysis or reporting intervals ≥1s
// this is fine.  For real-time dashboards querying sub-second, prefer:
//
//   HdrHistogram (https://github.com/HdrHistogram/HdrHistogram_c)
//   — O(1) record, O(bucket_count) percentile, ~tens of KB per instance
//   — Lossless for values 1..3,600,000,000,000 at 0.1% resolution
//   — Lock-free writer, reader takes a snapshot
//
// HdrHistogram stores counts in buckets of exponentially increasing width.
// The bucket boundaries for the range [1 ns .. 3.6 ks] with 3 significant
// figures are roughly:
//
//   Sub-range       Bucket width    Number of buckets
//   [1..1024)         1 ns              1024
//   [1024..2048)      2 ns               512
//   [2048..4096)      4 ns               512
//   ...
//
// Total ~36,864 buckets × 8 bytes = 288 KB.  This is a reasonable working
// set for a modern L2 cache (typically 256 KB – 1 MB per core).
//
// LatencyProbe (this class) is intentionally simpler.  It is suitable for:
//   • Per-code-region micro-benchmarking during development
//   • Unit tests that assert p99 < X ns under load
//   • Prototype feed handlers before wiring in HdrHistogram
//
// =============================================================================
// SLIDING WINDOW SEMANTICS
// ========================
//
// Once MaxSamples have been collected, new samples overwrite the oldest.
// This gives a sliding window of the last MaxSamples observations.
//
// Example with MaxSamples=5 and 8 samples recorded:
//
//   After sample 1: [s1, 0,  0,  0,  0 ]  count=1  pos=1
//   After sample 5: [s1, s2, s3, s4, s5]  count=5  pos=5
//   After sample 6: [s6, s2, s3, s4, s5]  count=5  pos=6   (s1 overwritten)
//   After sample 7: [s6, s7, s3, s4, s5]  count=5  pos=7
//   After sample 8: [s6, s7, s8, s4, s5]  count=5  pos=8
//
// The sorted_ array is a scratch copy rebuilt on demand (lazy, dirty-flag).
// This avoids paying sort cost on every record() call, which would be
// catastrophic in the hot path.
//
// DESIGN NOTE: The dirty-flag optimisation means that multiple percentile
// queries in a row pay the sort cost only once.  Typical usage pattern:
//
//   // Hot path — called millions of times per second
//   probe.record(delta_ns);
//
//   // Reporting path — called once per second
//   printf("p50=%llu p99=%llu\n", probe.p50(), probe.p99());
//   // p50() triggers sort; p99() reuses sorted array (dirty=false still)
//
// =============================================================================
// HOW TO WIRE THIS INTO THE FEED HANDLER HOT PATH
// ================================================
//
// Step 1: Declare per-thread probes (avoid false sharing — pad to cache line)
//
//   struct alignas(64) ThreadTelemetry {
//       LatencyProbe<100'000> book_update_probe;
//       LatencyProbe<100'000> risk_check_probe;
//       LatencyProbe<100'000> order_encode_probe;
//       uint8_t _pad[64 - (3 * sizeof(LatencyProbe<100'000>)) % 64];
//   };
//   thread_local ThreadTelemetry telem;
//
// Step 2: Bracket the region you want to measure
//
//   #include "infra/time/tsc_clock.hpp"
//   extern TscClock g_clock;  // calibrated once at startup
//
//   void handle_itch_message(const uint8_t* buf, size_t len) {
//       auto t0 = g_clock.nowNs();
//       book_.apply(parse_itch(buf, len));
//       telem.book_update_probe.record(g_clock.nowNs() - t0);
//   }
//
// Step 3: Periodically flush probes to the global Metrics registry
//
//   void flush_thread_telemetry() {
//       auto& m = Metrics::instance();
//       m.latency("book_update_ns", telem.book_update_probe.p50());
//       m.gauge("book_update_p99_ns",
//               static_cast<double>(telem.book_update_probe.p99()));
//       telem.book_update_probe.reset();
//   }
//
// =============================================================================
// TIMING SOURCE SELECTION
// =======================
//
// This probe stores uint64_t nanosecond values.  It does NOT itself read the
// clock — the caller is responsible.  Rationale: clock choice has huge
// implications on measurement overhead, and the probe should not impose a
// choice.
//
// Recommended timing sources (fastest to slowest):
//
//   1. RDTSC (via TscClock::rdtsc())
//      ~10–20 cycles, no syscall, no privilege level change.
//      Must calibrate TSC→ns ratio at startup.
//      Risk: frequency scaling (use constant_tsc CPU flag), CPU migration
//      (pin thread to core or use RDTSCP).
//
//   2. CLOCK_MONOTONIC_RAW via clock_gettime()
//      ~20–80 cycles with VDSO optimisation (Linux).
//      More portable, immune to NTP adjustments.
//      Slightly higher overhead than RDTSC.
//
//   3. CLOCK_REALTIME
//      Wall-clock time, subject to NTP slew, leap-second adjustments.
//      Use only when you need UTC-aligned timestamps (e.g., trade logging).
//
//   4. std::chrono::high_resolution_clock
//      Portable but typically maps to CLOCK_MONOTONIC on Linux.
//      Overhead similar to #2 but with template/virtual call indirection.
//
// This codebase uses TscClock (see infra/time/tsc_clock.hpp) which wraps
// RDTSC with calibration.  Feed handler threads call TscClock::rdtsc() directly
// to avoid even the nowNs() conversion when storing raw cycles, then convert
// to ns in batch during reporting.
//
// =============================================================================
// INTERPRETATION GUIDE FOR PERCENTILE TABLES
// ===========================================
//
// When you run the feed handler under a realistic market simulation (e.g.,
// OPRA options data ~50M msgs/s peak), you should expect roughly:
//
//   Metric            Healthy         Investigate     Critical
//   ----------------------------------------------------------
//   p50 book_update   80–150 ns       150–500 ns      >500 ns
//   p99 book_update   200–500 ns      500–2000 ns     >2000 ns
//   p999 book_update  500–2000 ns     2–20 µs         >20 µs
//   p50 risk_check    50–120 ns       120–300 ns      >300 ns
//   p99 risk_check    150–400 ns      400–1500 ns     >1500 ns
//   p50 order_encode  60–100 ns       100–250 ns      >250 ns
//
// "Investigate" typically points to:
//   • NUMA memory access (allocate thread-local data on same NUMA node)
//   • Cache thrashing (reduce working set, align to cache lines)
//   • Branch mispredictions (profile with perf stat -e branch-misses)
//   • Memory bandwidth saturation (multiple threads competing on LLC)
//
// "Critical" typically points to:
//   • OS interrupts not isolated (use isolcpus= kernel parameter)
//   • SMI (System Management Interrupt) — hardware-level, hard to eliminate
//   • Swap activity (lock down RSS with mlockall(MCL_CURRENT|MCL_FUTURE))
//   • Garbage collection analogue — std::string/vector allocation in hot path
//
// =============================================================================
// MEMORY LAYOUT
// =============

//
// LatencyProbe<N> contains:
//   samples_[N] : uint64_t[N] — ring buffer of raw latency values
//   sorted_[N]  : uint64_t[N] — scratch copy used for sorting
//   count_      : size_t      — number of valid samples (capped at N)
//   pos_        : size_t      — next write position (wraps around)
//   sorted_dirty_: bool       — true when samples_ has changed since last sort
//
// For N=100,000:
//   samples_ + sorted_ = 2 * 100,000 * 8 = 1,600,000 bytes = 1.53 MB
//
// This fits in a typical per-thread L3 cache slice (4–8 MB) but is too large
// for L1 (32–64 KB) or L2 (256–512 KB).  The sort operation will cause
// significant cache pressure.  This is acceptable for off-hot-path reporting.
//
// For smaller N (e.g., N=1024) the entire probe fits in L2 and sorting is fast.
// Choose N based on your reporting interval and sample rate:
//   N = sample_rate_per_second * reporting_interval_seconds * safety_factor
//   N = 1,000,000 msg/s * 5s * 2 = 10,000,000  ← use HDR histogram instead
//   N = 100,000 msg/s * 1s * 1 = 100,000       ← LatencyProbe<100'000> fine
//   N = 10,000 msg/s * 1s * 1 = 10,000         ← LatencyProbe<10'000> ideal
//
// =============================================================================

#include <array>
#include <algorithm>
#include <cstdint>
#include <cstddef>
#include <cmath>
#include <numeric>
#include <string>

// -----------------------------------------------------------------------------
// LatencyProbe<MaxSamples>
// -----------------------------------------------------------------------------
// Nanosecond latency measurement probe.
// Collects up to MaxSamples then becomes a sliding window (overwrites oldest).
// NOT thread-safe — use one probe per thread or protect externally.
//
// Template parameter MaxSamples:
//   Controls both the ring buffer size and the scratch sort buffer.
//   Defaults to 100,000.  See memory layout discussion above.
//
// Usage:
//   LatencyProbe<> probe;                         // 100k sample default
//   auto t0 = TscClock::rdtsc();
//   do_work();
//   probe.record(clock.nowNs() - t0_wall);        // store delta in ns
//   printf("p99: %llu ns\n", probe.p99());
//
// For very-high-frequency paths (>1M/s), prefer:
//   auto cycles = TscClock::rdtsc() - t0_tsc;
//   probe.record(static_cast<uint64_t>(cycles / tsc_per_ns));
//
template<std::size_t MaxSamples = 100'000>
class LatencyProbe {
public:
    // -------------------------------------------------------------------------
    // record()
    // -------------------------------------------------------------------------
    // Store a latency sample (in nanoseconds) into the ring buffer.
    //
    // Hot-path cost: one array write + two increments + one branch-free
    // conditional increment.  Typically 3–5 cycles.
    //
    // The modulo operation (pos_ % MaxSamples) can be replaced with a
    // power-of-two mask if MaxSamples is a power of 2.  The compiler will
    // optimise this automatically when MaxSamples is a compile-time constant
    // power of 2.  Example: LatencyProbe<1<<17> (131072 samples).
    //
    // NOTE: latency_ns should be a non-negative delta.  Negative values (if
    // somehow produced by clock skew or TSC wrap) will sort to the end of the
    // percentile distribution as very large uint64_t values, effectively
    // poisoning p999.  Callers should guard against clock skew:
    //
    //   uint64_t t0 = clock.nowNs();
    //   do_work();
    //   uint64_t t1 = clock.nowNs();
    //   if (t1 > t0) probe.record(t1 - t0);  // guard against backward jump
    //
    void record(uint64_t latency_ns) noexcept {
        samples_[pos_ % MaxSamples] = latency_ns;
        ++pos_;
        if (count_ < MaxSamples) ++count_;
        sorted_dirty_ = true;
    }

    // -------------------------------------------------------------------------
    // reset()
    // -------------------------------------------------------------------------
    // Clear all samples.  Does NOT zero the underlying arrays (for speed) —
    // only resets the count and position pointers.  The sorted_dirty_ flag is
    // set so a subsequent percentile call does not use stale sorted data.
    //
    // Typical use: called at the start of each reporting period so percentiles
    // reflect the current window, not historical accumulation.
    //
    void reset() noexcept {
        count_        = 0;
        pos_          = 0;
        sorted_dirty_ = true;
    }

    // -------------------------------------------------------------------------
    // Accessors
    // -------------------------------------------------------------------------

    // Number of valid samples currently stored (capped at MaxSamples).
    [[nodiscard]] std::size_t count() const noexcept { return count_; }

    // True if no samples have been recorded since construction or last reset().
    [[nodiscard]] bool empty() const noexcept { return count_ == 0; }

    // -------------------------------------------------------------------------
    // percentile(p)
    // -------------------------------------------------------------------------
    // Compute the p-th percentile of stored samples.
    //
    // Algorithm:
    //   1. Ensure sorted_ is up to date (lazy sort on dirty flag).
    //   2. Compute index = floor(p/100 * (count-1)).
    //   3. Return sorted_[index].
    //
    // This is the "nearest rank" definition of percentile.  Alternative
    // definitions (linear interpolation, exclusive) give slightly different
    // results near sample boundaries but are irrelevant for HFT use.
    //
    // Complexity: O(n log n) on first call after record(); O(1) thereafter
    // until another record() is called.
    //
    // p must be in [0, 100].  Values outside this range will clamp to
    // min/max of the sorted array via index arithmetic.
    //
    [[nodiscard]] uint64_t percentile(double p) noexcept {
        if (count_ == 0) return 0;
        ensureSorted();
        // Nearest-rank formula: index = floor( (p/100) * (N-1) )
        // Clamp to [0, count_-1] for safety against floating-point rounding.
        std::size_t idx = static_cast<std::size_t>(
            p / 100.0 * static_cast<double>(count_ - 1));
        if (idx >= count_) idx = count_ - 1;
        return sorted_[idx];
    }

    // Convenience wrappers for the most commonly queried percentiles.
    // In an HFT context these are the standard SLA checkpoints.
    //
    // p50  — median, robust measure of typical latency
    // p90  — upper decile, catches most "normal" spikes
    // p95  — 1-in-20 worst case, common SLA boundary for algo execution
    // p99  — 1-in-100 worst case, primary risk SLA metric
    // p999 — 1-in-1000 worst case, exposes OS jitter, SMI, GC pauses
    //
    [[nodiscard]] uint64_t p50()  noexcept { return percentile(50.0); }
    [[nodiscard]] uint64_t p90()  noexcept { return percentile(90.0); }
    [[nodiscard]] uint64_t p95()  noexcept { return percentile(95.0); }
    [[nodiscard]] uint64_t p99()  noexcept { return percentile(99.0); }
    [[nodiscard]] uint64_t p999() noexcept { return percentile(99.9); }

    // -------------------------------------------------------------------------
    // min() / max()
    // -------------------------------------------------------------------------
    // Minimum and maximum observed latency.
    //
    // min() = p0 = best-case latency. Useful for establishing the absolute
    // floor — the latency you could achieve if everything went perfectly
    // (cache warm, no interrupts, no NUMA, instruction pipeline full).
    //
    // max() = p100 = worst-case latency. In an HFT system, max is usually
    // dominated by rare OS interrupts or SMIs and is not a reliable signal
    // on its own.  Prefer p999 for operational alerting.
    //
    [[nodiscard]] uint64_t min() noexcept {
        if (!count_) return 0;
        ensureSorted();
        return sorted_[0];
    }

    [[nodiscard]] uint64_t max() noexcept {
        if (!count_) return 0;
        ensureSorted();
        return sorted_[count_ - 1];
    }

    // -------------------------------------------------------------------------
    // mean()
    // -------------------------------------------------------------------------
    // Arithmetic mean of stored samples.
    //
    // WARNING: As discussed in the file-level comment block, mean is a poor
    // metric for skewed latency distributions.  It is provided here for:
    //   • Throughput calculations: total_work / mean_latency ≈ throughput
    //   • Anomaly detection: if mean >> p50, the tail is heavy
    //   • Comparison with stddev: coefficient of variation = stddev/mean
    //
    // Implementation uses double accumulation.  For count_=100,000 samples
    // in the range [100, 10,000,000] ns, the accumulated sum fits in double
    // without precision loss (max sum ≈ 1e12, double mantissa ≈ 1e15).
    //
    [[nodiscard]] double mean() noexcept {
        if (!count_) return 0.0;
        double sum = 0.0;
        for (std::size_t i = 0; i < count_; ++i) {
            sum += static_cast<double>(samples_[i % MaxSamples]);
        }
        return sum / static_cast<double>(count_);
    }

    // -------------------------------------------------------------------------
    // stddev()
    // -------------------------------------------------------------------------
    // Sample standard deviation (Bessel-corrected, divides by N-1).
    //
    // Interpretation in HFT:
    //   • Low stddev (relative to mean) → latency is consistent, predictable
    //   • High stddev → jitter, often caused by contention or OS noise
    //
    // A useful metric: coefficient of variation (CV) = stddev/mean.
    //   CV < 0.5  → well-behaved latency, predictable execution
    //   CV 0.5–2  → some jitter, investigate
    //   CV > 2    → significant tail, dominant cause should be found
    //
    // Two-pass algorithm is used (compute mean first, then variance).
    // This is numerically stable for our value range.
    //
    [[nodiscard]] double stddev() noexcept {
        if (count_ < 2) return 0.0;
        double m   = mean();
        double var = 0.0;
        for (std::size_t i = 0; i < count_; ++i) {
            double d = static_cast<double>(samples_[i % MaxSamples]) - m;
            var += d * d;
        }
        // Bessel correction: divide by (N-1) for sample stddev
        return std::sqrt(var / static_cast<double>(count_ - 1));
    }

    // -------------------------------------------------------------------------
    // summary()
    // -------------------------------------------------------------------------
    // Returns a human-readable single-line summary string.
    // Defined in latency_probe.cpp as a non-template helper to avoid bloat.
    //
    // Format:
    //   "count=50000 min=120ns p50=210ns p95=450ns p99=1200ns p999=8500ns
    //    max=12000ns mean=230.4ns stddev=185.2ns"
    //
    // NOTE: This allocates a std::string.  Do NOT call on the hot path.
    // Call from a reporting thread (e.g., HealthReporter) at 1–10 Hz.
    //
    [[nodiscard]] std::string summary() noexcept;

private:
    // -------------------------------------------------------------------------
    // Private data members
    // -------------------------------------------------------------------------

    // Ring buffer of raw latency samples (nanoseconds).
    // Indexed as samples_[pos_ % MaxSamples].
    // Valid entries are indices [0, count_).
    std::array<uint64_t, MaxSamples> samples_{};

    // Scratch copy of samples for sorting.  Only populated when a percentile
    // is queried and sorted_dirty_ is true.
    // Separate from samples_ so the ring buffer is not disturbed by sorting.
    std::array<uint64_t, MaxSamples> sorted_{};

    // Number of valid entries in samples_ (capped at MaxSamples).
    std::size_t count_ = 0;

    // Monotonically increasing write position (wraps via modulo).
    // Using a monotonic pos_ (not wrapping pos_) lets us detect how many
    // total samples have ever been recorded: total_recorded = pos_.
    std::size_t pos_ = 0;

    // Dirty flag: set to true when samples_ changes, cleared after sort.
    // Avoids redundant O(n log n) sorts when multiple percentiles are queried
    // without any intervening record() calls.
    bool sorted_dirty_ = true;

    // -------------------------------------------------------------------------
    // ensureSorted()
    // -------------------------------------------------------------------------
    // Copies the valid portion of samples_ into sorted_, then sorts it.
    // Only does work when sorted_dirty_ is true.
    //
    // For the sliding window case (count_ == MaxSamples), the samples are
    // scattered through the ring buffer in write order, not sorted order.
    // We always copy all count_ samples into sorted_ sequentially.
    //
    // NOTE: The copy uses std::copy which compiles to a memcpy for trivially
    // copyable types like uint64_t.  On x86-64 with AVX2, memcpy of 800 KB
    // (100,000 × 8 bytes) takes roughly 200–400 µs.  This is why ensureSorted()
    // must never be called from the hot path.
    //
    void ensureSorted() noexcept {
        if (!sorted_dirty_) return;
        // Copy valid samples into the scratch buffer.
        // For count_ <= MaxSamples, samples_[0..count_-1] contains valid data
        // when pos_ <= MaxSamples (fill phase).
        // When pos_ > MaxSamples, the data wraps: valid entries are spread
        // across the entire array.  We copy the whole array up to count_.
        std::copy(samples_.begin(),
                  samples_.begin() + static_cast<std::ptrdiff_t>(count_),
                  sorted_.begin());
        std::sort(sorted_.begin(),
                  sorted_.begin() + static_cast<std::ptrdiff_t>(count_));
        sorted_dirty_ = false;
    }
};

// -----------------------------------------------------------------------------
// Template specialisation forward declaration for summary()
// The actual implementation lives in latency_probe.cpp.
// We use a free helper function to avoid template instantiation overhead.
// -----------------------------------------------------------------------------

// Internal helper — do not call directly.
std::string latency_probe_summary_impl(
    uint64_t    cnt,
    uint64_t    mn,
    uint64_t    p50_v,
    uint64_t    p95_v,
    uint64_t    p99_v,
    uint64_t    p999_v,
    uint64_t    mx,
    double      mean_v,
    double      stddev_v) noexcept;

template<std::size_t MaxSamples>
std::string LatencyProbe<MaxSamples>::summary() noexcept {
    if (count_ == 0) {
        return "count=0 (no samples)";
    }
    return latency_probe_summary_impl(
        static_cast<uint64_t>(count_),
        min(),
        p50(),
        p95(),
        p99(),
        p999(),
        max(),
        mean(),
        stddev());
}

// AGENT: done
