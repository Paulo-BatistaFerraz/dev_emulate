#pragma once
// =============================================================================
// telemetry/metrics.hpp
// =============================================================================
//
// OVERVIEW
// --------
// Metrics is a process-global registry of named telemetry data:
//   • Counters  — monotonically increasing uint64_t (orders sent, msgs parsed)
//   • Gauges    — point-in-time double values (queue depth, spread, book imbalance)
//   • Latencies — per-name rolling buffers of nanosecond samples (for percentiles)
//
// Access is through a Meyer's singleton (Metrics::instance()) so that all
// subsystems can write to and read from the same registry without dependency
// injection.  This is the canonical approach for process-wide observability
// in a trading system.
//
// =============================================================================
// THREAD SAFETY MODEL
// ====================
//
// This class uses a HYBRID synchronisation strategy intentionally:
//
//   Counters → std::atomic<uint64_t>
//     Rationale: Counters are incremented on the HOT PATH (every received
//     market data message, every sent order).  The hot path MUST NOT take a
//     mutex.  atomic<uint64_t>::fetch_add with memory_order_relaxed is a
//     single CPU instruction (LOCK XADD on x86) and costs ~5–20 cycles
//     (uncontended).  Under heavy contention (multiple threads incrementing
//     the same counter simultaneously), LOCK XADD degrades gracefully via the
//     cache coherence protocol's MESI invalidation.  For independent per-thread
//     counters (e.g., msgs_received on the feed thread), there is ZERO
//     contention and the cost is effectively 1 cycle.
//
//   Gauges → std::mutex + std::unordered_map<string, double>
//     Rationale: Gauges are updated at lower frequency (every 100ms–1s,
//     typically from a monitoring thread).  They do NOT appear in the critical
//     path of market data processing.  A mutex is simpler, avoids the
//     awkward "atomic double" problem (C++ does not have a lock-free atomic
//     double on all platforms), and makes the code obviously correct.
//
//   Latencies → std::mutex + std::unordered_map<string, vector<uint64_t>>
//     Rationale: Like gauges, latency recording from a reporting thread (not
//     the hot path).  Keeps at most 1000 samples per name to bound memory.
//     For hot-path latency, use LatencyProbe<> (latency_probe.hpp) per-thread
//     and flush to Metrics::latency() at reporting time.
//
// =============================================================================
// COUNTER NAMING CONVENTIONS
// ===========================
//
// Counter names use dot-separated hierarchical notation, similar to StatsD
// and Prometheus metric naming.  This enables prefix-based grouping in
// dashboards and alerting systems.
//
//   Category prefix examples:
//     "feed.msgs_received"       — raw messages from exchange feed
//     "feed.msgs_parsed"         — successfully parsed (subset of received)
//     "feed.msgs_dropped"        — ring buffer overflow, parser error, etc.
//     "feed.gaps_detected"       — sequence number gap in MoldUDP stream
//     "book.updates"             — book state changes processed
//     "book.crossed"             — bid >= ask detected (data quality alert)
//     "oms.orders_sent"          — orders transmitted to exchange
//     "oms.orders_filled"        — execution reports with fills received
//     "oms.orders_rejected"      — exchange rejected orders (risk, credit, etc.)
//     "oms.orders_cancelled"     — cancellation confirmations received
//     "risk.checks_passed"       — pre-trade risk checks that passed
//     "risk.checks_failed"       — pre-trade risk checks that failed (blocked)
//     "risk.kill_switch_trips"   — kill switch activated (critical alert)
//     "session.connects"         — successful TCP/UDP session establishments
//     "session.disconnects"      — session drops (planned or unexpected)
//     "session.reconnects"       — automatic reconnection attempts
//
// =============================================================================
// GAUGE NAMING CONVENTIONS
// =========================
//
//   "book.best_bid_SPY"          — current best bid price for SPY (as double)
//   "book.best_ask_SPY"          — current best ask price for SPY
//   "book.spread_SPY_bps"        — bid-ask spread in basis points
//   "queue.pending_orders"       — number of orders pending acknowledgment
//   "risk.position_ES"           — current net position in ES futures
//   "risk.pnl_usd"               — running mark-to-market P&L in USD
//   "infra.cpu_usage_pct"        — CPU usage of the feed handler process
//   "infra.mem_rss_mb"           — resident set size in MB
//   "session.heartbeat_age_ms"   — time since last heartbeat from exchange
//
// =============================================================================
// INTEGRATION EXAMPLE — FEED HANDLER
// ====================================
//
//   // In the receive loop (hot path — only increment atomics, never lock):
//   void on_message(const uint8_t* buf, size_t len) {
//       Metrics::instance().increment("feed.msgs_received");
//       auto msg = parse_itch(buf, len);
//       if (!msg) {
//           Metrics::instance().increment("feed.msgs_dropped");
//           return;
//       }
//       Metrics::instance().increment("feed.msgs_parsed");
//       book_.apply(msg);
//       Metrics::instance().increment("book.updates");
//   }
//
//   // In the reporter thread (runs every 5s, can lock):
//   void flush_to_metrics() {
//       auto& m = Metrics::instance();
//       m.gauge("queue.pending_orders", static_cast<double>(oms_.pendingCount()));
//       m.gauge("risk.pnl_usd", risk_.markToMarket());
//       // Flush per-thread latency probes
//       m.latency("book_update_ns", telem.book_update_probe.p99());
//       m.gauge("book_update_p99_ns",
//               static_cast<double>(telem.book_update_probe.p99()));
//   }
//
// =============================================================================
// SNAPSHOT FORMAT
// ================
//
// snapshot() returns a multi-line string suitable for logging, HTTP endpoints,
// or UDP telemetry frames.  Format:
//
//   [COUNTERS]
//   feed.msgs_received: 1234567
//   feed.msgs_parsed: 1234321
//   oms.orders_sent: 4892
//   ...
//   [GAUGES]
//   book.spread_SPY_bps: 1.00
//   risk.pnl_usd: 12453.75
//   ...
//   [LATENCIES]
//   book_update_ns: p50=210 p99=1200 p999=8500 (50 samples)
//   ...
//
// =============================================================================
// WHY NOT PROMETHEUS CLIENT LIBRARY?
// =====================================
//
// A full Prometheus client library (e.g., prometheus-cpp) is excellent for
// production systems that export to Grafana dashboards.  We roll our own here
// because:
//   1. Zero external dependencies in this codebase.
//   2. The trading system needs telemetry to be extremely low-latency and
//      predictable — third-party libraries may have unexpected allocations.
//   3. For integration with Prometheus, the snapshot() output can be trivially
//      adapted to the Prometheus text exposition format (name{label="v"} value).
//
// To integrate with Prometheus in a real deployment:
//   - Expose an HTTP endpoint (e.g., :9090/metrics) on the management thread.
//   - On each request, call Metrics::instance().snapshot() and format as:
//       feed_msgs_received{host="server01"} 1234567
//       oms_orders_sent{host="server01"} 4892
//
// =============================================================================

