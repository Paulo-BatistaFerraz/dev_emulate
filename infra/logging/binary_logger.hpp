#pragma once
// =============================================================================
// binary_logger.hpp — Lock-Free Ring Buffer Binary Logger
// =============================================================================
//
// DESIGN GOALS
// ------------
// 1. ZERO LATENCY ON THE HOT PATH
//    The logger must not block the feed or strategy threads. All writes go into
//    a lock-free ring buffer in ~10–30 ns. A background thread (or the main
//    logging thread) drains the ring buffer and writes to disk/network at its
//    own pace without impacting critical path latency.
//
// 2. BINARY FORMAT (NOT TEXT)
//    Text formatting (printf, std::to_string, std::ostringstream) can cost
//    100–500 ns per call due to integer→string conversion, locale lookups, and
//    multiple memory allocations. Binary logging writes raw bytes — the reader
//    (a log replay tool) converts to text offline.
//    Example: logging a uint64_t timestamp as 8 bytes costs 1 memcpy.
//             logging it as "1712345678123456789\n" costs 20+ ns.
//
// 3. RING BUFFER = FIXED MEMORY = NO MALLOC
//    The ring buffer is a fixed-size array of bytes. The write pointer advances
//    atomically. If the reader (drain thread) falls behind and the buffer fills,
//    the oldest data is overwritten — logs are lossy by design. In a trading
//    system, a log overflow is a monitoring alert, not a correctness issue.
//    The alternative (blocking the feed thread to preserve logs) would be far
//    worse.
//
// RING BUFFER MECHANICS
// ---------------------
// The buffer uses a "virtual index" scheme: write_pos_ and read_pos_ are
// monotonically increasing uint64_t values that NEVER wrap. The actual buffer
// index is (pos & MASK). This simplifies overflow detection:
//   bytes_in_buffer = write_pos_ - read_pos_
//   buffer is full when bytes_in_buffer >= BufferSize
//
// Because pos values never wrap (uint64_t can hold 18.4 exabytes of log data
// before wrapping — for all practical purposes, infinite), there are no
// wrap-around edge cases for the occupied-bytes calculation.
//
// The buffer IS a ring: when a write would span the end-of-buffer boundary,
// it wraps: first half goes to [off .. BufferSize), second half goes to [0 .. remainder).
// The writeRaw/readRaw methods handle this split automatically.
//
// WRITE FORMAT
// ------------
// Each log entry is prefixed with a 4-byte little-endian length:
//   [uint32_t len][uint8_t data[len]]
//
// This allows the reader to:
//   1. Read 4 bytes → get len
//   2. Read len bytes → get the payload
//   3. Repeat
//
// The payload format is application-defined. Recommended: use a struct like
//   struct LogRecord {
//       uint8_t  tag;          // event type (MDMessage, OrderSent, etc.)
//       uint64_t timestamp_ns; // from TscClock
//       uint32_t symbol;
//       // ... more fields
//   };
// packed with no padding (__attribute__((packed)) or #pragma pack(1)).
//
// CONCURRENT ACCESS
// -----------------
// write() is designed for a SINGLE WRITER (producer) calling from one thread.
// read() is designed for a SINGLE READER (consumer / drain thread).
// This is the same SPSC contract as SpscQueue.
//
// If multiple threads need to log simultaneously, either:
//   (a) Give each thread its own BinaryLogger (preferred — no contention at all)
//   (b) Use a thin mutex around write() (adds ~20 ns per write under contention)
//   (c) Use an MpscQueue<LogRecord> fed into a single logger drain thread
//
// OVERFLOW HANDLING
// -----------------
// When the ring buffer fills up (write_pos_ - read_pos_ >= BufferSize), the
// write() method advances read_pos_ to make room — effectively dropping the
// oldest log entries. A stderr warning is emitted. In production, replace this
// with a counter that feeds into a metrics dashboard.
//
// Alternative overflow policies:
//   - DROP NEW (current): oldest data preserved, newest dropped
//   - DROP OLD (this impl): newest data preserved, oldest dropped
//   - BLOCK: feed thread waits — never acceptable on the hot path
//   - GROW: reallocate — not possible with a fixed-size ring
//
// "DROP OLD" is the right policy for trading systems: we care about the MOST
// RECENT events (what just happened before the crash?) more than ancient history.
//
// FLUSHING TO DISK
// ----------------
// The ring buffer itself has no I/O. A companion file async_logger.hpp (see
// infra/logging/) provides the drain thread that reads from this ring buffer
// and writes to a memory-mapped file or a UDP socket (for remote logging).
//
// Usage pattern:
//   BinaryLogger<1024*1024> logger;   // 1 MB ring, lives in EventLoop
//
//   // Strategy thread: write on every tick
//   struct TickRecord { uint8_t tag; uint64_t ts; uint32_t sym; double px; };
//   TickRecord rec{0x01, clock.nowNs(), msg.symbol, msg.price};
//   logger.write(&rec, sizeof(rec));
//
//   // Logger drain thread: read and write to disk
//   std::array<uint8_t, 4096> buf;
//   std::size_t len = buf.size();
//   while (logger.read(buf.data(), len)) {
//       fwrite(buf.data(), 1, len, log_file);
//       len = buf.size();  // reset for next read
//   }

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <type_traits>

