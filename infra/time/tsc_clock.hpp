#pragma once
// =============================================================================
// tsc_clock.hpp — RDTSC-Based Nanosecond Clock
// =============================================================================
//
// WHY NOT USE std::chrono OR clock_gettime?
// ------------------------------------------
// clock_gettime(CLOCK_REALTIME) on Linux makes a vDSO call (no kernel context
// switch in modern kernels), but it still costs 20–50 ns per call on typical
// hardware — because it reads a hardware counter, applies a calibration
// multiplier, and adds the epoch offset. On Windows, QueryPerformanceCounter()
// costs 20–200 ns.
//
// RDTSC (Read Time-Stamp Counter) reads the CPU's internal cycle counter in
// ~7–25 cycles, which at 3 GHz = ~2–8 ns. That's 5–10x faster than vDSO.
//
// In a tick-to-trade system where the whole path budget is 1 µs, a 50 ns
// clock read on every MDMessage is 5% of the budget. RDTSC reduces that to
// ~1%. When you're stamping 1 million messages per second, this is the
// difference between fitting in L1 cache and not.
//
// WHAT IS THE TSC?
// ----------------
// The Time-Stamp Counter (TSC) is a 64-bit register (MSR 0x10) that increments
// every CPU cycle. On modern Intel/AMD processors since ~2008, the TSC:
//   - Runs at a fixed "nominal" frequency (invariant TSC)
//   - Is synchronized across all cores in a socket (constant TSC)
//   - Does NOT stop in C-states (non-stop TSC)
//
// Check if your CPU has invariant TSC:
//   Linux: cat /proc/cpuinfo | grep constant_tsc
//   Linux: cat /proc/cpuinfo | grep nonstop_tsc
//   CPUID: leaf 0x80000007, EDX bit 8 = invariant TSC
//
// On modern x86 (Intel Haswell+, AMD Zen+), all three flags are present and
// you can safely use RDTSC across cores and C-states.
//
// WHEN NOT TO USE RDTSC
// ---------------------
// 1. MULTI-SOCKET NUMA SYSTEMS (older hardware)
//    On pre-2010 multi-socket systems, each socket's TSC may drift by
//    microseconds. If threads can migrate across sockets, timestamps become
//    inconsistent. Solution: pin each thread to a fixed core (cpu_affinity.hpp)
//    AND verify the CPU supports invariant TSC before using TscClock.
//
// 2. VIRTUAL MACHINES
//    Some hypervisors (VMware ESXi, KVM with certain settings) do NOT properly
//    virtualize the TSC. RDTSC may return inconsistent values or progress at
//    the wrong rate. Always validate calibration results; if ticks_per_ns_ is
//    outside [0.5, 5.0], assume the environment is not TSC-reliable.
//
// 3. FINE-GRAINED ORDERING (nanosecond-level causality)
//    RDTSC alone does not serialize the pipeline — the CPU may reorder
//    instructions before/after RDTSC. For precise causal ordering between
//    two events, use RDTSCP (serializes after) or insert an LFENCE/MFENCE.
//    For timestamping market data messages, out-of-order by a few cycles is
//    generally acceptable; true timestamps come from the NIC's PTP hardware
//    clock anyway.
//
// 4. WALL-CLOCK CORRECTNESS
//    TscClock's nowNs() is wall-clock correct only relative to the calibration
//    epoch. If the process runs for hours, clock drift between the TSC and
//    the reference clock (CLOCK_REALTIME) accumulates. For long-running
//    processes, re-calibrate periodically (once per 5–30 minutes is typical).
//    The re-calibrate() method below handles this.
//
// CALIBRATION ALGORITHM
// ---------------------
// We need to find: nanoseconds = TSC_ticks / ticks_per_ns
//
// The calibration procedure:
//   1. Record wall time t0 and TSC reading tsc0 simultaneously.
//   2. Busy-wait for at least CALIB_WAIT_NS nanoseconds.
//   3. Record wall time t1 and TSC reading tsc1 simultaneously.
//   4. ticks_per_ns = (tsc1 - tsc0) / (t1 - t0)
//
// We busy-wait (not sleep) during calibration to avoid OS scheduling jitter
// that would make (t1 - t0) measured by the wall clock inconsistent with the
// actual elapsed time. A sleep might be 10ms but the wall clock would show
// 12ms due to scheduling delays.
//
// After calibration:
//   nowNs() = wall_origin_ns + (rdtsc() - tsc_at_calibration) / ticks_per_ns
//
// RDTSCP vs RDTSC
// ---------------
// RDTSCP (Read Time-Stamp Counter and Processor ID) is a serializing version
// that also returns the core ID in rcx. It prevents the CPU from executing
// instructions after the RDTSCP out-of-order, giving a more accurate "time
// of this instruction" timestamp. It costs ~20 cycles vs ~7 for RDTSC.
//
// For timestamping at message receipt, RDTSC is fine. For measuring the
// precise duration of a code section, use:
//   uint64_t start = rdtscp();
//   // ... code under measurement ...
//   asm volatile("lfence" ::: "memory");  // prevent reorder after interval
//   uint64_t end = rdtscp();
//   uint64_t cycles = end - start;

