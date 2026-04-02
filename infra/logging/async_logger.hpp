#pragma once
#include <cstddef>
#include <string_view>
// Lock-free ring buffer -> background disk writer thread.
class AsyncLogger {
public:
    explicit AsyncLogger(const char* path, std::size_t ring_size = 1 << 20);
    ~AsyncLogger();
    void log(std::string_view msg) noexcept;
    void flush();
};
