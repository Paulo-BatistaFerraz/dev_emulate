#pragma once
#include "md_message.hpp"
#include "../protocol/itch_messages.hpp"

// Translates venue-specific wire structs → normalized MDMessage.
// Everything downstream of the Normalizer sees only MDMessage.
// Adding a new venue = new Normalizer subclass. BookBuilder unchanged.

class NasdaqNormalizer {
public:
    MDMessage normalize(const itch::AddOrder&      msg) const noexcept;
    MDMessage normalize(const itch::OrderExecuted& msg) const noexcept;
    MDMessage normalize(const itch::OrderCancel&   msg) const noexcept;
    TradeMessage normalizeTrade(const itch::Trade& msg) const noexcept;
};