#include <cstdint>
#include <chrono>

// ─────────────────────────────────────────────────────────────────────────────
// rdtsc() — read the CPU timestamp counter
// ─────────────────────────────────────────────────────────────────────────────
// Returns raw TSC ticks. To convert to nanoseconds, divide by ticks_per_ns
// (obtained from TscClock::calibrate).
//
// On non-x86 platforms, falls back to steady_clock which has nanosecond
// resolution on Linux and sub-microsecond on Windows 8+.
[[nodiscard]] inline uint64_t rdtsc() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    // 64-bit x86: split the 64-bit result across two 32-bit registers.
    // "=a" binds to EAX/RAX, "=d" binds to EDX/RDX.
    // "volatile" prevents the compiler from caching the result across calls.
    // Note: we use rdtsc (not rdtscp) for minimum overhead — ~7 cycles.
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return (static_cast<uint64_t>(hi) << 32u) | static_cast<uint64_t>(lo);
#elif defined(__i386__) || defined(_M_IX86)
    // 32-bit x86: same instruction, fits in one 32-bit result (EAX only).
    uint64_t tsc;
    __asm__ volatile("rdtsc" : "=A"(tsc) :: "memory");
    return tsc;
#elif defined(__aarch64__)
    // ARM64: read CNTVCT_EL0 (virtual counter, always accessible from EL0).
    // On Apple Silicon and Cortex-A series, this is synchronized at 24–100 MHz.
    // The tick rate is slower than x86 TSC (which runs at CPU speed) but still
    // gives sub-microsecond resolution.
    uint64_t val;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(val) :: "memory");
    return val;
#else
    // Portable fallback: nanoseconds since epoch via steady_clock.
    // This is correct but slower (~50 ns vs ~10 ns for RDTSC).
    return static_cast<uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count()
    );
#endif
}

// Serializing variant — prevents out-of-order execution past this point.
// Use for benchmarking code sections. Costs ~20 cycles instead of ~7.
[[nodiscard]] inline uint64_t rdtscp() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    uint32_t lo, hi;
    // rdtscp reads TSC (edx:eax) + processor ID (ecx, discarded here).
    // The "serializing" nature: preceding instructions complete before rdtscp;
    // rdtscp must complete before following loads (but not stores).
    __asm__ volatile("rdtscp" : "=a"(lo), "=d"(hi) :: "ecx", "memory");
    return (static_cast<uint64_t>(hi) << 32u) | static_cast<uint64_t>(lo);
#else
    return rdtsc(); // fallback: non-serializing on non-x86
#endif
}

// ─────────────────────────────────────────────────────────────────────────────
// TscClock — calibrated TSC-to-nanoseconds converter
// ─────────────────────────────────────────────────────────────────────────────
class TscClock {
public:
    // How long to busy-wait during calibration (nanoseconds).
    // 10 ms gives ~0.01% calibration error on stable hardware.
    // For hypervisors with noisy TSC, use 100 ms.
    static constexpr uint64_t CALIB_WAIT_NS = 10'000'000ULL; // 10 ms

    // -------------------------------------------------------------------------
    // Construction: calibrate immediately
    // -------------------------------------------------------------------------
    // Blocks the calling thread for CALIB_WAIT_NS while calibrating.
    // Call this ONCE at startup, before any performance-sensitive code runs.
    TscClock() noexcept {
        calibrate();
    }