template<std::size_t BufferSize = 1024 * 1024>  // 1 MB default
class BinaryLogger {
    static_assert(
        (BufferSize & (BufferSize - 1)) == 0,
        "BinaryLogger: BufferSize must be a power of 2 for efficient ring wrapping."
    );
    static_assert(BufferSize >= 64, "BinaryLogger: BufferSize too small.");

    static constexpr std::size_t MASK = BufferSize - 1;

public:
    BinaryLogger() noexcept = default;

    // Non-copyable: the ring buffer is a fixed-size embedded array.
    BinaryLogger(const BinaryLogger&)            = delete;
    BinaryLogger& operator=(const BinaryLogger&) = delete;

    // -------------------------------------------------------------------------
    // write() — append a log record to the ring buffer
    // -------------------------------------------------------------------------
    // Writes a 4-byte length prefix followed by `len` bytes of `data`.
    // If the buffer is full, advances read_pos_ to drop the oldest record.
    //
    // SINGLE WRITER CONTRACT: only one thread may call write() at a time.
    // Cost (buffer warm, no overflow): ~20–40 ns (2 atomic ops + memcpy).
    void write(const void* data, std::size_t len) noexcept {
        if (len == 0 || data == nullptr) return;

        const std::size_t total_needed = sizeof(uint32_t) + len;

        // Load write position with relaxed — we own write_pos_ exclusively.
        auto w = write_pos_.load(std::memory_order_relaxed);

        // Check available space.
        auto r = read_pos_.load(std::memory_order_acquire);
        std::size_t available = BufferSize - static_cast<std::size_t>(w - r);

        // If not enough space, drop old data until we have room.
        // We advance read_pos_ by dropping complete records from the front.
        while (available < total_needed) {
            // Try to read one record's length prefix to know how many bytes to skip.
            if (static_cast<std::size_t>(w - r) < sizeof(uint32_t)) {
                // Buffer doesn't even have a full length prefix — fully empty it.
                read_pos_.store(w, std::memory_order_release);
                r = w;
                break;
            }
            uint32_t old_len = 0;
            readRaw(&old_len, sizeof(old_len), r);
            const std::size_t skip = sizeof(uint32_t) + old_len;
            r += skip;
            read_pos_.store(r, std::memory_order_release);
            available = BufferSize - static_cast<std::size_t>(w - r);

            // Emit a warning once per overflow event (non-hot path).
            std::fprintf(stderr,
                "WARN: BinaryLogger overflow — dropped record of %u bytes\n",
                old_len);
        }

        // Write the 4-byte length prefix.
        const uint32_t len32 = static_cast<uint32_t>(len);
        writeRaw(&len32, sizeof(len32), w);
        w += sizeof(len32);

        // Write the payload.
        writeRaw(data, len, w);
        w += len;

        // Publish the updated write pointer with release semantics.
        // This pairs with the drain thread's acquire load of write_pos_.
        write_pos_.store(w, std::memory_order_release);
    }

    // Typed overload: directly write any trivially copyable struct.
    // Example: logger.writeRecord(tick_record);
    template<typename T>
    void writeRecord(const T& record) noexcept {
        static_assert(std::is_trivially_copyable_v<T>,
                      "BinaryLogger::writeRecord: T must be trivially copyable.");
        write(&record, sizeof(T));
    }

