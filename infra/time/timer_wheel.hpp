#pragma once
// =============================================================================
// timer_wheel.hpp — O(1) Hashed Timing Wheel
// =============================================================================
//
// WHAT IS A TIMER WHEEL?
// ----------------------
// A timing wheel is a data structure for scheduling callbacks at future times
// with O(1) schedule, O(1) tick, and O(1) cancel (per-slot). It was invented
// by Varghese & Lauck (1987) and is the foundation of the Linux kernel's
// internal timer implementation.
//
// The key idea: time is divided into discrete "ticks" of fixed duration
// (TICK_NS = 1ms here). A circular array of SLOTS buckets is maintained.
// When scheduling a callback to fire `delay_ns` in the future:
//   target_tick = current_tick + delay_ns / TICK_NS
//   slot = target_tick % SLOTS
//   callbacks[slot].push_back(cb)
//
// When tick() is called with the current time, all slots between the last
// processed tick and the current tick are drained — all callbacks in those
// slots are invoked.
//
// WHY O(1)?
// ---------
// Standard priority queues (std::priority_queue, binary heap) give O(log N)
// for insert and O(log N) for extract-min. When you're scheduling 100k+ timers
// per second (e.g., per-order timeout for 100k open orders), O(log N) becomes
// O(log 100000) = 17 operations per timer insertion, with cache-cold heap
// traversal.
//
// The timer wheel achieves O(1) because:
//   - Insert: compute one hash (target_tick % SLOTS) and push to the vector
//   - Tick: iterate one slot at a time; each slot is processed in sequence
//   - The "hash" is just a modulo — one integer operation
//
// The trade-off: timer wheel can only schedule up to SLOTS * TICK_NS = 1024ms
// ≈ 1 second in the future with a single-level wheel. For longer delays, use
// a hierarchical timing wheel (multiple levels with different granularities),
// or fall back to a heap for the long-timeout tier.
//
// For trading systems, almost all timeouts are short:
//   - Order acknowledgement timeout: 5–50ms
//   - Stale quote detection: 100ms
//   - Heartbeat: 500ms
//   - Session keepalive: 30s (→ use a coarser wheel or heap for this one)
//
// SINGLE-LEVEL WHEEL LIMITATIONS
// --------------------------------
// With SLOTS = 1024 and TICK_NS = 1ms:
//   max_schedulable_delay = 1024ms ≈ 1 second
//
// A callback scheduled for delay > 1024ms will silently be placed in the WRONG
// slot (wrapped around). The schedule() method asserts against this in debug
// builds. For production, add a check and fall back to a min-heap for long
// timers. This is the classic "hierarchical timing wheel" extension.
//
// TICK GRANULARITY
// ----------------
// TICK_NS = 1'000'000 ns = 1ms. This is a common choice because:
//   - 1ms is fine enough for most trading system timeouts
//   - The event loop can call tick() once per ms without burning a core
//   - At 1ms ticks, the wheel's period is 1.024 seconds (1024 slots × 1ms)
//
// For sub-millisecond timeouts (rare in trading except for market-maker quote
// refresh), reduce TICK_NS to 100µs (SLOTS = 1024, period = 102.4ms).
//
// HOW TO INTEGRATE WITH THE EVENT LOOP
// -------------------------------------
//   TscClock clock;
//   TimerWheel wheel;
//
//   // Schedule: cancel an open order if not acked in 50ms
//   wheel.schedule(50'000'000, [&]() {  // 50ms
//       if (!order.acked) session.cancel(order.id);
//   });
//
//   // Event loop (spin loop on strategy thread):
//   while (running) {
//       MDMessage msg;
//       if (queue.pop(msg)) algo.onBook(msg);
//       else {
//           wheel.tick(clock.nowNs());  // fire any expired timers
//           cpu_pause();
//       }
//   }
//
// Calling tick() on every empty-queue iteration is fine — the first thing
// tick() does is check if current_tick_ has advanced, and returns early if
// no new slots are due. When no timers fire, the cost is 1 comparison + 1
// division = ~2 ns.
//
// MEMORY MODEL
// ------------
// This class uses std::vector<Callback> per slot. Each vector starts empty and
// grows on schedule(). Vectors are cleared (not destroyed) on each tick, so
// the capacity is retained across ticks. Over time, the vectors for frequently
// used slots grow to "steady-state" capacity and cause no further allocations.
//
// For a zero-allocation variant, use a fixed-size circular buffer per slot
// (e.g., std::array<Callback, MAX_PER_SLOT>) with a count. This trades
// flexibility for deterministic memory usage.
//
// NOT THREAD-SAFE: schedule() and tick() must be called from the same thread,
// or protected by a mutex. In this emulator, both are called from the strategy
// thread — no synchronisation needed.

#include <array>
#include <vector>
#include <functional>
#include <cstdint>
#include <cassert>

class TimerWheel {
public:
    // Number of buckets in the wheel. Must be a power of 2 for fast modulo.
    static constexpr std::size_t SLOTS    = 1024;

    // Time resolution of one tick in nanoseconds (1ms).
    static constexpr uint64_t    TICK_NS  = 1'000'000ULL;  // 1ms

    // Maximum schedulable delay: SLOTS * TICK_NS (1024ms = ~1 second).
    static constexpr uint64_t    MAX_DELAY_NS = SLOTS * TICK_NS;