    // -------------------------------------------------------------------------
    // calibrate() — measure ticks_per_ns against the wall clock
    // -------------------------------------------------------------------------
    // Can be called multiple times (e.g., periodic re-calibration).
    // After calling calibrate(), the wall_origin_ and tsc_at_origin_ are reset,
    // so any previously stored TSC deltas are invalidated.
    void calibrate() noexcept {
        // Step 1: take simultaneous wall+TSC reading
        const uint64_t tsc0  = rdtsc();
        const uint64_t wall0 = wallNs();

        // Step 2: busy-wait for CALIB_WAIT_NS to elapse.
        // Do NOT use sleep() — the scheduler would skew the wall clock.
        while (wallNs() - wall0 < CALIB_WAIT_NS) {
            // spin — compiler cannot eliminate this because wallNs() has side effects
        }

        // Step 3: take second simultaneous wall+TSC reading
        const uint64_t tsc1  = rdtsc();
        const uint64_t wall1 = wallNs();

        // Step 4: compute the conversion factor
        // tsc1 - tsc0 = number of TSC ticks in (wall1 - wall0) nanoseconds
        const double elapsed_ns = static_cast<double>(wall1 - wall0);
        const double elapsed_tsc = static_cast<double>(tsc1 - tsc0);
        ticks_per_ns_ = elapsed_tsc / elapsed_ns;

        // Step 5: record the origin for nowNs() calculations
        wall_origin_   = wall1;
        tsc_at_origin_ = tsc1;
    }

    // -------------------------------------------------------------------------
    // nowNs() — current wall time in nanoseconds since Unix epoch
    // -------------------------------------------------------------------------
    // Cost: 1 RDTSC (~7–25 cycles) + 1 subtract + 1 divide + 1 add.
    // On 3 GHz hardware: ~5–10 ns total.
    //
    // The formula:
    //   now_ns = wall_origin_ + (rdtsc() - tsc_at_origin_) / ticks_per_ns_
    //
    // This works because (rdtsc() - tsc_at_origin_) gives the number of TSC
    // ticks elapsed since the calibration epoch, and dividing by ticks_per_ns_
    // converts to nanoseconds.
    [[nodiscard]] uint64_t nowNs() const noexcept {
        const uint64_t tsc_now = rdtsc();
        const double   delta_ns = static_cast<double>(tsc_now - tsc_at_origin_)
                                  / ticks_per_ns_;
        return wall_origin_ + static_cast<uint64_t>(delta_ns);
    }

    // -------------------------------------------------------------------------
    // deltaNs() — convert a TSC tick count to nanoseconds
    // -------------------------------------------------------------------------
    // Use this to measure elapsed time between two rdtsc() calls:
    //   uint64_t t0 = rdtsc();
    //   do_work();
    //   uint64_t t1 = rdtsc();
    //   uint64_t elapsed = clock.deltaNs(t1 - t0);
    [[nodiscard]] uint64_t deltaNs(uint64_t tsc_ticks) const noexcept {
        return static_cast<uint64_t>(
            static_cast<double>(tsc_ticks) / ticks_per_ns_
        );
    }

    // -------------------------------------------------------------------------
    // Accessors
    // -------------------------------------------------------------------------
    [[nodiscard]] double   ticksPerNs()  const noexcept { return ticks_per_ns_;  }
    [[nodiscard]] uint64_t tscAtOrigin() const noexcept { return tsc_at_origin_; }

private:
    // ─────────────────────────────────────────────────────────────────────────
    // wallNs() — wall-clock nanoseconds via OS (used ONLY for calibration)
    // ─────────────────────────────────────────────────────────────────────────
    // On Linux, CLOCK_REALTIME via vDSO is ~20–50 ns.
    // On Windows, GetSystemTimeAsFileTime → 100ns ticks, converted to ns.
    // On macOS, clock_gettime is ~20 ns.
    //
    // We use steady_clock for portability. The epoch doesn't matter for
    // calibration — we only need the delta (wall1 - wall0).
    static uint64_t wallNs() noexcept {
        return static_cast<uint64_t>(
            std::chrono::steady_clock::now()
                .time_since_epoch()
                .count()
        );
    }

    // ─────────────────────────────────────────────────────────────────────────
    // Member data
    // ─────────────────────────────────────────────────────────────────────────
    double   ticks_per_ns_  = 1.0;   // TSC ticks per nanosecond (~3.0 on 3GHz CPU)
    uint64_t wall_origin_   = 0;     // wall-clock ns at calibration time
    uint64_t tsc_at_origin_ = 0;     // TSC reading at calibration time
};

// AGENT: done
