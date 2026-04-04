#pragma once
// =============================================================================
// strategy/signal.hpp
// =============================================================================
// Defines the Signal value type and the SignalHistory ring buffer used by
// AlphaModel to track recent signal state.
//
// Design notes:
//   - Signal is a lean value type (24 bytes).  It is computed fresh each tick
//     and passed by value — no heap allocation, no virtual dispatch.
//   - SignalType encodes direction AND urgency in a single enum so the
//     execution algo can quickly branch on urgency without a separate field.
//   - SignalHistory<N> is a fixed-size ring buffer templated on capacity N.
//     Default N=8 covers ~40ms of signal history at 5ms ticks.  It lives
//     entirely on the stack — zero dynamic allocation.
//   - The entire header is noexcept-clean so it can be freely used in the
//     hot path (market-data receive thread).
//
// Relationship to the rest of the system:
//
//   MDMessage  ──►  AlphaModel::onBook()
//                      │
//                      ▼
//                   Signal  ──►  SignalHistory  (ring buffer inside AlphaModel)
//                      │
//                      ▼
//               EventLoop::onSignal(double alpha)
//                      │
//                      ▼
//               IExecutionAlgo::onSignal(double alpha)
//
// The Signal struct is NOT passed to IExecutionAlgo::onSignal — the interface
// there takes a raw double alpha.  Signal is an internal AlphaModel type used
// to reason about direction, confidence, and history before collapsing to a
// scalar.
// =============================================================================

#include <cstdint>
#include <array>
#include <algorithm>   // std::min

// ---------------------------------------------------------------------------
// SignalType
// ---------------------------------------------------------------------------
// Encodes both direction and urgency:
//   None       – no signal; algo should stay flat or hold position
//   BuyAlpha   – buy signal from momentum or mean-reversion analysis;
//                normal urgency, work the order
//   SellAlpha  – sell signal, normal urgency
//   Neutral    – market is sideways; alpha model has no view
//   UrgentBuy  – take liquidity NOW; spread is tight and price is moving
//   UrgentSell – same on the sell side
//
// Urgency distinction matters for execution:
//   Normal signals → TWAP/VWAP passively works the order
//   Urgent signals → Sniper takes full liquidity immediately
//
// Values are explicit uint8_t so the enum can be stored in compact structs
// and transmitted over the wire if needed.
enum class SignalType : uint8_t {
    None       = 0,   // no view
    BuyAlpha   = 1,   // buy: momentum up, normal urgency
    SellAlpha  = 2,   // sell: momentum down, normal urgency
    Neutral    = 3,   // flat: alpha below threshold
    UrgentBuy  = 4,   // buy: spread compressed + momentum up → take liquidity
    UrgentSell = 5    // sell: spread compressed + momentum down → take liquidity
};

// ---------------------------------------------------------------------------
// Signal
// ---------------------------------------------------------------------------
// A single signal observation.  24 bytes; trivially copyable.
//
// Fields:
//   type     – direction + urgency (see SignalType above)
//   strength – confidence in [0.0, 1.0].  AlphaModel scales this as:
//                strength = |momentum| / momentum_threshold
//              clamped to [0, 1].  Execution algo uses strength to size
//              the slice: aggressive algo might send strength * total_qty.
//   symbol   – which instrument this signal applies to (uint32 hash of ticker)
//   ts_ns    – nanosecond timestamp of the market event that triggered this
//              signal.  Used for latency accounting and signal staleness checks.
//
// Helper predicates (all noexcept, all [[nodiscard]]):
//   isBuy()  – true for BuyAlpha or UrgentBuy
//   isSell() – true for SellAlpha or UrgentSell
//   isNone() – true if no signal (type == None or Neutral)
//
// Note: isNone() returns false for Neutral.  Neutral has semantic meaning
// ("model computed, concluded flat") vs None ("model did not fire").
// If you want "no actionable signal" use !isBuy() && !isSell().
struct Signal {
    SignalType type     = SignalType::None;  // direction + urgency
    double     strength = 0.0;              // [0.0, 1.0] — confidence / size hint
    uint32_t   symbol   = 0;               // instrument id
    uint64_t   ts_ns    = 0;               // event timestamp in nanoseconds

    // -----------------------------------------------------------------------
    // Direction predicates
    // -----------------------------------------------------------------------

    /// Returns true if the signal calls for buying.
    /// Covers both normal and urgent buy signals.
    [[nodiscard]] bool isBuy() const noexcept {
        return type == SignalType::BuyAlpha || type == SignalType::UrgentBuy;
    }

    /// Returns true if the signal calls for selling.
    [[nodiscard]] bool isSell() const noexcept {
        return type == SignalType::SellAlpha || type == SignalType::UrgentSell;
    }

    /// Returns true if the signal type is None (model did not fire).
    /// NOTE: Neutral is NOT considered None here — use !isBuy() && !isSell()
    /// to test "no actionable direction".
    [[nodiscard]] bool isNone() const noexcept {
        return type == SignalType::None;
    }

    /// Returns true if this is an urgent signal (should be acted on immediately,
    /// bypassing normal TWAP/VWAP slicing).
    [[nodiscard]] bool isUrgent() const noexcept {
        return type == SignalType::UrgentBuy || type == SignalType::UrgentSell;
    }

    /// Returns the signed strength: positive for buy, negative for sell.
    /// Useful when converting to a scalar alpha for the execution interface.
    /// Returns 0.0 for None/Neutral.
    [[nodiscard]] double signedStrength() const noexcept {
        if (isBuy())  return  strength;
        if (isSell()) return -strength;
        return 0.0;
    }

