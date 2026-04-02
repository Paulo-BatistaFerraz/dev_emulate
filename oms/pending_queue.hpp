#pragma once
#include <deque>
#include <cstdint>
#include "../interfaces/i_order.hpp"

// Orders awaiting acknowledgement from the exchange, with timeout tracking.
// If an ack doesn't arrive within timeout_ns, the order is considered lost
// and a cancel-on-disconnect is issued.

struct PendingEntry {
    IOrder*  order;
    uint64_t sent_at_ns;
};

class PendingQueue {
public:
    explicit PendingQueue(uint64_t timeout_ns = 500'000'000ULL) // 500ms default
        : timeout_ns_(timeout_ns) {}

    void push(IOrder* order, uint64_t now_ns) {
        queue_.push_back({order, now_ns});
    }

    // Returns expired orders (no ack received within timeout)
    // Caller is responsible for cancelling them
    IOrder* popExpired(uint64_t now_ns) noexcept {
        if (queue_.empty()) return nullptr;
        auto& front = queue_.front();
        if (now_ns - front.sent_at_ns >= timeout_ns_) {
            IOrder* o = front.order;
            queue_.pop_front();
            return o;
        }
        return nullptr;
    }

    void onAck(ClOrdId id) noexcept;   // removes from queue on receipt

    std::size_t size() const noexcept { return queue_.size(); }

private:
    std::deque<PendingEntry> queue_;
    uint64_t timeout_ns_;
};
