#pragma once
#include "../infra/time/tsc_clock.hpp"
#include <cstdint>

// RDTSC-bracketed latency probe for the hot path.
// Start/stop a probe around a code region. Stores delta in nanoseconds.
// Zero overhead when ENABLE_PROBES is not defined.
//
// Usage:
//   LatencyProbe probe;
//   probe.start();
//   // ... code to measure ...
//   probe.stop();
//   uint64_t ns = probe.elapsedNs();

#ifdef ENABLE_PROBES

class LatencyProbe {
public:
    inline void start() noexcept {
        t0_ = TscClock::rdtsc();
    }

    inline void stop() noexcept {
        t1_ = TscClock::rdtsc();
    }

    uint64_t elapsedCycles() const noexcept { return t1_ - t0_; }

    // Approximate — requires calibrated TscClock::tsc_per_ns_ (global)
    // For accurate ns, pass a calibrated TscClock instance
    uint64_t elapsedNs(double tsc_per_ns) const noexcept {
        return static_cast<uint64_t>(elapsedCycles() / tsc_per_ns);
    }

private:
    uint64_t t0_ = 0;
    uint64_t t1_ = 0;
};

#else

// Zero-cost stub when probes are disabled
struct LatencyProbe {
    inline void     start()                          noexcept {}
    inline void     stop()                           noexcept {}
    inline uint64_t elapsedCycles()            const noexcept { return 0; }
    inline uint64_t elapsedNs(double)          const noexcept { return 0; }
};

#endif
