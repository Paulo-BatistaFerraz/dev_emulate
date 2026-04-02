#pragma once
#include "dispatcher.hpp"

// Decorator over Dispatcher.
// Merges rapid-fire updates at a configurable rate before fan-out.
// Prevents the strategy thread from being flooded on fast markets.
// Rate = 0 means pass-through (no conflation).

class Conflator {
public:
    explicit Conflator(Dispatcher& downstream, uint64_t rate_ns = 0)
        : downstream_(downstream), rate_ns_(rate_ns) {}

    void onMessage(const MDMessage& msg, uint64_t now_ns) noexcept;

    void setRate(uint64_t rate_ns) noexcept { rate_ns_ = rate_ns; }

private:
    void flush(uint64_t now_ns) noexcept;

    Dispatcher& downstream_;
    uint64_t    rate_ns_;
    uint64_t    last_flush_ns_ = 0;
    MDMessage   pending_{};
    bool        has_pending_   = false;
};