#include <string>
#include <unordered_map>
#include <vector>
#include <mutex>
#include <atomic>
#include <cstdint>
#include <cstddef>

// =============================================================================
// class Metrics
// =============================================================================
// Process-global metric registry: named counters, gauges, and latency buckets.
// Thread-safe: counters use atomics (lock-free), gauges and latencies use mutex.
//
// Lifetime: Singleton created on first access, destroyed at process exit.
// Do NOT use Metrics after main() returns (static destruction order hazard).
//
class Metrics {
public:
    // -------------------------------------------------------------------------
    // instance()
    // -------------------------------------------------------------------------
    // Meyer's singleton.  Thread-safe in C++11 and later (static local init
    // is guaranteed to be executed at most once, even under concurrent access).
    //
    // The singleton is heap-allocated to avoid destruction order issues with
    // other statics.  It intentionally leaks at process exit (which is safe
    // and avoids destructor-ordering problems with other global objects that
    // might call Metrics::instance() during their teardown).
    //
    static Metrics& instance() noexcept;

    // -------------------------------------------------------------------------
    // increment(name, delta)
    // -------------------------------------------------------------------------
    // Increment a named counter by delta (default 1).
    //
    // Thread safety: Lock-free.  Uses memory_order_relaxed atomic add.
    //
    // Performance: O(1) amortised.  First call for a new name requires a
    // heap allocation (the atomic<uint64_t> object) and map insertion under
    // a mutex.  Subsequent calls are lock-free.
    //
    // IMPORTANT: The "first call" slow path is safe because new counter names
    // are typically registered once at startup (or early in the process
    // lifetime), not dynamically during market hours.  If you add a counter
    // name during the hot path that was not seen before, you will take a mutex.
    // To avoid this, call increment("name", 0) at startup to pre-register.
    //
    // Example: Metrics::instance().increment("feed.msgs_received");
    //          Metrics::instance().increment("oms.orders_sent", 3);
    //
    void increment(const std::string& name, uint64_t delta = 1) noexcept;

