#pragma once
// =============================================================================
// cpu_affinity.hpp — Thread-to-Core Pinning and Scheduling Priority
// =============================================================================
//
// OVERVIEW
// --------
// CPU affinity pinning is the single highest-impact latency optimisation after
// lock-free data structures. It is the act of telling the operating system:
// "this thread must run on core N and NO other core."
//
// WHY PIN THREADS?
// ----------------
// Without pinning, the OS scheduler is free to migrate a thread between cores
// at any time. Migration causes:
//
//   1. L1/L2 CACHE INVALIDATION
//      Each core has its own L1 (32–64KB) and L2 (256KB–1MB) caches. When a
//      thread migrates from core A to core B, all the data it was working on
//      is still in core A's caches. Core B must cold-miss EVERYTHING until
//      the working set migrates. This costs 50–300 ns per miss × thousands of
//      misses = potentially milliseconds of latency spike.
//
//   2. TSC DESYNC (pre-invariant TSC)
//      On older Intel CPUs, each core's timestamp counter (TSC) runs at
//      different speeds and may have different offsets. Moving a thread means
//      its time measurements are no longer consistent. On modern CPUs with
//      invariant TSC (CPUID.80000007.EDX[8] = 1), the TSC is synchronized
//      across all cores — but you still want to stay on one core for cache
//      reasons.
//
//   3. NUMA EFFECTS (multi-socket systems)
//      On 2-socket server systems (common in co-location facilities), memory
//      is partitioned: socket 0's cores access socket 0's RAM at ~80 ns, but
//      accessing socket 1's RAM from socket 0 costs ~160 ns (through the
//      QuickPath/UPI interconnect). Migrating a thread across sockets is
//      catastrophic. Pin both the thread AND the associated memory (using
//      libnuma / VirtualAllocExNuma) to the same NUMA node.
//
// HOW TO USE IN main.cpp
// ----------------------
//   // Pin feed thread to core 2 (isolated from OS tasks)
//   std::thread feed_thread([&]() {
//       setAffinity(2);
//       setHighPriority();
//       while (running) feed.process();
//   });
//
//   // Pin strategy thread to core 3
//   std::thread strategy_thread([&]() {
//       setAffinity(3);
//       setHighPriority();
//       while (running) {
//           MDMessage msg;
//           if (queue.pop(msg)) algo.onBook(msg);
//           else cpu_pause();
//       }
//   });
//
// CORE LAYOUT CONVENTIONS
// -------------------------
// On a typical trading server (e.g. Intel Xeon 8-core per socket):
//   Core 0 — OS tasks, interrupts (do NOT pin critical threads here)
//   Core 1 — NIC interrupt handling (set /proc/irq/XX/smp_affinity)
//   Core 2 — Feed parser thread (pinned)
//   Core 3 — Strategy / event loop thread (pinned)
//   Core 4 — OMS / risk thread (pinned)
//   Core 5 — Logging / flush thread (can migrate; not latency critical)
//   Core 6 — Monitoring / stats (can migrate)
//   Core 7 — spare
//
// Hyperthreading NOTE: cores 0 and 8 share one physical core (HT pairs).
// Never put two latency-critical threads on HT siblings — they compete for
// the same execution units. Use only one HT sibling per physical core, or
// disable HyperThreading in BIOS for the most deterministic latency.
//
// WINDOWS VS LINUX
// ----------------
// Windows: SetThreadAffinityMask — sets a bitmask of allowed cores.
// Linux:   pthread_setaffinity_np — sets a cpu_set_t of allowed CPUs.
// macOS:   thread_policy_set with THREAD_AFFINITY_POLICY (advisory only).
//          macOS ignores affinity hints on Apple Silicon.
//
// This header compiles cleanly on Windows (MinGW g++ / MSVC) and Linux.

#include <cstdint>
#include <thread>

#if defined(_WIN32)
    #define WIN32_LEAN_AND_MEAN
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
#else
    #include <pthread.h>
    #include <sched.h>
    #include <unistd.h>
#endif

