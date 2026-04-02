#pragma once
#include <cstdint>
#include <functional>
#include <vector>
// O(1) timeout scheduling via hashed timing wheel.
class TimerWheel {
public:
    using Callback = std::function<void()>;
    TimerWheel(uint64_t tick_ns, std::size_t slots);
    void scheduleAfter(uint64_t delay_ns, Callback cb);
    void tick(uint64_t now_ns);
private:
    uint64_t tick_ns_;
    std::size_t current_slot_ = 0;
    std::vector<std::vector<Callback>> wheel_;
};
