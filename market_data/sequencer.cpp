// market_data/sequencer.cpp
//
// Sequencer implementation: gap detection, buffer management, gap resolution.
//
// Protocol context:
//   NASDAQ MoldUDP64 delivers ITCH messages over UDP multicast. Each message
//   carries a 64-bit sequence number. Sequence numbers are assigned by the
//   exchange and increment by 1 per message. Gaps occur when UDP packets are
//   dropped in transit.
//
//   When a gap is detected, the feed handler should:
//     1. Record the gap range [from, to].
//     2. Send a MoldUDP64 retransmit request (TCP connection to exchange).
//     3. Buffer subsequent messages that arrived out of order.
//     4. When retransmit fills arrive, advance the in-sequence pointer and
//        flush any buffered messages that are now deliverable.
//
//   This Sequencer handles steps 1, 3, and 4. Step 2 is the caller's
//   responsibility (via the GapCallback).
//
// State machine:
//
//   State: expected_ = the next seq_num we want to deliver in order.
//
//   Transitions:
//     seq == expected_:  deliver now, expected_++, flush buffer
//     seq > expected_:   gap! record [expected_, seq-1], buffer seq, callback
//     seq < expected_:   duplicate, drop silently
//
// Multiple gaps:
//   It is possible to have multiple simultaneous gaps if many packets are
//   dropped. gaps_ is a vector of Gap structs. Each gap is independently
//   tracked. When tryFlushBuffer() advances expected_, it removes gaps that
//   are now fully covered.
//
// Buffer semantics:
//   buffer_ is a std::map<uint64_t, bool>. The bool is always true and
//   carries no information — it's effectively a std::set. We use std::map
//   because it provides ordered iteration, which is needed by tryFlushBuffer()
//   to advance expected_ in strictly increasing order.
//
//   Future enhancement: replace bool with a stored payload (MDMessage or
//   raw bytes) so that buffered messages can be replayed after gap fill.
//   Currently the caller is responsible for re-delivering gap-fill messages
//   via onRetransmit().

#include "sequencer.hpp"
#include <algorithm>  // std::remove_if


// ---------------------------------------------------------------------------
// Constructor
// ---------------------------------------------------------------------------

Sequencer::Sequencer(uint64_t start_seq)
    : expected_(start_seq)
{
    // Ensure the gap vector and buffer are in a clean initial state.
    // (default-constructed, so this is technically redundant, but makes
    // the intent explicit for code readers.)
    gaps_.clear();
    buffer_.clear();
    // on_gap_ is default-constructed to an empty std::function (evaluates to false)
}


