#pragma once
#include <cstddef>
#include <cstdint>
// Monotonic bump allocator. No free(). Reset entire arena at once.
class Arena {
public:
    explicit Arena(std::size_t size);
    ~Arena();
    void* allocate(std::size_t bytes, std::size_t align = 8) noexcept;
    void  reset() noexcept { cursor_ = base_; }
    std::size_t used()      const noexcept;
    std::size_t remaining() const noexcept;
private:
    uint8_t* base_   = nullptr;
    uint8_t* cursor_ = nullptr;
    uint8_t* end_    = nullptr;
};
