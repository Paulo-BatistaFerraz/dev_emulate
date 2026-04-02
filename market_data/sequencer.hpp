#pragma once
#include <cstdint>

// Gap detection and retransmit request tracking.
// MoldUDP64 delivers messages with a sequence number.
// If seq jumps, we have a gap — request retransmit from upstream.
// Holds messages in a gap buffer until sequence is contiguous.

class Sequencer {
public:
    // Returns true if msg is in-sequence and should be processed now.
    // Returns false if it's a gap-fill or future message (buffered internally).
    bool onMessage(uint64_t seq_num, const void* data, uint16_t len) noexcept;

    bool hasGap()          const noexcept { return gap_start_ > 0; }
    uint64_t gapStart()    const noexcept { return gap_start_; }
    uint64_t gapEnd()      const noexcept { return gap_end_; }
    uint64_t nextExpected() const noexcept { return next_seq_; }

private:
    uint64_t next_seq_  = 1;
    uint64_t gap_start_ = 0;
    uint64_t gap_end_   = 0;
    // TODO: out-of-order buffer for gap fills
};