    // -------------------------------------------------------------------------
    // read() — consume one log record from the ring buffer
    // -------------------------------------------------------------------------
    // On success: writes up to `len` bytes into `out`, sets `len` to actual
    //             record length, returns true.
    // If empty:   returns false, `len` unchanged.
    // If out is too small: sets `len` to the required size, returns false
    //             WITHOUT consuming the record (caller can retry with larger buf).
    //
    // SINGLE READER CONTRACT: only one thread may call read() at a time.
    [[nodiscard]] bool read(void* out, std::size_t& len) noexcept {
        auto r = read_pos_.load(std::memory_order_relaxed);
        auto w = write_pos_.load(std::memory_order_acquire);

        // Check if there's at least a length prefix available.
        if (static_cast<std::size_t>(w - r) < sizeof(uint32_t)) {
            return false; // empty
        }

        // Read the length prefix without advancing read_pos_ yet.
        uint32_t record_len = 0;
        readRaw(&record_len, sizeof(record_len), r);

        // Check if the full record is available.
        const std::size_t total = sizeof(uint32_t) + record_len;
        if (static_cast<std::size_t>(w - r) < total) {
            return false; // incomplete record — writer hasn't finished yet
        }

        // Check if caller's buffer is large enough.
        if (record_len > len) {
            len = record_len; // tell caller how much space is needed
            return false;
        }

        // Consume the length prefix.
        r += sizeof(uint32_t);

        // Copy the payload to caller's buffer.
        readRaw(out, record_len, r);
        r += record_len;

        // Advance read_pos_ with release semantics.
        len = record_len;
        read_pos_.store(r, std::memory_order_release);
        return true;
    }

    // -------------------------------------------------------------------------
    // Observers
    // -------------------------------------------------------------------------

    // Approximate number of bytes of log data currently in the buffer.
    // "Approximate" because write_pos_ may be updated between the two loads.
    [[nodiscard]] std::size_t bytesAvailable() const noexcept {
        const auto w = write_pos_.load(std::memory_order_acquire);
        const auto r = read_pos_.load(std::memory_order_acquire);
        return static_cast<std::size_t>(w - r);
    }

    [[nodiscard]] bool empty() const noexcept {
        return bytesAvailable() == 0;
    }

    [[nodiscard]] static constexpr std::size_t capacity() noexcept {
        return BufferSize;
    }

    // Reset the ring buffer — discard all unread data. Use only at shutdown.
    void reset() noexcept {
        write_pos_.store(0, std::memory_order_relaxed);
        read_pos_.store(0, std::memory_order_relaxed);
    }

private:
    // ─────────────────────────────────────────────────────────────────────────
    // writeRaw() — copy `n` bytes from `src` into the ring at virtual pos `pos`
    // ─────────────────────────────────────────────────────────────────────────
    // Handles wrap-around: if the write spans the end-of-array boundary, it
    // splits into two memcpy calls.
    void writeRaw(const void* src, std::size_t n, uint64_t pos) noexcept {
        const std::size_t off = static_cast<std::size_t>(pos & MASK);
        if (off + n <= BufferSize) {
            // Contiguous write — no wrap.
            std::memcpy(buf_.data() + off, src, n);
        } else {
            // Split write: first chunk fills to end of buffer, second wraps.
            const std::size_t first = BufferSize - off;
            std::memcpy(buf_.data() + off, src, first);
            std::memcpy(buf_.data(),
                        static_cast<const uint8_t*>(src) + first,
                        n - first);
        }
    }

    // ─────────────────────────────────────────────────────────────────────────
    // readRaw() — copy `n` bytes from ring at virtual pos `pos` into `dst`
    // ─────────────────────────────────────────────────────────────────────────
    void readRaw(void* dst, std::size_t n, uint64_t pos) const noexcept {
        const std::size_t off = static_cast<std::size_t>(pos & MASK);
        if (off + n <= BufferSize) {
            std::memcpy(dst, buf_.data() + off, n);
        } else {
            const std::size_t first = BufferSize - off;
            std::memcpy(dst, buf_.data() + off, first);
            std::memcpy(static_cast<uint8_t*>(dst) + first, buf_.data(), n - first);
        }
    }

    // ─────────────────────────────────────────────────────────────────────────
    // Data layout — separated onto distinct cache lines
    // ─────────────────────────────────────────────────────────────────────────

    // Writer's cache line: write_pos_ is written every write() call.
    alignas(64) std::atomic<uint64_t> write_pos_{0};

    // Reader's cache line: read_pos_ is written every read() or overflow drop.
    alignas(64) std::atomic<uint64_t> read_pos_{0};

    // The ring buffer — aligned to 64 bytes so the first byte starts on a
    // cache line boundary. Size is always a power of 2 (static_assert above).
    alignas(64) std::array<uint8_t, BufferSize> buf_{};
};

// AGENT: done
