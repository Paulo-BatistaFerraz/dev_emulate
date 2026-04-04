#pragma once
// =============================================================================
// risk/kill_switch.hpp
// =============================================================================
//
// Hard stop for all outbound order flow.
//
// WHAT IS A KILL SWITCH?
// ----------------------
// The kill switch is the last line of defense in an electronic trading system.
// When armed, it unconditionally prevents any order from reaching the exchange.
// No position limit, no notional check, no rate limit — just a flat "NO."
//
// Typical arm triggers:
//   - DrawdownCheck: cumulative losses exceed a threshold
//   - External signal: ops team triggers via a REST API / CLI
//   - Feed loss: market data goes dark (can't price risk)
//   - Connectivity issue: exchange gateway goes down
//   - Manual panic: "something looks wrong, stop everything"
//
// DISARM POLICY
// -------------
// The kill switch can ONLY be disarmed by an explicit operator action.
// It is NOT automatically disarmed when the triggering condition clears.
//
// Rationale:
//   If DrawdownCheck triggered the switch because we lost $500k in 30 seconds,
//   the correct response is NOT "OK the loss stopped, let's resume trading."
//   The correct response is: "Why did we lose $500k? Is the strategy broken?
//   Is there a data feed error? Is there a bug in the code?"
//
//   An automatic reset could result in the same bug immediately triggering
//   again the moment trading resumes. Manual reset forces human review.
//
// THREAD SAFETY
// -------------
// arm(), disarm(), and isArmed() are all lock-free atomic operations.
//
// arm() uses memory_order_release: ensures all prior memory writes are
//   visible before the armed flag becomes visible to other threads.
//   This guarantees that any state written before arm() (e.g., recording
//   the loss amount that triggered the switch) is visible to threads that
//   observe isArmed() == true.
//
// disarm() uses memory_order_release: symmetric — ensures operator state
//   changes before the armed=false becomes visible.
//
// isArmed() uses memory_order_acquire: pairs with the release in arm/disarm.
//   Ensures we see all memory writes that happened before the flag change.
//
// arm_count_ and armed_at_ns_ are NOT atomic — they're diagnostic fields
// updated only in arm(), which is not called on the hot path. In production
// you'd make these atomic too for rigorous thread safety. Here, the risk
// thread owns arm() calls and the audit thread reads these fields.
//
// USAGE
// -----
//   // Arm from any thread (e.g., risk check):
//   g_kill_switch.arm();
//
//   // Check on the order send hot path:
//   if (g_kill_switch.isArmed()) { // reject order, don't send }
//
//   // Disarm after human review (ops console, not automated):
//   g_kill_switch.disarm();
//
//   // Post-incident audit:
//   printf("Kill switch fired %u times, last at %llu ns\n",
//          g_kill_switch.armCount(), g_kill_switch.armedAtNs());
//
// =============================================================================

#include <atomic>
#include <cstdint>
#include <chrono>

class KillSwitch {
public:
    // -------------------------------------------------------------------------
    // arm()
    //
    // Arms the kill switch. From this point forward, isArmed() returns true
    // and KillSwitchCheck returns HardStop for every order.
    //
    // Records the timestamp and increments the arm counter for audit purposes.
    //
    // Thread safe: uses memory_order_release.
    // Idempotent: calling arm() when already armed is harmless (just updates
    //   armed_at_ns_ and increments arm_count_).
    //
    // Callers: DrawdownCheck, external ops signal handler, manual CLI tool.
    // -------------------------------------------------------------------------
    void arm() noexcept {
        // Record timestamp before setting the flag.
        // This ensures the timestamp is always <= the time isArmed() first returns true.
        armed_at_ns_ = static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());

        // Increment arm counter (diagnostic — not safety critical)
        arm_count_++;

