#pragma once
#include <atomic>
#include <cstddef>
#include <optional>

// Single-Producer Single-Consumer lock-free queue.
// Cache-line padded to prevent false sharing between producer and consumer.
// Zero heap allocation after construction. Fixed capacity (must be power of 2).
// Used on the hot path: feed thread → strategy thread.
//
// RULE: only ONE thread calls push(). Only ONE thread calls pop().
//       Violating this is UB — no assertions, no locks, no mercy.

static constexpr std::size_t CACHE_LINE = 64;

template<typename T, std::size_t Capacity>
class SpscQueue {
    static_assert((Capacity & (Capacity - 1)) == 0,
                  "Capacity must be a power of 2");

public:
    bool push(const T& val) noexcept {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        const std::size_t next = (head + 1) & mask_;

        if (next == tail_.load(std::memory_order_acquire))
            return false;   // full

        slots_[head] = val;
        head_.store(next, std::memory_order_release);
        return true;
    }

    std::optional<T> pop() noexcept {
        const std::size_t tail = tail_.load(std::memory_order_relaxed);

        if (tail == head_.load(std::memory_order_acquire))
            return std::nullopt;   // empty

        T val = slots_[tail];
        tail_.store((tail + 1) & mask_, std::memory_order_release);
        return val;
    }

    bool empty() const noexcept {
        return head_.load(std::memory_order_acquire) ==
               tail_.load(std::memory_order_acquire);
    }

    std::size_t size() const noexcept {
        return (head_.load(std::memory_order_acquire) -
                tail_.load(std::memory_order_acquire)) & mask_;
    }

private:
    static constexpr std::size_t mask_ = Capacity - 1;

    // Producer writes head, consumer reads it
    alignas(CACHE_LINE) std::atomic<std::size_t> head_{0};

    // Consumer writes tail, producer reads it
    alignas(CACHE_LINE) std::atomic<std::size_t> tail_{0};

    // Slot storage — separate cache line to avoid false sharing with indices
    alignas(CACHE_LINE) T slots_[Capacity]{};
};