    // -------------------------------------------------------------------------
    // gauge(name, value)
    // -------------------------------------------------------------------------
    // Set a named gauge to an arbitrary double value.
    //
    // Thread safety: Takes the internal mutex.  Not suitable for hot-path use.
    //
    // Gauges represent instantaneous point-in-time measurements:
    //   • Queue depth (fluctuates, is not monotonic)
    //   • Current bid/ask prices
    //   • Current P&L mark-to-market
    //   • System resource utilisation
    //
    // The gauge holds the LAST written value.  If multiple threads write to
    // the same gauge concurrently, the final value is the last write to
    // acquire the mutex (not necessarily the highest or most recent by wall time).
    //
    // Example: Metrics::instance().gauge("risk.pnl_usd", 12453.75);
    //
    void gauge(const std::string& name, double value) noexcept;

    // -------------------------------------------------------------------------
    // latency(name, ns)
    // -------------------------------------------------------------------------
    // Record a nanosecond latency sample under the given name.
    //
    // Thread safety: Takes the internal mutex.
    //
    // Keeps at most kMaxLatencySamples (1000) samples per name, dropping the
    // oldest when full.  This bounds memory usage while preserving recent
    // samples for percentile computation in snapshot().
    //
    // Hot-path integration:
    //   DO NOT call this from the hot path.  Instead, use LatencyProbe per
    //   thread, then call latency() from the reporter:
    //
    //   // Reporter thread:
    //   Metrics::instance().latency("book_update_ns",
    //                               telem.book_update_probe.p99());
    //   Metrics::instance().latency("book_update_ns",
    //                               telem.book_update_probe.p50());
    //
    void latency(const std::string& name, uint64_t ns) noexcept;

    // -------------------------------------------------------------------------
    // reset()
    // -------------------------------------------------------------------------
    // Reset all counters to zero and clear all gauges and latency samples.
    //
    // Thread safety: Takes the internal mutex.  Also resets all atomic
    // counters by re-constructing them (under the mutex, so no concurrent
    // increment can happen simultaneously with reset on the slow path;
    // on the fast path, a concurrent increment may race with reset — the
    // increment is lost, which is acceptable for a reset operation).
    //
    // Typical use: Called at the start of each trading day or test run to
    // clear accumulated state.  Do NOT call during active trading — the brief
    // window where counters are zeroed but gauges still reflect old state
    // could produce misleading metrics.
    //
    void reset() noexcept;

    // -------------------------------------------------------------------------
    // counter(name) — read a counter value
    // -------------------------------------------------------------------------
    // Returns the current value of the named counter, or 0 if not registered.
    //
    // Thread safety: Takes the internal mutex to safely access the map.
    // Use sparingly — for reporting only, not in the hot path.
    //
    [[nodiscard]] uint64_t counter(const std::string& name) const noexcept;

