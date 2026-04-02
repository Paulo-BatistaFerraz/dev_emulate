#pragma once
#include <cstdint>
#include <string_view>

// Lock-free binary logger — writes to a ring buffer, flushed by a background thread.
// On the hot path: a single atomic store. No malloc, no syscall, no lock.
// TODO: implement ring buffer + disk writer thread

struct BinaryLogger {
    void write(std::string_view tag, uint64_t id, uint32_t symbol, uint32_t qty) {
        // stub — ring buffer write goes here
        (void)tag; (void)id; (void)symbol; (void)qty;
    }
};
