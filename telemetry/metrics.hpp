#pragma once
#include <atomic>
#include <cstdint>
struct Counter {
    std::atomic<uint64_t> value{0};
    void inc() noexcept { value.fetch_add(1, std::memory_order_relaxed); }
    void add(uint64_t n) noexcept { value.fetch_add(n, std::memory_order_relaxed); }
    uint64_t load() const noexcept { return value.load(std::memory_order_relaxed); }
};
namespace metrics {
    inline Counter orders_sent;
    inline Counter orders_filled;
    inline Counter orders_rejected;
    inline Counter msgs_received;
    inline Counter gaps_detected;
}
