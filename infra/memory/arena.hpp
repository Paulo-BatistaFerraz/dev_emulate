#pragma once
// =============================================================================
// arena.hpp — Monotonic Bump Allocator (Header-Only)
// =============================================================================
//
// WHAT IS AN ARENA ALLOCATOR?
// ----------------------------
// An arena (also called a "region" or "bump allocator") is the simplest
// possible allocator: it maintains a single pointer into a fixed block of
// memory and "bumps" that pointer forward on each allocation. There is no
// per-object free — instead, you free the entire arena at once by resetting
// the pointer to zero.
//
// This is the correct allocator for per-tick or per-message state in a trading
// system. On every market data tick, the event loop allocates book update
// objects, order candidates, and risk check scratch space. At the end of the
// tick, ALL of that memory is freed in one reset() call — O(1) regardless of
// how many objects were allocated.
//
// WHY ARENA BEATS malloc() ON THE HOT PATH
// -----------------------------------------
// malloc() in glibc / Windows CRT is remarkably good for general code, but
// for latency-critical trading code it has fatal flaws:
//
//   1. LATENCY UNPREDICTABILITY
//      malloc() acquires an internal lock (even if not explicitly visible).
//      The "lock" may be a futex on Linux or a critical section on Windows.
//      Under contention (e.g., logging thread also calling malloc), the feed
//      thread can block for microseconds waiting for the lock. This is a
//      "tail latency" spike that trading systems cannot tolerate.
//
//   2. METADATA OVERHEAD
//      Every malloc() block has a 16–32 byte header (size, flags, canary
//      in debug). For small objects (e.g., 24-byte MDMessage), this is 50–100%
//      overhead. The arena has zero per-object overhead.
//
//   3. FRAGMENTATION COST
//      After thousands of alloc/free cycles, the heap becomes fragmented.
//      malloc() must search free lists (bin-based in glibc, best-fit in MSVCRT)
//      to find a suitable chunk. This search takes O(log N) time in the best
//      case and can touch many cold cache lines.
//
//   4. CACHE POLLUTION
//      malloc() metadata lives interleaved with your data. The allocator
//      routines touch cache lines adjacent to your data, evicting hot data.
//
// Arena allocation cost: 1 comparison + 1 add + 1 store = ~1 ns.
// malloc() average cost: 50–200 ns (cache-warm), 500–2000 ns (cache-cold).
//
// ALIGNMENT
// ---------
// C++ requires that objects are stored at addresses aligned to their type's
// alignof(T). For example:
//   - uint8_t  requires 1-byte alignment (any address)
//   - uint16_t requires 2-byte alignment (even addresses)
//   - uint32_t requires 4-byte alignment (multiples of 4)
//   - uint64_t requires 8-byte alignment (multiples of 8)
//   - __m256   requires 32-byte alignment (AVX registers)
//   - double   requires 8-byte alignment on x86 (4 on ARM)
//
// The arena aligns each allocation to the requested alignment using the
// standard "round up to next multiple of alignment" formula:
//   aligned_offset = (pos + alignment - 1) & ~(alignment - 1)
//
// This works only when alignment is a power of 2 (all standard C++ types
// have alignments that are powers of 2). The formula uses a bitmask
// ~(alignment - 1) to zero out the low bits, rounding up.
//
// TEMPLATE PARAMETER
// ------------------
// The arena size is a template parameter so the compiler knows the size at
// compile time, enabling the backing array to live directly inside the object
// (no heap allocation). This is crucial: the entire arena + its data can be
// declared as a local variable on the stack or as a member of the EventLoop.
//
// Default 1 MB is sufficient for a full order book snapshot (5 bid levels ×
// 5 ask levels × ~100 bytes each = ~1 KB), many tick-level objects, and risk
// check scratch space. Adjust via the template argument.
//
// THREAD SAFETY
// -------------
// NOT thread-safe. One arena per thread. The EventLoop uses one arena on the
// strategy thread; the feed parser uses a separate arena on the feed thread.
// Never share an arena across threads without external synchronisation.
//
// LIMITATIONS
// -----------
// Objects allocated from the arena CANNOT have destructors called on them
// (unless you call placement-delete manually). This is fine for trivially
// destructible types (MDMessage, OrderCandidate, etc.). For objects with
// non-trivial destructors, either:
//   (a) Track them manually and call destructors before reset()
//   (b) Use PoolAllocator instead (which supports proper destruction)
//
// USAGE
// -----
//   Arena<1024*1024> arena;  // 1 MB, stack-allocated
//
//   // Per-tick:
//   auto* levels = arena.allocate<BookLevel>(10);  // 10 levels
//   auto* candidate = arena.allocate<OrderCandidate>();
//   // ... use levels and candidate ...
//   arena.reset();  // free everything — O(1)
//
//   // Check remaining space before bulk allocation:
//   if (arena.bytesRemaining() < sizeof(T) * n) { /* handle overflow */ }

#include <array>
#include <cstddef>
#include <cstdint>
#include <new>        // std::launder
#include <type_traits>

template<std::size_t Size = 1024 * 1024>  // 1 MB default
class Arena {
    static_assert(Size > 0, "Arena size must be greater than zero.");

public:
    // -------------------------------------------------------------------------
    // Construction
    // -------------------------------------------------------------------------
    Arena() noexcept : pos_(0) {}

    // Non-copyable: copying a 1 MB arena is almost certainly a mistake.
    // Non-movable: pointers INTO the arena would become dangling after a move.
    Arena(const Arena&)            = delete;
    Arena& operator=(const Arena&) = delete;
    Arena(Arena&&)                 = delete;
    Arena& operator=(Arena&&)      = delete;