    // -------------------------------------------------------------------------
    // gaugeValue(name) — read a gauge value
    // -------------------------------------------------------------------------
    // Returns the current value of the named gauge, or 0.0 if not registered.
    //
    // Thread safety: Takes the internal mutex.
    //
    [[nodiscard]] double gaugeValue(const std::string& name) const noexcept;

    // -------------------------------------------------------------------------
    // counterNames() / gaugeNames() — enumerate registered metrics
    // -------------------------------------------------------------------------
    // Returns a sorted list of all registered counter/gauge names.
    //
    // Useful for discovery when building dynamic dashboards.
    // Thread safety: Takes the internal mutex.
    //
    [[nodiscard]] std::vector<std::string> counterNames()  const;
    [[nodiscard]] std::vector<std::string> gaugeNames()    const;

    // -------------------------------------------------------------------------
    // snapshot()
    // -------------------------------------------------------------------------
    // Returns a complete text snapshot of all metrics.
    //
    // Output format (human-readable, NOT Prometheus-compatible by default):
    //   [COUNTERS]
    //   feed.msgs_received: 1234567
    //   ...
    //   [GAUGES]
    //   risk.pnl_usd: 12453.75
    //   ...
    //   [LATENCIES]
    //   book_update_ns: p50=210 p99=1200 p999=8500 (50 samples)
    //   ...
    //
    // Thread safety: Takes the internal mutex for the full duration.
    // Allocates heap memory.  Do NOT call from the hot path.
    //
    [[nodiscard]] std::string snapshot() const;

    // Prevent copy and move — this is a singleton.
    Metrics(const Metrics&)            = delete;
    Metrics& operator=(const Metrics&) = delete;
    Metrics(Metrics&&)                 = delete;
    Metrics& operator=(Metrics&&)      = delete;

private:
    // Private constructor — use instance() instead.
    Metrics() = default;

    // Maximum latency samples retained per name.
    // 1000 is enough for p99 accuracy (p99 needs ≥100 samples; 1000 gives
    // p999 accuracy with ±1-sample error).  Increase if you need p9999.
    static constexpr std::size_t kMaxLatencySamples = 1000;

    // Internal mutex protecting gauges_, latencies_, and the counters_ map.
    // Note: the atomic values INSIDE counters_ do not need the mutex for
    // their increment operation — only map insertion/lookup does.
    mutable std::mutex mu_;

    // Named counters — values are heap-allocated atomics.
    // Heap allocation is used because:
    //   1. std::atomic is not movable/copyable, so it cannot live in a
    //      std::unordered_map's value_type directly (the map may need to
    //      rehash and move elements).
    //   2. By storing a pointer, the atomic's address is stable across
    //      rehashing, so hot-path code holding a pointer to the atomic
    //      remains valid after map growth.
    //
    // Ownership: The Metrics instance owns all atomic<uint64_t>* values.
    // They are deleted in reset() and in the destructor (not shown, since
    // the singleton is intentionally leaked).
    //
    // Alternative design: Use a flat array of (hash, name, atomic) sorted
    // by hash for O(1) lookup without heap allocation per counter.  This
    // optimisation is left for a future version if the map proves to be
    // a bottleneck.
    std::unordered_map<std::string, std::atomic<uint64_t>*> counters_;

    // Named gauges — the latest written value.
    // Protected entirely by mu_.
    std::unordered_map<std::string, double> gauges_;

    // Named latency samples — rolling buffer of up to kMaxLatencySamples.
    // Protected entirely by mu_.
    // Vector front = oldest, back = newest.
    // When size == kMaxLatencySamples, the front is popped before pushing back.
    std::unordered_map<std::string, std::vector<uint64_t>> latencies_;
};

// AGENT: done