    // -----------------------------------------------------------------------
    // Validity check
    // -----------------------------------------------------------------------

    /// Returns true if this signal was generated with valid parameters.
    /// strength must be in [0, 1] and ts_ns must be non-zero.
    [[nodiscard]] bool isValid() const noexcept {
        return strength >= 0.0 && strength <= 1.0 && ts_ns > 0;
    }
};

// ---------------------------------------------------------------------------
// SignalHistory<N>
// ---------------------------------------------------------------------------
// Fixed-capacity ring buffer of the most recent N signals.
// Used by AlphaModel to:
//   1. Detect signal persistence (same direction multiple ticks in a row →
//      increase confidence).
//   2. Detect signal reversal (direction flip → reduce position / hedge).
//   3. Compute a rolling average strength for size scaling.
//
// Template parameter N defaults to 8.  At a 5ms tick rate this covers 40ms
// of history, which is enough to distinguish a genuine momentum signal from
// a single noisy tick.
//
// Layout: circular array + write head `pos_`.  No dynamic allocation.
// Thread safety: NOT thread-safe.  All access must be from the same thread
// (the market-data receive thread owns AlphaModel).
//
// Access semantics:
//   push(s)   – write s at the current head, advance head
//   latest()  – most recently pushed signal
//   at(i)     – i-th most recent signal (at(0) == latest())
//   size()    – number of valid entries (saturates at N after N pushes)
template<std::size_t N = 8>
class SignalHistory {
public:
    // -----------------------------------------------------------------------
    // Mutators
    // -----------------------------------------------------------------------

    /// Push a new signal into the ring buffer.
    /// Overwrites the oldest entry once the buffer is full.
    void push(Signal s) noexcept {
        buf_[pos_ % N] = s;
        ++pos_;
    }

    // -----------------------------------------------------------------------
    // Accessors
    // -----------------------------------------------------------------------

    /// Returns the most recently pushed signal.
    /// Precondition: size() > 0.  Undefined if buffer is empty.
    [[nodiscard]] const Signal& latest() const noexcept {
        return buf_[(pos_ - 1) % N];
    }

    /// Returns the number of valid entries (0 before any push, saturates at N).
    [[nodiscard]] std::size_t size() const noexcept {
        return std::min(pos_, N);
    }

    /// Returns the i-th most recent signal (0 = most recent).
    /// Precondition: i < size().  Accessing beyond size() returns a stale
    /// entry from a previous cycle — callers must guard with size() check.
    [[nodiscard]] const Signal& at(std::size_t i) const noexcept {
        return buf_[(pos_ - 1 - i) % N];
    }

    /// Returns true if the buffer has any entries.
    [[nodiscard]] bool empty() const noexcept { return pos_ == 0; }

    /// Returns true if the buffer has been filled to capacity at least once.
    [[nodiscard]] bool full() const noexcept { return pos_ >= N; }

    /// Resets the buffer to the empty state (all entries zeroed).
    /// Useful when resetting state after a session disconnect.
    void reset() noexcept {
        buf_ = {};
        pos_ = 0;
    }

    // -----------------------------------------------------------------------
    // Aggregate helpers
    // -----------------------------------------------------------------------

    /// Returns the number of consecutive buy signals at the head of the buffer.
    /// Used by AlphaModel to measure signal persistence.
    [[nodiscard]] std::size_t consecutiveBuys() const noexcept {
        std::size_t count = 0;
        const std::size_t n = size();
        for (std::size_t i = 0; i < n; ++i) {
            if (at(i).isBuy()) ++count;
            else               break;
        }
        return count;
    }

    /// Returns the number of consecutive sell signals at the head of the buffer.
    [[nodiscard]] std::size_t consecutiveSells() const noexcept {
        std::size_t count = 0;
        const std::size_t n = size();
        for (std::size_t i = 0; i < n; ++i) {
            if (at(i).isSell()) ++count;
            else                break;
        }
        return count;
    }

    /// Returns the rolling average strength of the last `window` signals.
    /// window is clamped to size().
    [[nodiscard]] double avgStrength(std::size_t window = N) const noexcept {
        const std::size_t n = std::min(window, size());
        if (n == 0) return 0.0;
        double sum = 0.0;
        for (std::size_t i = 0; i < n; ++i) {
            sum += at(i).strength;
        }
        return sum / static_cast<double>(n);
    }

    /// Returns +1 if the dominant direction in the last `window` signals is
    /// buy, -1 if sell, 0 if flat or buffer empty.
    [[nodiscard]] int dominantDirection(std::size_t window = N) const noexcept {
        const std::size_t n = std::min(window, size());
        int score = 0;
        for (std::size_t i = 0; i < n; ++i) {
            const Signal& s = at(i);
            if      (s.isBuy())  ++score;
            else if (s.isSell()) --score;
        }
        if      (score > 0) return  1;
        else if (score < 0) return -1;
        return 0;
    }

private:
    // Fixed-size array avoids heap allocation; default-init to all-zero Signal.
    std::array<Signal, N> buf_{};
    // Write cursor — total pushes ever (not capped at N).
    // This allows distinguishing "buffer empty" (pos_==0) from "position 0 in
    // a full buffer" (pos_%N==0 but pos_>0).
    std::size_t pos_ = 0;
};

// AGENT: done