    // -------------------------------------------------------------------------
    // allocate<T>(n) — allocate n contiguous objects of type T
    // -------------------------------------------------------------------------
    // Returns a properly aligned pointer to n * sizeof(T) bytes, or nullptr
    // if the arena is full. No exceptions, no heap.
    //
    // The caller is responsible for constructing objects at the returned address
    // using placement new if T is non-trivial:
    //   T* p = arena.allocate<T>();
    //   new (p) T(args...);   // placement new for non-trivially constructible T
    //   // OR:
    //   T* p = arena.allocate<T>();  // for trivial T, just use it directly
    //
    // [[nodiscard]] forces the caller to use the returned pointer — dropping it
    // means the allocation happened but the memory is unreachable until reset().
    template<typename T>
    [[nodiscard]] T* allocate(std::size_t n = 1) noexcept {
        static_assert(
            !std::is_polymorphic_v<T>,
            "Arena: do not allocate polymorphic (virtual) types. "
            "Virtual dispatch requires the vtable pointer to remain valid; "
            "arena reset() will invalidate it without calling the destructor."
        );
        static_assert(
            sizeof(T) > 0,
            "Arena: cannot allocate zero-size type."
        );
        if (n == 0) return nullptr;

        // Compute the alignment requirement for T.
        // Standard alignments are always powers of 2.
        const std::size_t alignment = alignof(T);

        // Round pos_ up to the next multiple of alignment.
        // Formula: (pos + align - 1) & ~(align - 1)
        // Example: pos=5, align=8 → (5+7)&~7 = 12&~7 = 8
        const std::size_t aligned_offset = (pos_ + alignment - 1u) & ~(alignment - 1u);

        // Total bytes needed: aligned start + n objects of size sizeof(T)
        const std::size_t end = aligned_offset + sizeof(T) * n;

        // Bounds check — if we'd overflow the arena, return nullptr.
        if (end > Size) {
            return nullptr;
        }

        // Advance the bump pointer.
        pos_ = end;

        // Return a pointer to the allocated region.
        // std::launder ensures the compiler doesn't cache assumptions about
        // the contents of this memory across the lifetime of the arena.
        return std::launder(reinterpret_cast<T*>(buf_.data() + aligned_offset));
    }

    // -------------------------------------------------------------------------
    // allocateRaw() — raw byte allocation with explicit alignment
    // -------------------------------------------------------------------------
    // For cases where the type is not known at compile time (e.g. serialization
    // scratch buffers, raw log records).
    [[nodiscard]] void* allocateRaw(std::size_t bytes,
                                    std::size_t alignment = alignof(std::max_align_t)) noexcept {
        if (bytes == 0) return nullptr;
        const std::size_t aligned_offset = (pos_ + alignment - 1u) & ~(alignment - 1u);
        const std::size_t end = aligned_offset + bytes;
        if (end > Size) return nullptr;
        pos_ = end;
        return buf_.data() + aligned_offset;
    }

    // -------------------------------------------------------------------------
    // reset() — free all allocations at once, O(1)
    // -------------------------------------------------------------------------
    // This does NOT call destructors. If any allocated objects have non-trivial
    // destructors, call them manually before reset().
    void reset() noexcept {
        pos_ = 0;
    }

    // -------------------------------------------------------------------------
    // Observers
    // -------------------------------------------------------------------------
    [[nodiscard]] std::size_t bytesUsed()      const noexcept { return pos_;        }
    [[nodiscard]] std::size_t bytesRemaining() const noexcept { return Size - pos_; }
    [[nodiscard]] std::size_t capacity()       const noexcept { return Size;        }
    [[nodiscard]] bool        full()           const noexcept { return pos_ >= Size; }

    // Returns true if a pointer was allocated from this arena.
    // Useful in debug builds to verify pointer provenance.
    [[nodiscard]] bool owns(const void* ptr) const noexcept {
        const auto* p = static_cast<const uint8_t*>(ptr);
        return p >= buf_.data() && p < buf_.data() + Size;
    }

private:
    // -------------------------------------------------------------------------
    // Data layout
    // -------------------------------------------------------------------------

    // The backing storage. alignas(64) ensures the first allocation in the
    // arena starts on a cache line boundary — optimal for the first allocated
    // object regardless of its type.
    //
    // Using std::array instead of a raw C array:
    //   (a) Bounds checking in debug builds (.at() instead of [])
    //   (b) No pointer decay surprises
    //   (c) sizeof(Arena<N>) is correct: N bytes + size_t for pos_
    alignas(64) std::array<uint8_t, Size> buf_;

    // Current write position (bytes from start of buf_).
    // Invariant: 0 <= pos_ <= Size.
    std::size_t pos_;
};

// =============================================================================
// ScopedArena — RAII wrapper that calls reset() on scope exit
// =============================================================================
// Usage:
//   Arena<65536> arena;
//   {
//       ScopedArena<decltype(arena)> scoped(arena);
//       auto* p = arena.allocate<T>();
//       // ... use p ...
//   } // arena.reset() called here automatically
template<typename ArenaType>
class ScopedArena {
public:
    explicit ScopedArena(ArenaType& arena) noexcept : arena_(arena) {}
    ~ScopedArena() noexcept { arena_.reset(); }

    ScopedArena(const ScopedArena&)            = delete;
    ScopedArena& operator=(const ScopedArena&) = delete;

private:
    ArenaType& arena_;
};

// AGENT: done
