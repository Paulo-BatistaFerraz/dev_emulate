#pragma once
#include <cstdint>
// Sends UDP heartbeat with metrics snapshot to monitoring service.
class HealthReporter {
public:
    struct Config {
        const char* target_host;
        uint16_t    target_port;
        uint32_t    interval_ms = 1000;
    };
    explicit HealthReporter(const Config& cfg);
    void report() noexcept;
private:
    Config cfg_;
    int    fd_ = -1;
};
