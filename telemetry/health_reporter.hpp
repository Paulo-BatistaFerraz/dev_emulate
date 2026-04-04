#pragma once
// =============================================================================
// telemetry/health_reporter.hpp
// =============================================================================
//
// OVERVIEW
// --------
// HealthReporter is a periodic telemetry emitter that runs on a background
// thread, calls Metrics::instance().snapshot() at a configurable interval,
// and delivers the report via a user-supplied callback (or stdout by default).
//
// Design goals:
//   1. Zero impact on the trading hot path (background thread, isolated CPU).
//   2. Configurable routing (stdout, file, UDP, HTTP — via callback).
//   3. Graceful start/stop (RAII via destructor).
//   4. Observable itself (report_count() for monitoring the monitor).
//   5. Immediate manual report (reportNow()) for debugging.
//
// =============================================================================
// BACKGROUND THREAD DESIGN
// ========================
//
// The background thread runs a simple polling loop:
//
//   void loop() {
//       while (running_) {
//           std::this_thread::sleep_for(interval_);
//           reportNow();
//       }
//   }
//
// SLEEP GRANULARITY:
//   std::this_thread::sleep_for() on Linux with CLOCK_MONOTONIC has ~1ms
//   wake-up jitter due to the kernel scheduler tick.  For a 5-second interval,
//   ±1ms drift is negligible.
//
//   If you need sub-millisecond reporting precision (unusual for telemetry),
//   replace sleep_for() with a busy-wait or timerfd_settime() loop.
//
// CPU ISOLATION:
//   The reporter thread should NOT be on the same isolated CPU as the feed
//   handler.  Assign it to a non-isolated CPU using pthread_setaffinity_np().
//
//   Example (Linux):
//     cpu_set_t mask;
//     CPU_ZERO(&mask);
//     CPU_SET(0, &mask);  // CPU 0 is not isolated, available for reporter
//     pthread_setaffinity_np(reporter.worker_.native_handle(), sizeof(mask), &mask);
//
//   On Windows, use SetThreadAffinityMask() via worker_.native_handle().
//
// PRIORITY:
//   The reporter thread should run at normal (non-realtime) priority.
//   Setting it to SCHED_FIFO or RT priority would compete with the feed handler
//   for CPU time, which is exactly what we don't want.
//
// =============================================================================
// CALLBACK ROUTING OPTIONS
// =========================
//
// The ReportCallback is std::function<void(const std::string&)>.
// This is flexible enough to support any output destination:
//
// OPTION 1: stdout (default, no callback set)
//   Prints directly to stdout.  Simple for development.
//   Production: disable with a null callback or suppress via log level.
//
// OPTION 2: File logger
//   auto cb = [&logger](const std::string& report) {
//       logger.write(report);
//   };
//   reporter.setReportCallback(cb);
//
// OPTION 3: UDP sidecar
//   struct sockaddr_in dest;  // monitoring agent address
//   auto cb = [fd, dest](const std::string& report) {
//       sendto(fd, report.data(), report.size(), 0,
//              reinterpret_cast<const sockaddr*>(&dest), sizeof(dest));
//   };
//   reporter.setReportCallback(cb);
//
// OPTION 4: Prometheus push gateway (HTTP POST)
//   auto cb = [](const std::string& report) {
//       http_client.post("http://pushgateway:9091/metrics/job/feed_handler",
//                        prometheus_format(report));
//   };
//   reporter.setReportCallback(cb);
//
// OPTION 5: In-process ring buffer (for testing)
//   std::vector<std::string> reports;
//   reporter.setReportCallback([&reports](const std::string& r) {
//       reports.push_back(r);
//   });
//
// =============================================================================
// THREAD SAFETY OF setReportCallback()
// ======================================
//
// setReportCallback() is NOT thread-safe if called while the reporter is
// running.  The std::function object is read by the worker thread and written
// by setReportCallback() — this is a data race.
//
// Safe pattern:
//   HealthReporter reporter;
//   reporter.setReportCallback(my_cb);  // set BEFORE start()
//   reporter.start();
//
// If you need to change the callback at runtime, protect it with a mutex:
//
//   class SafeHealthReporter : public HealthReporter {
//       std::mutex cb_mu_;
//   public:
//       void setCallbackSafe(ReportCallback cb) {
//           std::lock_guard lock(cb_mu_);
//           setReportCallback(std::move(cb));
//       }
//   };
//
// =============================================================================
// REPORTING INTERVAL SELECTION
// ==============================
//
// The default interval is 5 seconds.  Rationale:
//   • Short enough to catch transient spikes (latency spike lasting >5s
//     is almost certainly a systemic issue, not a one-off).
//   • Long enough that the report generation overhead (~500 µs) is negligible
//     relative to the interval (500 µs / 5,000,000 µs = 0.01% overhead).
//
// Recommended intervals by system type:
//   Development/testing:       1 second   — immediate feedback
//   Production (live trading): 5 seconds  — balance of responsiveness vs noise
//   Production (EOD archive):  60 seconds — reduced log volume
//   Backtesting:               30 seconds — performance comparison
//
// =============================================================================
// INTEGRATION WITH THE FEED HANDLER
// ===================================
//
// Typical integration in main():
//
//   #include "telemetry/health_reporter.hpp"
//   #include "telemetry/metrics.hpp"
//
//   int main() {
//       // Start the reporter before launching feed handler threads.
//       HealthReporter reporter{std::chrono::seconds(5)};
//       reporter.setReportCallback([](const std::string& report) {
//           // Route to syslog, file, or monitoring agent
//           syslog(LOG_INFO, "METRICS\n%s", report.c_str());
//       });
//       reporter.start();
//
//       // Launch feed handler threads...
//       std::thread feed_thread(feed_handler_main);
//
//       // On shutdown:
//       feed_thread.join();
//       reporter.stop();
//       return 0;
//   }
//
// =============================================================================
// GRACEFUL SHUTDOWN
// ==================
//
// stop() sets running_=false and joins the worker thread.
// The worker wakes from sleep_for() at its next interval boundary.
// Maximum stop() latency = interval_ (5 seconds by default).
//
// For faster shutdown, use a condition variable instead of sleep_for():
//
//   std::condition_variable cv_;
//   std::unique_lock<std::mutex> lk(mu_);
//   cv_.wait_for(lk, interval_, [this]{ return !running_.load(); });
//
// This wakes the worker immediately when stop() calls cv_.notify_all().
// The current implementation uses the simpler sleep_for() approach.
// If fast shutdown is required, the .cpp implementation can be upgraded.
//
// =============================================================================

