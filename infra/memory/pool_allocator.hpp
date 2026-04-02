#pragma once
#include <cstddef>
#include <cassert>

// Fixed-size slab allocator. Zero malloc on the hot path.
// Pre-allocates N slots of size sizeof(T) at construction.
// allocate() = pop a free slot pointer. free() = push it back.
// Not thread-safe — one pool per thread, or external lock (off hot path only).
//
// Use for: Order objects, MDMessage buffers, anything allocated per-tick.

template<typename T, std::size_t Capacity>
class PoolAllocator {
public:
    PoolAllocator() {
        for (std::size_t i = 0; i < Capacity; ++i)
            free_list_[i] = &slots_[i];
        free_count_ = Capacity;
    }

    T* allocate() noexcept {
        if (free_count_ == 0) return nullptr;
        return reinterpret_cast<T*>(free_list_[--free_count_]);
    }

    void deallocate(T* ptr) noexcept {
        assert(free_count_ < Capacity);
        free_list_[free_count_++] = ptr;
    }

    std::size_t available() const noexcept { return free_count_; }

private:
    alignas(T) unsigned char slots_[Capacity][sizeof(T)];
    void*       free_list_[Capacity];
    std::size_t free_count_ = 0;
};
