#pragma once
// =============================================================================
// busy_spin.hpp — CPU Spin-Wait Primitives
// =============================================================================
//
// PHILOSOPHY: WHY SPIN AT ALL?
// -----------------------------
// In a normal application, when a thread is waiting for work, it yields the
// CPU to the OS scheduler (via std::this_thread::yield(), a condvar wait, or
// a blocking syscall). The OS can give the CPU to another thread, saving power
// and improving fairness.
//
// In a high-frequency trading (HFT) system, yielding is forbidden on the hot
// path because:
//
//   1. OS scheduler latency: after a yield, the OS may not reschedule your
//      thread for 10 microseconds to 1 millisecond — that's 10,000–1,000,000
//      nanoseconds of added latency. A compete trading signal takes ~1 us total.
//
//   2. Context switch cost: saving and restoring 512+ bytes of register state
//      (including SSE/AVX) takes ~1–5 us. Even if the thread is rescheduled
//      quickly, the register reload costs.
//
//   3. Cache pollution: when another thread runs on "our" core during a yield,
//      it evicts our L1/L2 data. When we return, we cold-miss everything.
//
//   4. CPU frequency scaling: on cores that are "idle" (yielding), the
//      processor may downscale the frequency (C-state transitions). Getting
//      back to full frequency takes hundreds of microseconds.
//
// By spinning (busy-waiting), the thread remains on-core, keeps its registers
// and cache warm, and responds to new work in a handful of nanoseconds.
//
// THE COST OF SPINNING
// --------------------
// Plain spinning wastes power and, critically, wastes the hyper-thread
// partner's resources. On Intel CPUs with HyperThreading, two logical threads
// share one physical core's execution engine. A thread spinning with tight
// MOV/CMP/JNZ instructions takes ALL the execution slots, starving the sibling
// thread by ~30%. This can hurt the performance of other threads on the same
// physical core (like the logging or risk threads).
//
// The PAUSE instruction (x86) tells the processor: "I'm spinning; share
// the pipeline with my sibling thread." It:
//   - Gives the hyper-thread partner execution units
//   - Avoids pipeline mis-speculation from memory-order violations
//     (without PAUSE, the CPU speculatively loads the spin variable, sees the
//      old value, speculates further, and when the producer writes it the CPU
//      flushes the speculative work — ~100-cycle penalty each time)
//   - Reduces power consumption by ~50% in a spin loop
//
// On ARM (AArch64), the equivalent is the YIELD instruction.
//
// EXPONENTIAL BACKOFF
// -------------------
// Even with PAUSE, a tight spin loop generates tremendous cache coherency
// traffic: every spin iteration issues an "acquire" load, which in MESI
// protocol terms sends a "read invalidation request" across the interconnect
// every few nanoseconds. If the producer is currently writing to the monitored
// address, these requests form a thundering herd.
//
// Exponential backoff solves this: the first iteration spins once, the second
// twice, doubling up to a cap (typically 1024 PAUSE cycles). This reduces the
// coherency traffic exponentially while bounded latency degradation is only
// O(log(actual_wait_time)).
//
//   Real-world rule of thumb:
//     < 50 ns expected wait   → spin without backoff (0 PAUSE iterations)
//     50–5000 ns expected wait → spin with exponential backoff
//     > 5 us expected wait    → sleep / condvar wait
//
// HFT PATTERNS
// ------------
// Different system components use different spin strategies:
//
//   FEED THREAD (socket → ring buffer):
//     Spins on recv() with a PAUSE between iterations. Max spin = forever.
//     We NEVER yield here. This thread is pinned to its own isolated core.
//
//   STRATEGY THREAD (ring buffer drain):
//     Spins on SpscQueue::pop() with PAUSE. No backoff needed because the
//     queue fills at ~100 ns intervals (one per tick). One PAUSE per empty
//     loop iteration keeps the hyper-thread happy and latency <5 ns.
//
//   RISK / OMS THREAD:
//     Spins with backoff. Orders come in bursts; between bursts we back off
//     to reduce cache coherency traffic from the risk register atomic loads.
//
//   TIMER WHEEL THREAD:
//     Spins on a TscClock::nowNs() comparison. No backoff; the clock is read
//     every ~10 ns and a PAUSE between iterations is sufficient.
//
// WHEN NOT TO SPIN
// ----------------
// Do NOT spin on:
//   - I/O (disk, network connects) — use async or a dedicated thread
//   - Mutex contention from non-hot-path code — you'll hold the core forever
//   - Anything that depends on a third process — that process may be scheduled
//     out for an arbitrary duration
//   - Any path where the wait is bounded-but-long (> 10 us) — burn a real sleep
//
// RELATIONSHIP TO CPU AFFINITY
// -----------------------------
// Spinning is only safe when the spinning thread is pinned to a DEDICATED core
// (see cpu_affinity.hpp). If two threads share a core and both spin, neither
// makes progress. Always pair busy_spin.hpp usage with a cpu_affinity.hpp call
// in main.cpp.

#include <cstdint>
#include <functional>
#include <thread>