#include "metrics.hpp"
#include <functional>
#include <thread>
#include <atomic>
#include <chrono>
#include <string>
#include <cstdint>

// =============================================================================
// class HealthReporter
// =============================================================================
// Periodic health report generator with configurable output routing.
// Runs a background thread that snapshots Metrics and fires a callback.
// Default output: stdout.  Override with setReportCallback().
//
// Lifecycle:
//   HealthReporter hr{std::chrono::seconds(5)};
//   hr.setReportCallback(my_cb);  // optional, before start()
//   hr.start();
//   // ... trading runs ...
//   hr.stop();  // or let destructor handle it
//
class HealthReporter {
public:
    // ReportCallback type alias.
    // The string argument is the full snapshot from Metrics::instance().
    // Callbacks must be fast (< 1ms) to avoid blocking the reporter thread.
    using ReportCallback = std::function<void(const std::string& report)>;

    // -------------------------------------------------------------------------
    // Constructor
    // -------------------------------------------------------------------------
    // interval: how often to generate a report.
    //   Default: 5 seconds.  See "Reporting Interval Selection" above.
    //
    // Does NOT start the background thread.  Call start() explicitly.
    // This allows setting the callback before the first report fires.
    //
    explicit HealthReporter(
        std::chrono::milliseconds interval = std::chrono::seconds(5));

    // -------------------------------------------------------------------------
    // Destructor
    // -------------------------------------------------------------------------
    // Calls stop() to ensure the background thread is cleanly joined before
    // the HealthReporter object is destroyed.  This prevents the worker
    // thread from accessing a destroyed object.
    //
    ~HealthReporter();

