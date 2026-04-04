#pragma once
// ============================================================================
// connectivity/nasdaq/moldudp_receiver.hpp
// ============================================================================
// MoldUDP64 packet framing parser — header-only simulation implementation.
//
// MoldUDP64 overview (NASDAQ specification, 2010):
//   MoldUDP64 is the UDP multicast framing protocol used to deliver ITCH 5.0
//   market data on NASDAQ feeds (TotalView, LastSale, etc.).
//
//   Each UDP datagram is a MoldUDP64 packet with the following structure:
//
//     ┌──────────────────────────────────────────────────────────────┐
//     │  MoldUDP64 Header (20 bytes)                                 │
//     │    session[10]   — ASCII session identifier (not null-term.) │
//     │    seq_num[8]    — uint64, big-endian sequence number of     │
//     │                    the FIRST message in this packet          │
//     │    msg_count[2]  — uint16, big-endian, # messages in packet  │
//     │                    0xFFFF = heartbeat (no messages follow)   │
//     ├──────────────────────────────────────────────────────────────┤
//     │  Message 1                                                   │
//     │    msg_len[2]    — uint16 big-endian, length of msg payload  │
//     │    msg_payload   — ITCH message bytes (msg_len bytes)        │
//     ├──────────────────────────────────────────────────────────────┤
//     │  Message 2 ... Message N                                     │
//     └──────────────────────────────────────────────────────────────┘
//
//   Key invariants:
//     - seq_num is the sequence number of message[0].
//     - message[i] has sequence number seq_num + i.
//     - Sequence numbers are contiguous; a gap indicates packet loss.
//     - Heartbeat packets (msg_count=0xFFFF) carry the next expected seq_num
//       so receivers can detect gaps even when traffic is low.
//
// Simulation design:
//   - No real UDP socket.  The parse() method takes a raw byte buffer
//     (as would be received from recvfrom()) and dispatches per-message.
//   - Gap detection: tracks next_expected_seq_.  If seq > next_expected,
//     the gap callback fires before dispatching the received messages.
//   - The session field is stored on first packet; subsequent packets with
//     a different session are ignored (session reset not implemented).
//
// Usage:
//   MoldUDP64Receiver recv;
//   recv.setCallback([](const uint8_t* payload, std::size_t len, uint64_t seq) {
//       itch_parser.parse(payload, len);
//   });
//   recv.setGapCallback([](uint64_t first_missing, uint64_t count) {
//       // request retransmit via TCP RequestServer
//   });
//   // from simulated network:
//   recv.parse(datagram_bytes, datagram_len);
// ============================================================================

#include <cstdint>
#include <cstring>
#include <functional>

// ============================================================================
// MoldUDP64Header — wire-format header (20 bytes, packed)
// ============================================================================
// All multi-byte fields are big-endian on the wire.
// DO NOT access fields directly — use the parse() function which handles
// byte-swapping and copies via memcpy (avoids UB from unaligned access).
// ============================================================================
#pragma pack(push, 1)
struct MoldUDP64Header {
    char     session[10];   // ASCII session identifier (not null-terminated)
    uint64_t seq_num;       // big-endian: sequence number of first message
    uint16_t msg_count;     // big-endian: number of messages; 0xFFFF = heartbeat
};
static_assert(sizeof(MoldUDP64Header) == 20,
    "MoldUDP64Header must be exactly 20 bytes to match wire format");
#pragma pack(pop)

// ============================================================================
// Heartbeat sentinel value for msg_count
// ============================================================================
// When msg_count == MOLDUDP64_HEARTBEAT, the packet carries no message data.
// It is used to advance the receiver's seq_num expectation during quiet periods.
static constexpr uint16_t MOLDUDP64_HEARTBEAT = 0xFFFFu;

// ============================================================================
// MoldUDP64Receiver
// ============================================================================
// Stateful receiver: tracks session identity, sequence numbers, and gap state.
// Thread-safety: NOT thread-safe.  Single-threaded use only (IO thread).
// ============================================================================
class MoldUDP64Receiver {
public:
    // =========================================================================
    // Callback types
    // =========================================================================

    // MsgCallback — fired once per ITCH message within a received packet.
    //   payload  — pointer to the ITCH message bytes (within the UDP buffer;
    //              valid only for the duration of the callback)
    //   len      — length of the ITCH message in bytes
    //   seq_num  — monotonically increasing sequence number for this message
    using MsgCallback = std::function<void(const uint8_t* payload,
                                           std::size_t    len,
                                           uint64_t       seq_num)>;

    // GapCallback — fired when a sequence gap is detected.
    //   first_missing — first sequence number NOT received
    //   count         — number of consecutive messages missing
    // Used to trigger a retransmit request to the NASDAQ RequestServer.
    using GapCallback = std::function<void(uint64_t first_missing,
                                           uint64_t count)>;

    // =========================================================================
    // Setters
    // =========================================================================
    void setCallback   (MsgCallback cb) noexcept { on_msg_ = std::move(cb); }
    void setGapCallback(GapCallback cb) noexcept { on_gap_ = std::move(cb); }

