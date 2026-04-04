// market_data/sequencer.hpp
//
// Sequencer: gap detection, buffering, and retransmit request tracking
// for NASDAQ MoldUDP64-delivered ITCH streams.
//
// Overview:
//   MoldUDP64 wraps ITCH messages with a session identifier and a sequence
//   number. Sequence numbers are monotonically increasing integers starting
//   at 1. If a UDP packet is dropped, a gap appears in the sequence.
//   The Sequencer detects these gaps and:
//     1. Records them in `gaps_` for the caller to retransmit.
//     2. Fires a GapCallback so the upstream can send a retransmit request.
//     3. Buffers out-of-order messages that arrive AFTER the gap.
//     4. Flushes the buffer in sequence once the gap is filled.
//
// Usage pattern:
//   Sequencer seq(1);
//   seq.setGapCallback([&](uint64_t from, uint64_t to) {
//       // send retransmit request to upstream for [from, to]
//   });
//
//   // On each received message:
//   if (seq.onMessage(seq_num)) {
//       processMessage(data);  // in-sequence: process now
//   }
//   // If false: either buffered (gap) or duplicate (dropped)
//
//   // On retransmit fill:
//   if (seq.onRetransmit(seq_num)) {
//       // gap fully resolved — all pending messages were flushed
//   }
//
// Thread safety:
//   NOT thread-safe. Sequencer is designed for use on a single feed thread.
//   Retransmit fills must be delivered on the same thread (or caller must
//   synchronize externally).
//
// Gap resolution:
//   When a gap is detected (seq_num > expected_), messages are buffered in
//   buffer_ keyed by seq_num. When onRetransmit() fills in the missing
//   sequence numbers, tryFlushBuffer() drains the buffer in order.
//
// Design decisions:
//   - std::map<uint64_t, bool> buffer_: the bool value is unused (always true)
//     but provides a std::set-like interface while allowing future expansion
//     (e.g., storing the buffered payload).
//   - Multiple simultaneous gaps are supported (gaps_ is a vector).
//   - Duplicates are silently dropped (seq_num < expected_ → return false).

#pragma once
#include <cstdint>
#include <vector>
#include <functional>
#include <map>

// Gap: represents a contiguous range of missing sequence numbers [from, to].
// Both from and to are inclusive.
struct Gap {
    uint64_t from;  // First missing sequence number
    uint64_t to;    // Last missing sequence number (inclusive)
};

class Sequencer {
public:
    // GapCallback is fired when a gap is detected.
    // The caller should use this to request retransmission of [from, to].
    using GapCallback = std::function<void(uint64_t from, uint64_t to)>;

    // Constructor.
    // start_seq: the first expected sequence number. Typically 1 for a new
    // session, or the next expected seq after a reconnect / snapshot.
    explicit Sequencer(uint64_t start_seq = 1);

    // onMessage: process an incoming message sequence number.
    //
    // Returns:
    //   true  — message is in-sequence and should be processed immediately.
    //   false — message is out-of-order (buffered, gap detected) or a
    //           duplicate (seq_num < expected_, silently dropped).
    //
    // Side effects:
    //   - If seq_num == expected_: advances expected_, flushes buffer.
    //   - If seq_num > expected_: records gap, buffers message, fires callback.
    //   - If seq_num < expected_: no side effects (duplicate/replay).
    [[nodiscard]] bool onMessage(uint64_t seq_num) noexcept;

    // onRetransmit: process a retransmitted (gap-fill) message.
    //
    // Call this when the upstream retransmit server sends a message
    // for a sequence number that was previously in a gap.
    //
    // Returns:
    //   true  — all pending gaps have been resolved (gaps_ is empty).
    //   false — gaps remain outstanding.
    //
    // Side effects:
    //   - Buffers the retransmitted seq_num.
    //   - Calls tryFlushBuffer() to advance expected_ if possible.
    //   - Removes resolved gaps from gaps_.
    [[nodiscard]] bool onRetransmit(uint64_t seq_num) noexcept;

    // setGapCallback: register a function to be called when a gap is detected.
    // The callback receives the gap range [from, to] (inclusive).
    // Typical use: send a MoldUDP64 retransmit request to the upstream server.
    void setGapCallback(GapCallback cb) { on_gap_ = std::move(cb); }

    // pendingGaps: read-only view of outstanding gap ranges.
    // Empty if no gaps are pending.
    [[nodiscard]] const std::vector<Gap>& pendingGaps() const noexcept {
        return gaps_;
    }

    // expectedSeq: the next sequence number we expect to receive in order.
    // All sequence numbers < expectedSeq() have been delivered or buffered.
    [[nodiscard]] uint64_t expectedSeq() const noexcept { return expected_; }

    // reset: reinitialize the sequencer to a clean state.
    // Call this on session reconnect or snapshot recovery.
    void reset(uint64_t start_seq = 1) noexcept;

private:
    uint64_t expected_;               // Next in-sequence seq_num we want
    std::vector<Gap> gaps_;           // Outstanding gap ranges waiting for fills
    std::map<uint64_t, bool> buffer_; // Out-of-order messages buffered by seq_num
    GapCallback on_gap_;              // Optional callback fired on new gap

    // tryFlushBuffer: advance expected_ by consuming consecutive buffered messages.
    // Called after onMessage (in-sequence path) and after onRetransmit.
    void tryFlushBuffer() noexcept;
};

// AGENT: done
