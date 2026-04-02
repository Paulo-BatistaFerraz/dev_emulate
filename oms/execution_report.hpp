#pragma once
#include "../interfaces/i_order.hpp"
class OrderMap;
class ExecutionReportHandler {
public:
    using FillCallback = void(*)(uint32_t symbol, double qty, double price, void* ctx);
    ExecutionReportHandler(OrderMap& order_map, FillCallback on_fill, void* ctx)
        : order_map_(order_map), on_fill_(on_fill), ctx_(ctx) {}
    void onAck   (ClOrdId id) noexcept;
    void onFill  (ClOrdId id, uint32_t qty, double price) noexcept;
    void onCancel(ClOrdId id) noexcept;
    void onReject(ClOrdId id, char reason) noexcept;
private:
    OrderMap&    order_map_;
    FillCallback on_fill_;
    void*        ctx_;
};