// ─────────────────────────────────────────────────────────────────────────────
// setAffinity() — pin the calling thread to a single CPU core
// ─────────────────────────────────────────────────────────────────────────────
// cpu_id is zero-based (0 = first logical CPU).
// Returns true on success, false on failure (e.g. invalid cpu_id, or
// insufficient privileges — on Linux, SCHED_FIFO requires CAP_SYS_NICE).
//
// Call this as the first thing inside a thread's entry function, before any
// work begins, so the thread's stack and initial cache loads happen on the
// right core.
[[nodiscard]] inline bool setAffinity(int cpu_id) noexcept {
    if (cpu_id < 0) return false;

#if defined(_WIN32)
    // Windows affinity mask: bit N set = allowed to run on CPU N.
    // We set exactly one bit — the target core.
    const DWORD_PTR mask = (DWORD_PTR(1)) << cpu_id;
    const DWORD_PTR result = SetThreadAffinityMask(GetCurrentThread(), mask);
    // SetThreadAffinityMask returns the previous mask on success, 0 on failure.
    return result != 0;

#elif defined(__linux__)
    // Build a cpu_set_t with only cpu_id set.
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(cpu_id, &cpuset);
    // pthread_setaffinity_np returns 0 on success, errno on failure.
    return pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset) == 0;

#else
    // Unsupported platform — affinity not available, return false.
    (void)cpu_id;
    return false;
#endif
}

// ─────────────────────────────────────────────────────────────────────────────
// getNumCores() — logical CPU count
// ─────────────────────────────────────────────────────────────────────────────
// Returns the number of logical CPUs (hardware threads) available to the
// process. Includes HyperThreading siblings. Returns 1 if the count cannot
// be determined.
//
// Use this to validate cpu_id in setAffinity() calls:
//   if (cpu_id >= static_cast<int>(getNumCores())) { /* error */ }
[[nodiscard]] inline uint32_t getNumCores() noexcept {
    const auto n = std::thread::hardware_concurrency();
    return (n == 0) ? 1u : static_cast<uint32_t>(n);
}

// ─────────────────────────────────────────────────────────────────────────────
// getCurrentCore() — which core is the calling thread running on right now
// ─────────────────────────────────────────────────────────────────────────────
// Returns -1 if the information is unavailable (e.g. non-Linux non-Windows).
// Useful for debugging: call this after setAffinity and assert the result.
[[nodiscard]] inline int getCurrentCore() noexcept {
#if defined(_WIN32)
    // GetCurrentProcessorNumber returns the current logical processor index.
    return static_cast<int>(GetCurrentProcessorNumber());
#elif defined(__linux__)
    // sched_getcpu() returns the current CPU or -1 on error.
    return sched_getcpu();
#else
    return -1;
#endif
}

// ─────────────────────────────────────────────────────────────────────────────
// setHighPriority() — raise the thread's scheduling priority
// ─────────────────────────────────────────────────────────────────────────────
// On Linux: sets SCHED_FIFO at priority 99 (highest). Requires CAP_SYS_NICE
//   (run as root, or set the appropriate capability on the binary:
//    sudo setcap cap_sys_nice+ep ./trading_engine).
//   SCHED_FIFO threads are never preempted by the scheduler — they run until
//   they voluntarily yield or block. This eliminates scheduling jitter.
//   WARNING: a SCHED_FIFO thread that enters an infinite loop will starve all
//   other threads at lower priority, including the kernel watchdog.
//
// On Windows: sets thread priority to THREAD_PRIORITY_TIME_CRITICAL and the
//   process to REALTIME_PRIORITY_CLASS. This puts the thread in the highest
//   priority band, above all normal and elevated-priority threads. The process
//   priority class change affects ALL threads in the process — use with care.
//
// Returns true on success, false if privileges are insufficient.
[[nodiscard]] inline bool setHighPriority() noexcept {
#if defined(_WIN32)
    // Set process priority to realtime — Windows will give us preemption priority
    // over nearly all other processes.
    // Note: On Windows, "realtime" priority can starve background services.
    // Use in development/testing; in production co-location, a dedicated server
    // with no background services is typical.
    SetPriorityClass(GetCurrentProcess(), REALTIME_PRIORITY_CLASS);

    // Set this specific thread to time-critical priority within the process.
    const BOOL ok = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    return ok != FALSE;

#elif defined(__linux__)
    struct sched_param sp{};
    sp.sched_priority = 99; // Max for SCHED_FIFO (range: 1–99)
    // SCHED_FIFO: first-in first-out real-time scheduling.
    // The thread runs until it yields (sched_yield()), sleeps, or is preempted
    // by a higher-priority SCHED_FIFO thread (none exist at priority 99).
    return sched_setscheduler(0 /*calling thread*/, SCHED_FIFO, &sp) == 0;

#else
    return false;
#endif
}

// ─────────────────────────────────────────────────────────────────────────────
// pinThreadToCore() — backward-compatible alias from original stub
// ─────────────────────────────────────────────────────────────────────────────
// The original stub declared pinThreadToCore(). This alias keeps existing
// call sites compiling without changes.
[[nodiscard]] inline bool pinThreadToCore(int core_id) noexcept {
    return setAffinity(core_id);
}

// AGENT: done
