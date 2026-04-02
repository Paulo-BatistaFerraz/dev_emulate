#pragma once
#include <unordered_map>
#include "../interfaces/i_order.hpp"

// Hash map: cl_ord_id → IOrder*
// OMS owns the order objects (via PoolAllocator).
// OrderMap holds raw pointers — lifetime managed by OMS, not OrderMap.

class OrderMap {
public:
    void insert(ClOrdId id, IOrder* order) {
        map_[id] = order;
    }

    IOrder* find(ClOrdId id) const noexcept {
        auto it = map_.find(id);
        return it != map_.end() ? it->second : nullptr;
    }

    void remove(ClOrdId id) noexcept {
        map_.erase(id);
    }

    std::size_t size() const noexcept { return map_.size(); }

private:
    std::unordered_map<ClOrdId, IOrder*> map_;
};
