#pragma once
#include "../../market_data/dispatcher.hpp"
// NYSE Pillar market data feed parser -- stub
// TODO: implement NYSE Pillar binary protocol parsing -> MDMessage
class PillarFeedParser {
public:
    explicit PillarFeedParser(Dispatcher& dispatcher) : dispatcher_(dispatcher) {}
    void parse(const char* buf, uint16_t len) noexcept;
private:
    Dispatcher& dispatcher_;
};
