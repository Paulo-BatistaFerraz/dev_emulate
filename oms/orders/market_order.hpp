#pragma once
#include "../../interfaces/i_order.hpp"
#include "../../interfaces/i_session.hpp"
#include "../../infra/logging/binary_logger.hpp"

// Command: MarketOrder
// Knows how to execute itself, cancel itself, and serialize itself.
// The OMS calls execute() — it never switches on order type.

class MarketOrder final : public IOrder {
public:
    MarketOrder(ClOrdId id, Symbol sym, uint32_t qty, MDSide side)
        : id_(id), symbol_(sym), qty_(qty), side_(side), state_(OrderState::New) {}

    void execute(ISession& session) override {
        state_ = OrderState::PendingAck;
        session.send(*this);
    }

    void cancel(ISession& session) override {
        if (state_ == OrderState::Acked || state_ == OrderState::PartialFill) {
            state_ = OrderState::PendingCancel;
            session.cancel(id_);
        }
    }

    void serialize(BinaryLogger& log) const override {
        log.write("MKT", id_, symbol_, qty_);
    }

    ClOrdId    id()     const noexcept override { return id_; }
    Symbol     symbol() const noexcept override { return symbol_; }
    OrderState state()  const noexcept override { return state_; }

    // OMS calls this on execution report arrival
    void onAck()             noexcept { state_ = OrderState::Acked; }
    void onFill(uint32_t qty) noexcept {
        filled_qty_ += qty;
        state_ = (filled_qty_ >= qty_) ? OrderState::Filled : OrderState::PartialFill;
    }
    void onReject()          noexcept { state_ = OrderState::Rejected; }

private:
    ClOrdId    id_;
    Symbol     symbol_;
    uint32_t   qty_;
    uint32_t   filled_qty_ = 0;
    MDSide     side_;
    OrderState state_;
};
