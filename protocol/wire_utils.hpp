#pragma once
// ============================================================================
// wire_utils.hpp — Byte-order and wire-format utilities
// ============================================================================
// This header provides everything needed to safely read and write integers
// in network byte order (big-endian), which is the wire format used by ITCH,
// OUCH, and FIX binary protocols.
//
// Design notes:
//   - Header-only: zero link-time cost, easy to include everywhere.
//   - constexpr bswap primitives: compiler can constant-fold all conversions
//     that happen at compile time (e.g., encoding fixed protocol constants).
//   - No exceptions: every function is noexcept. Bad input → undefined
//     behavior is the caller's responsibility (these are hot-path helpers).
//   - [[nodiscard]]: callers must use return values; silently ignoring a
//     conversion is almost always a bug.
//   - Separate readBE<T> / writeBE<T> for unaligned memory access: always
//     go through memcpy to avoid UB on strictly-aligned platforms.
//
// Endianness detection:
//   - Checked at compile time via __BYTE_ORDER__ macro (GCC/Clang).
//   - On big-endian hosts, ntoh/hton are no-ops.
//   - On little-endian hosts (x86, ARM LE), bytes are swapped.
//   - MSVC on x86 is always little-endian; GCC/Clang on x86 define
//     __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__.
//
// Thread safety: all functions are pure / stateless — safe to call from
// any thread with no synchronisation.
// ============================================================================

#include <cstdint>
#include <cstring>
#include <type_traits>
#include <string>       // needed for fixChecksum(std::string) overload

// ---------------------------------------------------------------------------
// Compile-time endianness detection
// ---------------------------------------------------------------------------
// We use the GCC/Clang predefined macros. If absent (MSVC on x86), we fall
// back to assuming little-endian, which is correct for all current MSVC
// targets that would run this code.
//
// The MDFH_BIG_ENDIAN macro is exposed so higher-level headers can also
// branch on host byte order if they need to.
// ---------------------------------------------------------------------------
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
#   define MDFH_BIG_ENDIAN 1
#else
#   define MDFH_BIG_ENDIAN 0
#endif