        // Set the flag last — this is the "gate" that isArmed() checks.
        // Release semantics ensure armed_at_ns_ and arm_count_ writes are
        // visible to any thread that sees armed_ == true.
        armed_.store(true, std::memory_order_release);
    }

    // -------------------------------------------------------------------------
    // disarm()
    //
    // Disarms the kill switch. Should only be called by an operator after
    // reviewing the incident that triggered the arm.
    //
    // NOT called automatically. NOT called from risk checks.
    // Called from: ops console, CLI tool, administrative REST endpoint.
    //
    // Thread safe: uses memory_order_release.
    // -------------------------------------------------------------------------
    void disarm() noexcept {
        armed_.store(false, std::memory_order_release);
    }

    // -------------------------------------------------------------------------
    // isArmed()
    //
    // Returns true if the kill switch is currently armed.
    // This is called on the hot path (every order send) — must be as fast
    // as possible.
    //
    // Acquire semantics: ensures we see all memory writes that preceded the
    // most recent arm() / disarm() call.
    //
    // Branch prediction note: in normal operation, this returns false almost
    // always. The branch predictor will learn this and the check costs ~1ns.
    // Once the switch is armed, we're not sending orders anyway, so latency
    // of the armed=true path doesn't matter.
    //
    // [[nodiscard]]: caller MUST check the return value.
    //   Not checking isArmed() is likely a bug — the whole point is to gate
    //   order sends on this flag.
    // -------------------------------------------------------------------------
    [[nodiscard]] bool isArmed() const noexcept {
        return armed_.load(std::memory_order_acquire);
    }

    // -------------------------------------------------------------------------
    // armedAtNs()
    //
    // Returns the steady_clock timestamp (nanoseconds since epoch) when
    // arm() was last called. Returns 0 if never armed.
    //
    // Used for post-incident analysis:
    //   "The kill switch fired at 14:32:07.483221936 — what was the market
    //    doing at that moment? What was our last fill? What triggered it?"
    //
    // steady_clock is used (not system_clock) because:
    //   - It's monotonically increasing — not affected by NTP adjustments.
    //   - Suitable for measuring elapsed time and ordering events.
    //   - For human-readable timestamps, you'd correlate with system_clock offset.
    // -------------------------------------------------------------------------
    [[nodiscard]] uint64_t armedAtNs() const noexcept { return armed_at_ns_; }

    // -------------------------------------------------------------------------
    // armCount()
    //
    // Returns how many times arm() has been called in the lifetime of this
    // KillSwitch instance.
    //
    // In production, arm_count_ > 1 is alarming — it means the switch fired,
    // was disarmed, and fired again. This suggests a recurring problem that
    // wasn't properly resolved before resuming trading.
    //
    // Used in post-incident reporting and compliance audit trails.
    // -------------------------------------------------------------------------
    [[nodiscard]] uint32_t armCount() const noexcept { return arm_count_; }

private:
    // -------------------------------------------------------------------------
    // armed_: The actual gate flag.
    //
    // std::atomic<bool> guarantees:
    //   - Load and store are individually atomic (no torn reads)
    //   - Memory ordering can be specified per-operation
    //   - On x86, all atomics are naturally strongly ordered, but we
    //     still specify the ordering explicitly for portability to ARM/POWER
    //     where memory ordering is more relaxed.
    //
    // Initialized to false (not armed).
    // -------------------------------------------------------------------------
    std::atomic<bool> armed_{false};

    // -------------------------------------------------------------------------
    // armed_at_ns_: Timestamp of last arm() call (nanoseconds, steady_clock).
    //
    // NOT atomic — updated only in arm(), which should have exclusive write
    // access in a well-structured system (single risk thread). In production,
    // make this atomic<uint64_t> if multiple threads can call arm().
    //
    // Initialized to 0 (never armed).
    // -------------------------------------------------------------------------
    uint64_t armed_at_ns_ = 0;

    // -------------------------------------------------------------------------
    // arm_count_: Number of times arm() has been called.
    //
    // NOT atomic — same reasoning as armed_at_ns_.
    // uint32_t supports up to ~4 billion arm events, which is more than
    // sufficient for any trading session (or lifetime of the system).
    //
    // Initialized to 0.
    // -------------------------------------------------------------------------
    uint32_t arm_count_ = 0;
};

// =============================================================================
// Global instance
// =============================================================================
//
// A single global KillSwitch for the process.
//
// This is the "nuclear option" — arming it stops ALL order flow regardless
// of which strategy, instrument, or account triggered the condition.
//
// Design note on using a global:
//   In a more sophisticated system, you'd have per-strategy kill switches
//   in addition to the global one. This allows:
//   - Stopping a misbehaving strategy without halting the whole firm.
//   - Routing authority: ops can kill individual books without a full halt.
//
//   For this emulator, a single global switch is sufficient.
//   The DrawdownCheck and external signal handlers reference g_kill_switch.
//
// Usage: #include "risk/kill_switch.hpp" then call g_kill_switch.arm() etc.
// =============================================================================
inline KillSwitch g_kill_switch;

// AGENT: done