    using Callback = std::function<void()>;

    // -------------------------------------------------------------------------
    // Construction
    // -------------------------------------------------------------------------
    TimerWheel() noexcept : current_tick_(0) {}

    // Non-copyable: callbacks may capture state by reference.
    TimerWheel(const TimerWheel&)            = delete;
    TimerWheel& operator=(const TimerWheel&) = delete;

    // -------------------------------------------------------------------------
    // schedule() — enqueue a callback to fire after delay_ns nanoseconds
    // -------------------------------------------------------------------------
    // delay_ns must be in [TICK_NS, MAX_DELAY_NS). Scheduling at delay < TICK_NS
    // is treated as "fire on next tick". Scheduling beyond MAX_DELAY_NS wraps
    // around and fires earlier than expected — assert guards against this.
    //
    // The callback is moved into the wheel's slot vector. Using std::move
    // avoids copying captured state (e.g., a lambda capturing shared_ptr).
    void schedule(uint64_t delay_ns, Callback cb) {
        assert(delay_ns < MAX_DELAY_NS &&
               "TimerWheel::schedule(): delay_ns exceeds wheel period. "
               "Use a hierarchical wheel or heap for long delays.");

        // Compute the target slot.
        // Integer division rounds down — the timer fires at or slightly after
        // the requested delay.
        const uint64_t ticks_ahead = (delay_ns + TICK_NS - 1) / TICK_NS; // round up
        const uint64_t target_tick = current_tick_ + ticks_ahead;
        const std::size_t slot = static_cast<std::size_t>(target_tick % SLOTS);

        slots_[slot].push_back(std::move(cb));
    }

    // Convenience: schedule using an absolute fire time (nanoseconds).
    // now_ns = current time from TscClock::nowNs().
    // fire_at_ns = absolute time when the callback should fire.
    // If fire_at_ns <= now_ns, fires on the very next tick.
    void scheduleAt(uint64_t fire_at_ns, uint64_t now_ns, Callback cb) {
        const uint64_t delay_ns = (fire_at_ns > now_ns)
                                  ? (fire_at_ns - now_ns)
                                  : 0ULL;
        // Clamp to one tick minimum.
        schedule(std::max(delay_ns, TICK_NS), std::move(cb));
    }

    // -------------------------------------------------------------------------
    // scheduleAfter() — backward-compatible with original stub API
    // -------------------------------------------------------------------------
    void scheduleAfter(uint64_t delay_ns, Callback cb) {
        schedule(delay_ns, std::move(cb));
    }

    // -------------------------------------------------------------------------
    // tick() — advance the wheel to now_ns and fire all due callbacks
    // -------------------------------------------------------------------------
    // Call this from the event loop on every iteration (or at fixed intervals).
    //
    // The wheel processes all slots between current_tick_ and
    // (now_ns / TICK_NS), inclusive. Each slot's callbacks are invoked in
    // insertion order, then the slot is cleared.
    //
    // If the event loop stalls for > MAX_DELAY_NS (e.g., OS scheduling jitter
    // while not using SCHED_FIFO), multiple ticks will be processed in one call.
    // This is correct behaviour — all overdue timers fire immediately.
    //
    // Cost when no timers are due: 1 division + 1 comparison = ~2 ns.
    // Cost when N timers fire: O(N) callback invocations.
    void tick(uint64_t now_ns) {
        const uint64_t target_tick = now_ns / TICK_NS;

        // Process all ticks from current_tick_ up to and including target_tick.
        while (current_tick_ <= target_tick) {
            const std::size_t slot = static_cast<std::size_t>(current_tick_ % SLOTS);

            // Fire all callbacks scheduled in this slot.
            // We iterate by index (not iterator) in case a callback
            // calls schedule() and pushes into THIS slot (re-scheduling).
            // Note: re-scheduling into the current slot fires in the same tick.
            auto& slot_vec = slots_[slot];
            for (std::size_t i = 0; i < slot_vec.size(); ++i) {
                slot_vec[i]();
            }
            // Clear the slot but keep its allocated capacity for reuse.
            slot_vec.clear();

            ++current_tick_;
        }
    }

    // -------------------------------------------------------------------------
    // Observers
    // -------------------------------------------------------------------------
    [[nodiscard]] uint64_t    currentTick()    const noexcept { return current_tick_; }
    [[nodiscard]] uint64_t    currentTimeNs()  const noexcept { return current_tick_ * TICK_NS; }

    // Returns the number of pending callbacks across ALL slots.
    // O(SLOTS) — use only for diagnostics/logging, not on the hot path.
    [[nodiscard]] std::size_t pendingCount() const noexcept {
        std::size_t total = 0;
        for (const auto& slot : slots_) total += slot.size();
        return total;
    }

private:
    // ─────────────────────────────────────────────────────────────────────────
    // Data layout
    // ─────────────────────────────────────────────────────────────────────────

    // The wheel: SLOTS buckets, each a vector of callbacks.
    // std::array<vector, 1024> = ~24 KB of vector headers (24 bytes each).
    // The actual callback storage is on the heap inside each vector,
    // growing lazily as timers are scheduled.
    std::array<std::vector<Callback>, SLOTS> slots_;

    // Current tick counter. Monotonically increasing.
    // Represents the number of TICK_NS intervals elapsed since construction.
    uint64_t current_tick_;
};

// AGENT: done
