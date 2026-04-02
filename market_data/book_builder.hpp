#pragma once
#include "book.hpp"
#include "md_message.hpp"
#include "../protocol/itch_messages.hpp"

// Builds an incremental order book from ITCH add/cancel/execute messages.
// Pure: no network I/O, no logging. Takes raw ITCH → updates Book.
// One BookBuilder per symbol. BookBuilderMap owns N of these.

class BookBuilder {
public:
    explicit BookBuilder(uint32_t symbol) : book_{symbol} {}

    void onAdd   (const itch::AddOrder&         msg) noexcept;
    void onCancel(const itch::OrderCancel&       msg) noexcept;
    void onDelete(const itch::OrderDelete&       msg) noexcept;
    void onReplace(const itch::OrderReplace&     msg) noexcept;
    void onExecute(const itch::OrderExecuted&    msg) noexcept;

    // Returns normalized MDMessage for downstream (Dispatcher)
    MDMessage toMDMessage() const noexcept;

    const Book& book() const noexcept { return book_; }

private:
    Book book_;
    // TODO: order_id → {side, price, qty} map for delta updates
};