namespace wire {

// ============================================================================
// Section 1: Byte-swap primitives
// ============================================================================
// These are constexpr so the compiler can evaluate them at compile time for
// constant operands, avoiding any runtime cost.  On platforms that provide
// intrinsics (__builtin_bswap*) the compiler will emit a single instruction
// (e.g., BSWAP on x86, REV on ARM).  The portable fallback is a series of
// shifts and masks — still one cycle on a superscalar CPU.
//
// We deliberately do NOT use __builtin_bswap* here: they are not constexpr in
// all C++17 compilers, and the shift/mask implementation is equally fast after
// optimisation.  GCC/Clang will recognise the canonical pattern and emit the
// same BSWAP instruction anyway.
// ============================================================================

/// Reverse the byte order of a 16-bit value.
/// Example:  bswap16(0xAABB) → 0xBBAA
[[nodiscard]] inline constexpr uint16_t bswap16(uint16_t v) noexcept
{
    return static_cast<uint16_t>(
        ((v & uint16_t{0xFF00u}) >> 8) |
        ((v & uint16_t{0x00FFu}) << 8)
    );
}

/// Reverse the byte order of a 32-bit value.
/// Example:  bswap32(0x11223344) → 0x44332211
[[nodiscard]] inline constexpr uint32_t bswap32(uint32_t v) noexcept
{
    return ((v & 0xFF000000u) >> 24)
         | ((v & 0x00FF0000u) >>  8)
         | ((v & 0x0000FF00u) <<  8)
         | ((v & 0x000000FFu) << 24);
}

/// Reverse the byte order of a 64-bit value.
/// Example:  bswap64(0x0102030405060708) → 0x0807060504030201
[[nodiscard]] inline constexpr uint64_t bswap64(uint64_t v) noexcept
{
    return ((v & 0xFF00000000000000ull) >> 56)
         | ((v & 0x00FF000000000000ull) >> 40)
         | ((v & 0x0000FF0000000000ull) >> 24)
         | ((v & 0x000000FF00000000ull) >>  8)
         | ((v & 0x00000000FF000000ull) <<  8)
         | ((v & 0x0000000000FF0000ull) << 24)
         | ((v & 0x000000000000FF00ull) << 40)
         | ((v & 0x00000000000000FFull) << 56);
}

// ============================================================================
// Section 2: Network byte order ↔ host byte order (ntoh / hton)
// ============================================================================
// "Network byte order" is big-endian by IETF/POSIX convention (RFC 1700).
// ITCH, OUCH, and FIX-binary all follow this convention.
//
// ntoh = "network to host"  — convert incoming wire bytes to host integers
// hton = "host to network"  — convert host integers to outgoing wire bytes
//
// On a big-endian host these are identity functions.  On a little-endian host
// (all modern x86/x64 and most ARM targets) they invoke the bswap primitives.
//
// The 8-bit overloads are trivial no-ops included for completeness so callers
// can write uniform generic code.
// ============================================================================

// --- 8-bit: no swap needed regardless of host endianness ---
[[nodiscard]] inline constexpr uint8_t ntoh8(uint8_t v) noexcept { return v; }
[[nodiscard]] inline constexpr uint8_t hton8(uint8_t v) noexcept { return v; }

// --- 16-bit ---
#if MDFH_BIG_ENDIAN
[[nodiscard]] inline constexpr uint16_t ntoh16(uint16_t v) noexcept { return v; }
[[nodiscard]] inline constexpr uint16_t hton16(uint16_t v) noexcept { return v; }
#else
[[nodiscard]] inline constexpr uint16_t ntoh16(uint16_t v) noexcept { return bswap16(v); }
[[nodiscard]] inline constexpr uint16_t hton16(uint16_t v) noexcept { return bswap16(v); }
#endif

// --- 32-bit ---
#if MDFH_BIG_ENDIAN
[[nodiscard]] inline constexpr uint32_t ntoh32(uint32_t v) noexcept { return v; }
[[nodiscard]] inline constexpr uint32_t hton32(uint32_t v) noexcept { return v; }
#else
[[nodiscard]] inline constexpr uint32_t ntoh32(uint32_t v) noexcept { return bswap32(v); }
[[nodiscard]] inline constexpr uint32_t hton32(uint32_t v) noexcept { return bswap32(v); }
#endif

// --- 64-bit ---
#if MDFH_BIG_ENDIAN
[[nodiscard]] inline constexpr uint64_t ntoh64(uint64_t v) noexcept { return v; }
[[nodiscard]] inline constexpr uint64_t hton64(uint64_t v) noexcept { return v; }
#else
[[nodiscard]] inline constexpr uint64_t ntoh64(uint64_t v) noexcept { return bswap64(v); }
[[nodiscard]] inline constexpr uint64_t hton64(uint64_t v) noexcept { return bswap64(v); }
#endif

// ============================================================================
// Section 3: Unaligned buffer read/write helpers
// ============================================================================
// When parsing packed structs or raw byte buffers, we must never dereference
// an unaligned pointer: doing so is undefined behaviour on strict-alignment
// platforms (SPARC, early ARM) and causes performance penalties or faults.
//
// The solution is memcpy: the compiler recognises the pattern and generates
// an unaligned load/store instruction directly — no actual copy takes place.
//
// readBE<T>(buf)     — read T from buf in big-endian order, return host value
// writeBE<T>(buf, v) — write host value v to buf in big-endian order
//
// Supported sizes: 1, 2, 4, 8 bytes.  For any other size T, the bytes are
// copied as-is (no endian swap), suitable for char arrays / blobs.
//
// Usage example (parsing an ITCH AddOrder message):
//   const uint64_t ts = wire::readBE<uint64_t>(buf + 3);
//   const uint32_t px = wire::readBE<uint32_t>(buf + 19);
// ============================================================================

/// Read a big-endian integer of type T from an unaligned byte buffer.
/// The returned value is in host byte order.
///
/// @param buf  Pointer to the first byte of the field in the wire buffer.
/// @return     The field value in host byte order.
template<typename T>
[[nodiscard]] inline T readBE(const uint8_t* buf) noexcept
{
    static_assert(std::is_trivially_copyable_v<T>,
        "readBE<T>: T must be trivially copyable (an integer type)");

    T raw;
    std::memcpy(&raw, buf, sizeof(T));

    if constexpr (sizeof(T) == 1) {
        return raw;   // single byte: no swap
    } else if constexpr (sizeof(T) == 2) {
        // Reinterpret as uint16 for the swap, then cast back to T.
        // This works for uint16_t and any same-sized type.
        uint16_t tmp;
        std::memcpy(&tmp, buf, 2);
        tmp = ntoh16(tmp);
        T out;
        std::memcpy(&out, &tmp, 2);
        return out;
    } else if constexpr (sizeof(T) == 4) {
        uint32_t tmp;
        std::memcpy(&tmp, buf, 4);
        tmp = ntoh32(tmp);
        T out;
        std::memcpy(&out, &tmp, 4);
        return out;
    } else if constexpr (sizeof(T) == 8) {
        uint64_t tmp;
        std::memcpy(&tmp, buf, 8);
        tmp = ntoh64(tmp);
        T out;
        std::memcpy(&out, &tmp, 8);
        return out;
    } else {
        // For multi-byte non-integer types (e.g., char[N]), copy raw.
        return raw;
    }
}

/// Overload accepting const void* for compatibility with legacy code that uses
/// void* buffers (e.g., recv() output, mmap'd memory).
template<typename T>
[[nodiscard]] inline T readBE(const void* buf) noexcept
{
    return readBE<T>(static_cast<const uint8_t*>(buf));
}

/// Write host value v to buf as a big-endian integer of type T.
///
/// @param buf  Pointer to the first byte of the destination field.
/// @param val  Value in host byte order to write.
template<typename T>
inline void writeBE(uint8_t* buf, T val) noexcept
{
    static_assert(std::is_trivially_copyable_v<T>,
        "writeBE<T>: T must be trivially copyable (an integer type)");

    if constexpr (sizeof(T) == 1) {
        std::memcpy(buf, &val, 1);
    } else if constexpr (sizeof(T) == 2) {
        uint16_t tmp;
        std::memcpy(&tmp, &val, 2);
        tmp = hton16(tmp);
        std::memcpy(buf, &tmp, 2);
    } else if constexpr (sizeof(T) == 4) {
        uint32_t tmp;
        std::memcpy(&tmp, &val, 4);
        tmp = hton32(tmp);
        std::memcpy(buf, &tmp, 4);
    } else if constexpr (sizeof(T) == 8) {
        uint64_t tmp;
        std::memcpy(&tmp, &val, 8);
        tmp = hton64(tmp);
        std::memcpy(buf, &tmp, 8);
    } else {
        std::memcpy(buf, &val, sizeof(T));
    }
}

/// Overload accepting void* for compatibility with legacy code.
template<typename T>
inline void writeBE(void* buf, T val) noexcept
{
    writeBE<T>(static_cast<uint8_t*>(buf), val);
}

// ============================================================================
// Section 4: FIX Protocol Checksum
// ============================================================================
// FIX 4.x uses a simple checksum: the arithmetic sum of all bytes in the
// message (from "8=FIX..." through the final SOH before "10=") modulo 256.
// The result is formatted as a 3-digit ASCII string, e.g. "042" or "255".
//
// This checksum is intentionally weak (not a CRC) but it catches common
// transmission errors and is cheap to compute in the parser hot path.
//
// Two overloads:
//   fixChecksum(std::string) — for in-memory assembled messages
//   fixChecksum(const char*, size_t) — for raw byte buffers / recv'd data
//
// Both return uint8_t (0..255).  The caller formats it for the wire:
//   char buf[4];
//   snprintf(buf, sizeof(buf), "%03d", wire::fixChecksum(raw));
// ============================================================================

/// Compute the FIX checksum over a std::string.
/// Returns the sum of all bytes mod 256.
[[nodiscard]] inline uint8_t fixChecksum(const std::string& s) noexcept
{
    uint32_t sum = 0;
    for (unsigned char c : s) {
        sum += c;
    }
    return static_cast<uint8_t>(sum % 256u);
}

/// Compute the FIX checksum over a raw byte buffer of length `len`.
[[nodiscard]] inline uint8_t fixChecksum(const char* buf, std::size_t len) noexcept
{
    uint32_t sum = 0;
    for (std::size_t i = 0; i < len; ++i) {
        sum += static_cast<uint8_t>(buf[i]);
    }
    return static_cast<uint8_t>(sum % 256u);
}

/// Compute the FIX checksum over a uint8_t buffer.
[[nodiscard]] inline uint8_t fixChecksum(const uint8_t* buf, std::size_t len) noexcept
{
    return fixChecksum(reinterpret_cast<const char*>(buf), len);
}

// ============================================================================
// Section 5: MoldUDP64 / SoupBinTCP length prefix helpers
// ============================================================================
// NASDAQ MoldUDP64 (used for ITCH multicast) and SoupBinTCP (used for OUCH
// and Glimpse) both prefix each message with a 2-byte big-endian length.
//
// These helpers read/write those length prefixes safely.
// ============================================================================

/// Read the 2-byte big-endian MoldUDP64 / SoupBinTCP message length from the
/// start of a packet or frame.
///
/// @param frame_start  Pointer to the first byte of the length field.
/// @return             Length of the payload following the length field.
[[nodiscard]] inline uint16_t moldLength(const void* frame_start) noexcept
{
    return readBE<uint16_t>(static_cast<const uint8_t*>(frame_start));
}

/// Write a 2-byte big-endian length prefix at the start of a frame.
///
/// @param frame_start  Pointer to the first byte of the length field.
/// @param length       Payload length to write.
inline void writeMoldLength(void* frame_start, uint16_t length) noexcept
{
    writeBE<uint16_t>(static_cast<uint8_t*>(frame_start), length);
}

// ============================================================================
// Section 6: Miscellaneous protocol helpers
// ============================================================================

/// Pad a string field to exactly `N` bytes, left-justified, space-padded on
/// the right.  This is the convention used for symbol and firm fields in both
/// ITCH and OUCH.
///
/// Example:  padRight<8>("AAPL") fills buf with "AAPL    " (4 chars + 4 spaces)
///
/// @param buf  Output buffer of exactly N bytes (not null-terminated).
/// @param src  Null-terminated source string.  Truncated if longer than N.
template<std::size_t N>
inline void padRight(char (&buf)[N], const char* src) noexcept
{
    std::size_t len = 0;
    while (len < N && src[len] != '\0') { ++len; }
    std::memcpy(buf, src, len);
    if (len < N) {
        std::memset(buf + len, ' ', N - len);
    }
}

/// Pad a fixed-length char buffer (specified by pointer + size).
inline void padRight(char* buf, std::size_t buf_size, const char* src) noexcept
{
    std::size_t len = 0;
    while (len < buf_size && src[len] != '\0') { ++len; }
    std::memcpy(buf, src, len);
    if (len < buf_size) {
        std::memset(buf + len, ' ', buf_size - len);
    }
}

/// Convert an ITCH/OUCH fixed-point price to a double.
/// Wire format: price in units of $0.0001 (4 decimal places).
/// Example:  itch_price_to_double(100000) → 10.0000
[[nodiscard]] inline double itchPriceToDouble(uint32_t wire_price) noexcept
{
    return static_cast<double>(wire_price) / 10000.0;
}

/// Convert a double price to the ITCH/OUCH fixed-point wire format.
/// Rounds to the nearest integer (i.e., nearest $0.0001).
/// Note: caller must validate that price > 0 and is representable.
[[nodiscard]] inline uint32_t doubleToItchPrice(double price) noexcept
{
    return static_cast<uint32_t>(price * 10000.0 + 0.5);
}

} // namespace wire

// AGENT: done
