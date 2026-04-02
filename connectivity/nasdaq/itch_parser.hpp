#pragma once
#include "../../protocol/itch_messages.hpp"
#include "../../market_data/dispatcher.hpp"
#include "../../market_data/normalizer.hpp"

// NASDAQ TotalView-ITCH 5.0 binary feed parser.
// Reads raw bytes from MoldUDP64 payload → dispatches normalized MDMessages.
// Pure parser — no network I/O. Feed raw datagrams in via parse().

class ItchParser {
public:
    explicit ItchParser(Dispatcher& dispatcher)
        : dispatcher_(dispatcher) {}

    // Feed a single ITCH message payload (after MoldUDP64 framing is stripped)
    void parse(const char* buf, uint16_t len) noexcept;

private:
    void handleAddOrder       (const itch::AddOrder&         msg) noexcept;
    void handleOrderExecuted  (const itch::OrderExecuted&    msg) noexcept;
    void handleOrderCancel    (const itch::OrderCancel&      msg) noexcept;
    void handleOrderDelete    (const itch::OrderDelete&      msg) noexcept;
    void handleOrderReplace   (const itch::OrderReplace&     msg) noexcept;
    void handleTrade          (const itch::Trade&            msg) noexcept;

    Dispatcher&       dispatcher_;
    NasdaqNormalizer  normalizer_;
};
