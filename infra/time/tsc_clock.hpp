#pragma once
#include <cstdint>
#include <ctime>

// RDTSC-based nanosecond clock.
// ~10-30 cycles to read vs ~1000 cycles for clock_gettime(CLOCK_REALTIME).
// Calibrate once at startup against CLOCK_REALTIME, then use TSC for everything.
//
// RULE: TSC is per-core on old hardware. Pin the feed thread to one core
//       (see cpu_affinity.hpp) or use RDTSCP which includes a core ID.

class TscClock {
public:
    // Call once at startup to calibrate TSC → nanoseconds ratio
    void calibrate(int samples = 100) noexcept {
        uint64_t tsc_start = rdtsc();
        uint64_t wall_start = wallNs();

        // Busy-wait 10ms for calibration
        while (wallNs() - wall_start < 10'000'000ULL) {}

        uint64_t tsc_end  = rdtsc();
        uint64_t wall_end = wallNs();

        tsc_per_ns_ = static_cast<double>(tsc_end - tsc_start) /
                      static_cast<double>(wall_end - wall_start);
        tsc_origin_ = tsc_start;
        wall_origin_= wall_start;

        (void)samples;
    }

    uint64_t nowNs() const noexcept {
        return wall_origin_ + static_cast<uint64_t>(
            (rdtsc() - tsc_origin_) / tsc_per_ns_);
    }

    static uint64_t rdtsc() noexcept {
#if defined(__x86_64__)
        uint32_t lo, hi;
        __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
        return (static_cast<uint64_t>(hi) << 32) | lo;
#else
        return 0;
#endif
    }

private:
    static uint64_t wallNs() noexcept {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL + ts.tv_nsec;
    }

    double   tsc_per_ns_  = 1.0;
    uint64_t tsc_origin_  = 0;
    uint64_t wall_origin_ = 0;
};