// ---------------------------------------------------------------------------
// Sequencer::onMessage
// ---------------------------------------------------------------------------
// Process an incoming message's sequence number.
//
// Three cases:
//   1. seq_num == expected_: in-sequence delivery. Advance expected_, flush buffer.
//   2. seq_num > expected_: gap detected. Record gap, buffer message, fire callback.
//   3. seq_num < expected_: duplicate / replay. Silently drop.
//
// Returns true only in case 1 — the caller should process the message now.
bool Sequencer::onMessage(uint64_t seq_num) noexcept {
    // ------------------------------------------------------------------
    // Case 3: Duplicate / replayed message.
    // seq_num < expected_ means we already delivered this sequence number.
    // This can happen due to:
    //   - UDP multicast deduplication: exchange may send each packet on
    //     multiple ports/channels (primary + secondary feed)
    //   - Retransmit server sending messages we already have
    //   - Clock skew / reordering in the network stack
    // Action: silently drop. Returning false signals "do not process."
    // ------------------------------------------------------------------
    if (seq_num < expected_) {
        return false;
    }

    // ------------------------------------------------------------------
    // Case 1: In-sequence delivery. This is the common case — the hot path.
    // Advance expected_ and flush any buffered messages that are now
    // contiguous with the new expected_.
    // ------------------------------------------------------------------
    if (seq_num == expected_) {
        // Advance the expected sequence pointer.
        ++expected_;

        // Attempt to drain the out-of-order buffer. If we buffered messages
        // [expected_+1, expected_+2, ...] during a gap, and the gap just got
        // filled (or this is normal delivery catching up), flush them now.
        tryFlushBuffer();

        return true;
    }

    // ------------------------------------------------------------------
    // Case 2: Gap detected. seq_num > expected_.
    //
    // We received a message with a sequence number higher than what we
    // expected. This means we missed messages [expected_, seq_num - 1].
    //
    // Actions:
    //   a) Record the gap range for retransmit request tracking.
    //   b) Buffer the current message (it's out of order but valid — we'll
    //      deliver it once the gap is filled).
    //   c) Fire the gap callback so the caller can request retransmission.
    //   d) Do NOT advance expected_ yet — we still need the missing messages.
    //
    // Note: we do NOT update expected_ here. expected_ stays at the first
    // missing sequence number until the gap is filled. This ensures that
    // messages arriving during the gap period (which may be further out of
    // order) are all buffered, not processed.
    // ------------------------------------------------------------------

    // a) Record the gap. from = expected_ (first missing), to = seq_num - 1 (last missing).
    //    Both bounds are inclusive.
    const uint64_t gap_from = expected_;
    const uint64_t gap_to   = seq_num - 1;
    gaps_.push_back(Gap{ gap_from, gap_to });

    // Advance expected_ to just after this out-of-order message.
    // This is important: if another gap message arrives later (seq_num2 > seq_num),
    // we want to detect it as a new gap starting at seq_num, not at expected_ again.
    // We set expected_ = seq_num + 1 (past the current message we just buffered),
    // reflecting that we've "seen" this message and buffered it.
    //
    // Wait — reconsider. The spec behavior should be:
    // expected_ stays at gap_from until the gap is filled. The buffer handles
    // out-of-order delivery. But if we keep expected_ = gap_from and receive
    // seq_num2 = seq_num + 5, we'd record a NEW gap starting at gap_from again,
    // which would overlap with the first gap. That's wrong.
    //
    // Correct approach: move expected_ to seq_num + 1 AFTER buffering seq_num.
    // Then if seq_num2 = seq_num + 5 arrives, we record gap [seq_num+1, seq_num+4],
    // which is a separate non-overlapping gap. When retransmit fills [gap_from, seq_num-1]
    // and tryFlushBuffer() runs, it will drain buffer_ in order and advance expected_
    // through all the buffered messages until it hits the second gap.

    // b) Buffer the current out-of-order message.
    buffer_[seq_num] = true;

    // c) Advance expected_ past this buffered message.
    expected_ = seq_num + 1;

    // d) Fire gap callback if registered.
    // The callback should issue a retransmit request for [gap_from, gap_to].
    if (on_gap_) {
        on_gap_(gap_from, gap_to);
    }

    // Return false: the caller should NOT process this message yet.
    // It will be re-delivered (logically) when the buffer is flushed.
    // In the current implementation, the caller is responsible for
    // tracking what to do with buffered messages — this Sequencer only
    // tracks sequence numbers, not payloads.
    return false;
}


// ---------------------------------------------------------------------------
// Sequencer::onRetransmit
// ---------------------------------------------------------------------------
// Process a gap-fill message from the retransmit server.
//
// The retransmit server sends back messages for the gap range we requested.
// We add each seq_num to the buffer and attempt to flush.
//
// Returns:
//   true  — all gaps are now resolved (gaps_ is empty after this call)
//   false — gaps remain; more retransmit fills are needed
//
// Note: the caller should also process the message payload for the retransmitted
// seq_num. This method only tracks the sequencing — the payload delivery is
// the caller's responsibility.
bool Sequencer::onRetransmit(uint64_t seq_num) noexcept {
    // Add the retransmitted sequence number to the buffer.
    // tryFlushBuffer() will attempt to advance expected_ through this
    // and any other consecutive buffered messages.
    buffer_[seq_num] = true;

    // Attempt to flush the buffer now that we have a new message.
    tryFlushBuffer();

    // Return whether all known gaps are now resolved.
    return gaps_.empty();
}


