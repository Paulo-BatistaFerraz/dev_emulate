#pragma once
#include <cstdint>

// Base signal interface.
// A signal is a scalar in [-1, 1]: -1 = max short, +1 = max long, 0 = flat.
// AlphaModel aggregates signals → target position.
// Signals are stateless value types — compute fresh each tick.

struct Signal {
    double   value     = 0.0;   // [-1, 1]
    double   confidence= 0.0;   // [0, 1] — used for position sizing
    uint64_t timestamp_ns = 0;
    uint32_t symbol    = 0;

    bool isValid() const noexcept {
        return value >= -1.0 && value <= 1.0 &&
               confidence >= 0.0 && confidence <= 1.0;
    }
};

// Interface for signal generators
struct ISignalGenerator {
    virtual Signal compute(uint32_t symbol, uint64_t now_ns) const noexcept = 0;
    virtual ~ISignalGenerator() = default;
};
