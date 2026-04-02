#pragma once
#include <cstdint>
#include <cstring>

// Endian swap, checksum, length prefix utilities.
// All ITCH/OUCH fields are big-endian on the wire.
// x86 is little-endian — swap everything coming in and going out.

namespace wire {

inline uint16_t bswap16(uint16_t v) noexcept {
    return __builtin_bswap16(v);
}
inline uint32_t bswap32(uint32_t v) noexcept {
    return __builtin_bswap32(v);
}
inline uint64_t bswap64(uint64_t v) noexcept {
    return __builtin_bswap64(v);
}

// Read big-endian value from unaligned buffer (safe on all platforms)
template<typename T>
inline T readBE(const void* ptr) noexcept {
    T val;
    std::memcpy(&val, ptr, sizeof(T));
    if constexpr (sizeof(T) == 2) return bswap16(val);
    if constexpr (sizeof(T) == 4) return bswap32(val);
    if constexpr (sizeof(T) == 8) return bswap64(val);
    return val;
}

// Write big-endian value to unaligned buffer
template<typename T>
inline void writeBE(void* ptr, T val) noexcept {
    if constexpr (sizeof(T) == 2) val = bswap16(val);
    if constexpr (sizeof(T) == 4) val = bswap32(val);
    if constexpr (sizeof(T) == 8) val = bswap64(val);
    std::memcpy(ptr, &val, sizeof(T));
}

// FIX checksum: sum of all bytes mod 256, formatted as 3-digit string
inline uint8_t fixChecksum(const char* buf, std::size_t len) noexcept {
    uint32_t sum = 0;
    for (std::size_t i = 0; i < len; ++i) sum += static_cast<uint8_t>(buf[i]);
    return static_cast<uint8_t>(sum % 256);
}

// MoldUDP64 length prefix: 2-byte big-endian message length
inline uint16_t moldLength(const void* msg_start) noexcept {
    return readBE<uint16_t>(msg_start);
}

} // namespace wire