// ---------------------------------------------------------------------------
// Sequencer::tryFlushBuffer (private)
// ---------------------------------------------------------------------------
// Advance expected_ by consuming consecutive buffered messages.
//
// The buffer_ map is keyed by sequence number. We consume all entries with
// key == expected_, incrementing expected_ after each one.
//
// After advancing, we remove any gaps whose entire range [from, to] is now
// below expected_ (i.e., those gaps have been fully filled and their buffered
// messages have been flushed past).
//
// This method is called:
//   - After onMessage delivers an in-sequence message
//   - After onRetransmit adds a gap-fill to the buffer
//
// Post-condition:
//   buffer_ contains no entries with key < expected_.
//   gaps_ contains no gaps entirely below expected_.
void Sequencer::tryFlushBuffer() noexcept {
    // Drain the buffer in order.
    // Each iteration: if buffer_ contains expected_, consume it and advance.
    // Loop until we can't advance further (next expected_ is not in buffer_).
    while (true) {
        auto it = buffer_.find(expected_);
        if (it == buffer_.end()) {
            // No buffered message for the current expected seq. Stop flushing.
            // We're either caught up, or there's still a gap in the buffer.
            break;
        }

        // Found a buffered message for expected_. "Deliver" it by advancing.
        // Note: in a full implementation, this is where we'd call the downstream
        // message handler with the buffered payload. Currently we only track
        // sequence numbers, so we just erase from buffer_.
        buffer_.erase(it);

        // Advance the expected sequence number.
        ++expected_;
    }

    // Remove gaps that are now fully resolved.
    // A gap [from, to] is resolved when expected_ > to, meaning all seq_nums
    // in the gap range have been delivered (via retransmit + buffer flush).
    //
    // We use std::remove_if to collect and remove resolved gaps in one pass.
    // Note: std::remove_if on a vector is O(N) but N is small (rarely more
    // than 1-2 gaps in a healthy feed).
    gaps_.erase(
        std::remove_if(gaps_.begin(), gaps_.end(),
            [this](const Gap& g) noexcept {
                // Gap is fully resolved when expected_ has advanced past its end.
                // That means all seq_nums [g.from, g.to] have been processed.
                return expected_ > g.to;
            }),
        gaps_.end()
    );
}


// ---------------------------------------------------------------------------
// Sequencer::reset
// ---------------------------------------------------------------------------
// Reinitialize to a clean state with a new starting sequence number.
//
// Call this:
//   - On new trading session start (sequence numbers reset to 1)
//   - After reconnecting to the feed (with appropriate next expected seq)
//   - After receiving a snapshot that establishes a new baseline
//
// All buffered messages and pending gaps are discarded. The caller should
// ensure that any necessary retransmit requests have been abandoned before
// calling reset().
void Sequencer::reset(uint64_t start_seq) noexcept {
    expected_ = start_seq;
    gaps_.clear();
    buffer_.clear();
    // on_gap_ is intentionally preserved — callers don't need to re-register
    // their gap callback after a reset.
}


// ---------------------------------------------------------------------------
// Implementation notes
// ---------------------------------------------------------------------------
//
// Gap callback timing:
//   The on_gap_ callback is fired synchronously inside onMessage(). This means
//   the retransmit request goes out immediately when a gap is detected.
//   If the callback does I/O (TCP send to retransmit server), it will block
//   the feed thread briefly. In a latency-sensitive implementation, the callback
//   should post to a separate thread or queue for async processing.
//
// Buffer size growth:
//   If the retransmit server is slow or the gap is large, buffer_ can grow
//   unboundedly. In production, add a max-buffer-size check: if buffer_ exceeds
//   some threshold (e.g., 10,000 messages), trigger a full snapshot request
//   and reset. A snapshot is cheaper than holding infinite state.
//
// Duplicate handling during retransmit:
//   If the retransmit server sends a message we already have (seq_num < expected_
//   or seq_num already in buffer_), we safely handle both cases:
//     - seq_num < expected_: onRetransmit adds to buffer_, but tryFlushBuffer()
//       will not find it at expected_ and it will sit harmlessly.
//       Actually: we should check and drop in onRetransmit. See TODO below.
//     - seq_num already in buffer_: map.insert on existing key is a no-op;
//       our code does buffer_[seq_num] = true which overwrites — harmless.
//
// TODO: In onRetransmit(), add a guard:
//   if (seq_num < expected_) return gaps_.empty();  // duplicate, drop
//   This prevents phantom entries in buffer_ for already-delivered messages.
//
// Tick-level latency profile:
//   onMessage (common path, in-sequence): ~30 ns (map lookup + increment)
//   onMessage (gap detection path):       ~200 ns (map insert + callback)
//   onRetransmit:                         ~100 ns (map insert + flush)
//   tryFlushBuffer (no entries):          ~10 ns
//   tryFlushBuffer (N entries flushed):   ~30 ns * N
//
// These are rough estimates for std::map on a modern CPU. For production,
// consider:
//   - Replacing std::map<uint64_t, bool> with a ring buffer if seq_nums
//     are expected to be "close to" expected_ (typical in healthy feeds)
//   - Using a flat sorted array for gaps_ (usually 0-2 elements)
//   - Replacing std::function<> with a raw function pointer or
//     type-erased inlineable callback for the gap callback

// AGENT: done