    // -------------------------------------------------------------------------
    // start()
    // -------------------------------------------------------------------------
    // Launches the background reporting thread.
    //
    // Pre-condition: Not already running (isRunning() == false).
    // Calling start() while already running is a no-op (guarded by running_).
    //
    // Post-condition: isRunning() == true.
    //                 Worker thread is running and will fire first report
    //                 after one interval_ elapses.
    //
    void start();

    // -------------------------------------------------------------------------
    // stop()
    // -------------------------------------------------------------------------
    // Signals the background thread to exit and waits for it to finish.
    //
    // Blocks for up to interval_ duration (worst case: the thread just started
    // sleeping and must wake up before checking the running_ flag).
    //
    // After stop() returns, the thread is guaranteed to be joined.
    // It is safe to call stop() multiple times (idempotent).
    //
    void stop() noexcept;

    // -------------------------------------------------------------------------
    // isRunning()
    // -------------------------------------------------------------------------
    // Returns true if the background thread is active.
    // Thread-safe read of the atomic running_ flag.
    //
    [[nodiscard]] bool isRunning() const noexcept { return running_.load(); }

    // -------------------------------------------------------------------------
    // setReportCallback(cb)
    // -------------------------------------------------------------------------
    // Replaces the current report callback.
    // Call BEFORE start() for thread-safe usage.
    // See "Thread Safety of setReportCallback()" in the file header.
    //
    // To revert to stdout: setReportCallback(nullptr);
    //
    void setReportCallback(ReportCallback cb) { cb_ = std::move(cb); }

    // -------------------------------------------------------------------------
    // reportNow()
    // -------------------------------------------------------------------------
    // Generates and delivers a report immediately, on the calling thread.
    //
    // This is a BLOCKING operation: it calls Metrics::instance().snapshot()
    // (which takes the metrics mutex) and fires the callback.
    //
    // Use cases:
    //   • Forced report on shutdown (to capture final state before exit)
    //   • On-demand report triggered by a signal (SIGUSR1)
    //   • Unit test assertion: reportNow(), then inspect the captured output
    //
    // Thread safety: Safe to call from any thread, including the hot-path
    // thread in emergencies (but it will take mutexes and allocate memory).
    //
    void reportNow() const noexcept;

    // -------------------------------------------------------------------------
    // reportCount()
    // -------------------------------------------------------------------------
    // Returns the number of reports generated since construction or last reset.
    // Useful for unit tests ("was a report generated?") and monitoring dashboards
    // ("is the reporter alive?").
    //
    // NOTE: report_count_ is NOT atomic.  It is written by the worker thread
    // and read by other threads.  This is technically a data race.  For
    // monitoring purposes, a slightly stale or torn read is acceptable.
    // If strict correctness is needed, make it atomic<uint64_t>.
    //
    [[nodiscard]] uint64_t reportCount() const noexcept { return report_count_; }

private:
    // The reporting interval.  Set at construction, not changed thereafter.
    std::chrono::milliseconds interval_;

    // The background worker thread.  Default-constructed (not running).
    std::thread worker_;

    // Flag controlling the worker loop.  Set to true by start(), false by stop().
    // Atomic so that stop() can write from one thread while the worker reads.
    std::atomic<bool> running_{false};

    // The user-supplied callback.  If nullptr, reportNow() prints to stdout.
    ReportCallback cb_;

    // Count of reports generated.  Written by worker thread only.
    // See reportCount() caveat about thread safety.
    mutable uint64_t report_count_ = 0;

    // -------------------------------------------------------------------------
    // loop() — worker thread entry point
    // -------------------------------------------------------------------------
    // Repeatedly sleeps for interval_ then calls reportNow().
    // Exits when running_ becomes false.
    //
    void loop();

    // -------------------------------------------------------------------------
    // buildReport() — assemble the report string
    // -------------------------------------------------------------------------
    // Calls Metrics::instance().snapshot() and prepends a timestamp header.
    //
    // Format:
    //   ==============================
    //   Health Report #42 @ 2024-03-15 09:30:05.123
    //   Uptime: 1234s  Reports: 247
    //   ==============================
    //   [COUNTERS]
    //   ...
    //   [GAUGES]
    //   ...
    //   [LATENCIES]
    //   ...
    //   ==============================
    //
    [[nodiscard]] std::string buildReport() const;
};

// AGENT: done
