#pragma once
#include "../../market_data/dispatcher.hpp"
// CBOE PITCH 2.x feed parser -- stub
class PitchParser {
public:
    explicit PitchParser(Dispatcher& dispatcher) : dispatcher_(dispatcher) {}
    void parse(const char* buf, uint16_t len) noexcept;
private:
    Dispatcher& dispatcher_;
};
