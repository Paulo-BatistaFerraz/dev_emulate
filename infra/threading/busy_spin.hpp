#pragma once

// Spin-wait primitives for the hot path.
// Use PAUSE hint to reduce power consumption and avoid memory order violations
// on hyperthreaded cores when spinning on a shared cache line.

#if defined(__x86_64__) || defined(_M_X64)
  #include <immintrin.h>
  inline void cpu_pause() noexcept { _mm_pause(); }
#else
  inline void cpu_pause() noexcept { __asm__ volatile("yield"); }
#endif

// Spin until predicate is true, yielding the pipeline each iteration.
// Use for short waits (< ~1000 cycles). For longer waits, use condition variables.
template<typename Pred>
inline void spinUntil(Pred&& pred) noexcept {
    while (!pred()) cpu_pause();
}