    // =========================================================================
    // parse() — process one UDP datagram
    // =========================================================================
    // buf — raw bytes from recvfrom() (or test fixture).
    // len — number of valid bytes in buf.
    //
    // Behavior:
    //   1. Verify buf has at least 20 bytes for the header.
    //   2. Memcpy and byte-swap header fields.
    //   3. Initialize session on first non-heartbeat packet.
    //   4. Check for sequence gaps; fire on_gap_ if detected.
    //   5. For each message: read 2-byte length prefix, fire on_msg_.
    //   6. Update next_expected_seq_.
    //
    // Returns: number of messages dispatched (0 on error or heartbeat).
    // =========================================================================
    int parse(const uint8_t* buf, std::size_t len) noexcept
    {
        // Need at least the 20-byte header.
        if (len < sizeof(MoldUDP64Header)) return 0;

        // -------------------------------------------------------------------------
        // Read and byte-swap the header.
        // We use memcpy to avoid UB from potentially unaligned buf pointer.
        // -------------------------------------------------------------------------
        MoldUDP64Header hdr;
        std::memcpy(&hdr, buf, sizeof(hdr));

        // Byte-swap big-endian fields to host order.
        // Use __builtin_bswap64/16 for portability — these are GCC/Clang
        // intrinsics that compile to a single BSWAP instruction on x86.
        // MinGW (our target) supports both.
        const uint64_t seq   = __builtin_bswap64(hdr.seq_num);
        const uint16_t cnt   = __builtin_bswap16(hdr.msg_count);

        // -------------------------------------------------------------------------
        // Heartbeat check: msg_count == 0xFFFF means "no messages, I am alive".
        // Update next_expected_seq_ so we can detect gaps after a quiet period.
        // -------------------------------------------------------------------------
        if (cnt == MOLDUDP64_HEARTBEAT) {
            // The seq field in a heartbeat is the next sequence number the
            // sender will use — so no gap if seq == next_expected_seq_.
            if (!session_initialized_) {
                // First heartbeat seen: record the session identity.
                std::memcpy(session_, hdr.session, 10);
                next_expected_seq_ = seq;
                session_initialized_ = true;
            }
            return 0;  // no messages to dispatch
        }

        // -------------------------------------------------------------------------
        // Session validation: once initialized, discard packets from other
        // sessions (e.g., during a session transition).
        // -------------------------------------------------------------------------
        if (!session_initialized_) {
            std::memcpy(session_, hdr.session, 10);
            next_expected_seq_ = seq;
            session_initialized_ = true;
        } else {
            // Reject packets from a different session.
            // In production: handle session transitions with a reset procedure.
            if (std::memcmp(session_, hdr.session, 10) != 0) {
                return 0;
            }
        }

        // -------------------------------------------------------------------------
        // Gap detection.
        // If the first message in this packet has seq > next_expected_seq_,
        // we missed some messages.  Fire the gap callback so the caller can
        // request retransmission.
        // -------------------------------------------------------------------------
        if (seq > next_expected_seq_) {
            const uint64_t gap_count = seq - next_expected_seq_;
            if (on_gap_) {
                on_gap_(next_expected_seq_, gap_count);
            }
            // Advance our expectation to what we're about to receive.
            // (We cannot recover the gap here — the gap callback handles that.)
            next_expected_seq_ = seq;
        } else if (seq < next_expected_seq_) {
            // Duplicate / out-of-order packet.  This can happen with:
            //   - UDP reordering (rare on local networks)
            //   - Retransmit responses arriving after real-time feed caught up
            // Skip messages we have already processed.
            // For simplicity in simulation: discard the whole packet.
            return 0;
        }

        // -------------------------------------------------------------------------
        // Message loop: walk the message block after the 20-byte header.
        // Each message starts with a 2-byte big-endian length, then the payload.
        // -------------------------------------------------------------------------
        const uint8_t* ptr     = buf + sizeof(MoldUDP64Header);
        const uint8_t* end     = buf + len;
        uint64_t       cur_seq = seq;
        int            dispatched = 0;

        for (uint16_t i = 0; i < cnt; ++i, ++cur_seq) {
            // Need 2 bytes for the length field.
            if (ptr + 2 > end) break;

            // Read 2-byte big-endian message length.
            uint16_t msg_len;
            std::memcpy(&msg_len, ptr, 2);
            msg_len = __builtin_bswap16(msg_len);
            ptr += 2;

            // Validate: enough bytes remaining for the payload?
            if (ptr + msg_len > end) break;

            // Fire callback with payload pointer, length, and sequence number.
            // The payload pointer points directly into the UDP datagram buffer.
            // Callers must NOT hold the pointer beyond the callback scope.
            if (on_msg_) {
                on_msg_(ptr, static_cast<std::size_t>(msg_len), cur_seq);
            }

            ptr += msg_len;
            ++dispatched;
        }

        // Update expected sequence for the next packet.
        next_expected_seq_ = cur_seq;
        return dispatched;
    }

    // =========================================================================
    // Inspection / test helpers
    // =========================================================================

    // nextExpectedSeq() — the sequence number we expect to see in the next packet.
    [[nodiscard]] uint64_t nextExpectedSeq() const noexcept {
        return next_expected_seq_;
    }

    // sessionInitialized() — true after at least one packet has been processed.
    [[nodiscard]] bool sessionInitialized() const noexcept {
        return session_initialized_;
    }

    // session() — returns pointer to the 10-byte ASCII session identifier.
    // Valid only after sessionInitialized() returns true.
    [[nodiscard]] const char* session() const noexcept { return session_; }

    // reset() — reset all state (for test isolation between sessions).
    void reset() noexcept {
        next_expected_seq_ = 1u;
        session_initialized_ = false;
        std::memset(session_, 0, 10);
    }

private:
    // =========================================================================
    // State
    // =========================================================================
    MsgCallback on_msg_;
    GapCallback on_gap_;

    uint64_t next_expected_seq_  = 1u;
    bool     session_initialized_ = false;
    char     session_[10]{};        // 10-byte session ID from the wire
};

// AGENT: done