// ─────────────────────────────────────────────────────────────────────────────
// cpu_pause() — single PAUSE/YIELD hint to the pipeline
// ─────────────────────────────────────────────────────────────────────────────
// Inline assembly to emit the exact CPU instruction with no overhead.
// The "memory" clobber prevents the compiler from moving loads/stores across
// this call — it acts as a compiler-level memory barrier.
//
// On x86 without immintrin.h (e.g. MinGW), use inline asm directly.
// On x86 WITH immintrin.h available, _mm_pause() is equivalent.
// On ARM64, YIELD is the architectural equivalent of x86 PAUSE.
// On unknown architectures, std::this_thread::yield() is the safe fallback
// (it may have higher latency, but it's correct and portable).
inline void cpu_pause() noexcept {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
    // GCC/Clang/MinGW inline asm. "pause" compiles to F3 90 (REP NOP).
    // The "memory" clobber is a compiler fence — it prevents the compiler
    // from hoisting loop-invariant loads out of spin loops.
    __asm__ volatile("pause" ::: "memory");
#elif defined(__aarch64__) || defined(_M_ARM64)
    // ARM64 YIELD hint — equivalent of x86 PAUSE for HyperThreading partners.
    __asm__ volatile("yield" ::: "memory");
#elif defined(__arm__) || defined(_M_ARM)
    // ARM32 — there is no YIELD; use a data synchronisation barrier instead.
    // This is less efficient but correct.
    __asm__ volatile("dsb sy" ::: "memory");
#else
    // Portable fallback — may incur scheduler overhead.
    std::this_thread::yield();
#endif
}

// ─────────────────────────────────────────────────────────────────────────────
// spin_backoff() — execute `backoff` PAUSE hints, then double the count
// ─────────────────────────────────────────────────────────────────────────────
// backoff starts at 1 and doubles on each call up to a maximum of 1024.
// The caller passes backoff by reference so state persists across spin loop
// iterations.
//
// At 1024 PAUSE iterations, each call costs ~1024 × 10 ns ≈ 10 us on a
// 3 GHz x86. That is the "give up and try a real wait" threshold.
//
// Usage:
//   uint32_t backoff = 1;
//   while (!queue.pop(msg)) spin_backoff(backoff);
inline void spin_backoff(uint32_t& backoff) noexcept {
    for (uint32_t i = 0; i < backoff; ++i) {
        cpu_pause();
    }
    // Cap at 1024 to prevent spin_backoff from blocking too long. 1024 PAUSE
    // cycles is ~10 us on x86 — beyond that, a condition variable is cheaper.
    if (backoff < 1024u) {
        backoff <<= 1u; // backoff *= 2
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// spin_until() — spin until pred() returns true, with backoff
// ─────────────────────────────────────────────────────────────────────────────
// Returns true  if pred() became true within max_spins spin iterations.
// Returns false if max_spins was exhausted without pred() becoming true.
//
// max_spins is the number of CALLS to pred(), not the number of PAUSE cycles.
// With backoff, the real elapsed time can be >> max_spins * one_pause_ns.
//
// The [[nodiscard]] forces callers to handle the timeout case — dropping the
// return value is almost always a bug (infinite wait masquerading as a timeout).
//
// PREFER the template overload below if you know pred at compile time —
// the compiler can inline and elide the std::function overhead (allocation,
// indirect call). Use this overload only when pred is truly dynamic.
[[nodiscard]] inline bool spin_until(std::function<bool()> pred,
                                     uint32_t max_spins = 10'000u) noexcept {
    uint32_t backoff = 1u;
    for (uint32_t i = 0u; i < max_spins; ++i) {
        if (pred()) return true;
        spin_backoff(backoff);
    }
    return false;
}

// Template overload: zero std::function overhead. Use with lambdas.
// The compiler inlines pred() and the entire spin loop may compile to a
// tight 3-instruction loop: CMP, JNZ, PAUSE.
template<typename Pred>
[[nodiscard]] inline bool spin_until_t(Pred&& pred,
                                        uint32_t max_spins = 10'000u) noexcept {
    uint32_t backoff = 1u;
    for (uint32_t i = 0u; i < max_spins; ++i) {
        if (pred()) return true;
        spin_backoff(backoff);
    }
    return false;
}

// ─────────────────────────────────────────────────────────────────────────────
// spin_forever() — spin until pred() returns true, no timeout
// ─────────────────────────────────────────────────────────────────────────────
// Use ONLY when the condition is guaranteed to become true (e.g. waiting for
// another thread to write to a ring buffer that you KNOW will be populated).
// If pred() can stay false permanently, this loops forever. For debug builds,
// consider adding a cycle counter assertion.
inline void spin_forever(std::function<bool()> pred) noexcept {
    uint32_t backoff = 1u;
    while (!pred()) {
        spin_backoff(backoff);
    }
}

// Template overload: inlined pred, zero std::function cost. Preferred.
template<typename Pred>
inline void spin_forever_t(Pred&& pred) noexcept {
    uint32_t backoff = 1u;
    while (!pred()) {
        spin_backoff(backoff);
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// spinUntil() — backward-compatible variant from original stub
// ─────────────────────────────────────────────────────────────────────────────
// Kept for compatibility with call sites that use the original API.
// No backoff, no timeout — equivalent to spin_forever_t but without backoff.
// Avoid using this in new code; prefer spin_forever_t which adds backoff.
template<typename Pred>
inline void spinUntil(Pred&& pred) noexcept {
    while (!pred()) cpu_pause();
}

// AGENT: done
