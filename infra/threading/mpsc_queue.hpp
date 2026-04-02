#pragma once
#include <atomic>
#include <optional>
// Multi-Producer Single-Consumer lock-free queue -- stub
// TODO: implement Michael-Scott queue
template<typename T, std::size_t Capacity>
class MpscQueue {
public:
    bool push(const T& val) noexcept;
    std::optional<T> pop() noexcept;
};
