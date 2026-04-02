#pragma once
#include "signal.hpp"
#include <vector>

// Aggregates one or more ISignalGenerators → scalar alpha in [-1, 1].
// Weighted average by confidence. Feeds into ExecutionAlgo via onSignal().

class AlphaModel {
public:
    void addGenerator(ISignalGenerator* gen, double weight = 1.0) {
        generators_.push_back({gen, weight});
    }

    // Call once per tick to compute combined alpha
    double compute(uint32_t symbol, uint64_t now_ns) const noexcept;

private:
    struct WeightedGen {
        ISignalGenerator* gen;
        double            weight;
    };
    std::vector<WeightedGen> generators_;
};
