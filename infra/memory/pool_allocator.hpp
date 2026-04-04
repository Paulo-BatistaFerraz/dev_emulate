#pragma once
// =============================================================================
// pool_allocator.hpp — Fixed-Size Slab Allocator with Free List
// =============================================================================
//
// OVERVIEW
// --------
// PoolAllocator pre-allocates a fixed number of slots of sizeof(T) bytes at
// construction. On allocate(), it pops a slot from a singly-linked free list
// in O(1). On deallocate(), it pushes the slot back in O(1). No heap
// involvement after construction.
//
// This is the correct allocator for objects that:
//   - Are allocated and freed at high frequency
//   - Have a known maximum concurrent count
//   - Are always the same size
//
// Typical uses in this trading emulator:
//   - Order objects (peak live orders: ~100–1000 per instrument)
//   - MDMessage copies for async delivery
//   - MpscQueue::Node (if replacing dynamic allocation with pool)
//   - RiskCheck scratch objects
//
// HOW THE FREE LIST WORKS
// -----------------------
// At construction, all PoolSize slots are linked into a singly-linked list:
//   slot[0].next → slot[1].next → ... → slot[N-1].next → nullptr
//   free_  = &slot[0]
//
// On allocate():
//   Take the head of the free list: ptr = free_; free_ = free_->next
//   Return ptr, reinterpreted as T*
//   The slot is now "owned" by the caller; free_->next is overwritten
//   by the object being constructed there (that's fine — the union trick).
//
// On deallocate(T* p):
//   Reinterpret p as a Slot*; set p->next = free_; free_ = p.
//   The slot is back on the free list.
//
// THE UNION TRICK
// ---------------
// Each slot is declared as a union:
//   union Slot { T obj; Slot* next; };
//
// When the slot is FREE,  the `next` member is valid (part of the free list).
// When the slot is IN USE, the `obj` member is valid (a live T object).
// They occupy the same bytes — the union is as large as the larger member.
//
// The sizeof(T) >= sizeof(void*) static_assert enforces that T is large
// enough to hold a pointer (8 bytes on 64-bit), so the free list pointer
// fits in the slot without extra space.
//
// ALIGNMENT
// ---------
// The slot array uses alignas(alignof(T)) to ensure every slot is correctly
// aligned for type T. Without this, reinterpret_cast<T*>(slot) would be
// undefined behaviour on architectures that require strict alignment.
//
// THREAD SAFETY
// -------------
// NOT thread-safe. Use one pool per thread, or surround allocate/deallocate
// with a mutex on non-hot paths. The strategy thread has its own pool;
// the feed thread has its own pool. They do not share.
//
// If thread-safe pooling is needed (e.g., MpscQueue node pool shared across
// producer threads), use an atomic free list (lock-free LIFO stack) instead.
// See: https://preshing.com/20130605/the-worlds-simplest-lock-free-hash-table/
//
// CAPACITY EXHAUSTION
// -------------------
// When all PoolSize slots are in use, allocate() returns nullptr. The caller
// MUST check for nullptr and handle it gracefully. In production, this should
// trigger an alert — running out of pool slots means your pool is undersized.
// Recommended: add a saturating counter and emit a metric every N milliseconds.
//
// USAGE
// -----
//   PoolAllocator<Order, 1024> order_pool;
//
//   // Allocate a slot:
//   Order* o = order_pool.allocate();
//   if (!o) { /* pool exhausted — log and handle */ return; }
//   new (o) Order(params...);   // placement new to construct in-place
//
//   // Deallocate (after object is done):
//   o->~Order();                // explicitly call destructor if non-trivial
//   order_pool.deallocate(o);
//
// NOTE on placement new: if T is trivially constructible (POD), you can skip
// placement new and just assign the members. For non-trivial T, always call
// placement new after allocate() and the destructor before deallocate().

#include <cstddef>
#include <cassert>
#include <type_traits>

template<typename T, std::size_t PoolSize = 1024>
class PoolAllocator {
    // -------------------------------------------------------------------------
    // Compile-time invariants
    // -------------------------------------------------------------------------
    static_assert(PoolSize > 0, "PoolAllocator: PoolSize must be > 0.");
    static_assert(
        sizeof(T) >= sizeof(void*),
        "PoolAllocator: sizeof(T) must be >= sizeof(void*) for the free-list "
        "pointer to fit inside the slot. Increase T's size or add padding."
    );

    // -------------------------------------------------------------------------
    // Slot — the fundamental unit of storage
    // -------------------------------------------------------------------------
    // The union gives us dual-use memory:
    //   When free:   `next` is a valid pointer to the next free slot.
    //   When in use: `obj`  is a valid T (placed there by the caller via
    //                placement new, or by direct member assignment for PODs).
    //
    // IMPORTANT: do NOT access `obj` on a free slot or `next` on an in-use
    // slot. There is no tag bit distinguishing them — it is the caller's
    // responsibility to track ownership.
    union Slot {
        T     obj;   // live object storage (when allocated)
        Slot* next;  // free list link    (when free)

        // default constructor/destructor are deleted because the union's
        // lifetime is managed explicitly by PoolAllocator.
        Slot() noexcept {}
        ~Slot() noexcept {}
    };

public:
    // -------------------------------------------------------------------------
    // Construction
    // -------------------------------------------------------------------------
    // Link all slots into a free list at construction.
    // This is the ONLY time we touch more than one slot — O(N) but done once.
    PoolAllocator() noexcept : in_use_(0) {
        // Link: slot[i].next → &slot[i+1]
        for (std::size_t i = 0; i < PoolSize - 1; ++i) {
            slots_[i].next = &slots_[i + 1];
        }
        // Last slot's next is null — end of free list.
        slots_[PoolSize - 1].next = nullptr;

        // free_ points to the head of the free list (slot[0]).
        free_ = &slots_[0];
    }

    ~PoolAllocator() noexcept {
        // We do NOT call destructors on in-use objects here.
        // The caller is responsible for returning all objects before the pool
        // is destroyed. In debug builds, assert that the pool is fully returned.
        assert(in_use_ == 0 &&
               "PoolAllocator destroyed with objects still in use. "
               "Memory leak: call deallocate() for all outstanding allocations "
               "before the pool goes out of scope.");
    }

    // Non-copyable, non-movable — the free list contains pointers into `slots_`.
    // Copying or moving would invalidate all those pointers.
    PoolAllocator(const PoolAllocator&)            = delete;
    PoolAllocator& operator=(const PoolAllocator&) = delete;
    PoolAllocator(PoolAllocator&&)                 = delete;
    PoolAllocator& operator=(PoolAllocator&&)      = delete;

    // -------------------------------------------------------------------------
    // allocate() — pop a slot from the free list
    // -------------------------------------------------------------------------
    // Returns a pointer to PoolSize bytes of uninitialized storage suitable
    // for an object of type T. Returns nullptr if no slots remain.
    //
    // After allocate(), the caller must construct T in-place:
    //   T* p = pool.allocate();
    //   if (p) new (p) T(args);
    [[nodiscard]] T* allocate() noexcept {
        if (!free_) return nullptr;           // pool exhausted

        Slot* s = free_;
        free_   = s->next;                    // advance free list head
        ++in_use_;

        // Return the slot as a T*. The T object is NOT yet constructed here —
        // that is the caller's job (placement new or direct member init).
        return reinterpret_cast<T*>(s);
    }

    // -------------------------------------------------------------------------
    // deallocate() — push a slot back onto the free list
    // -------------------------------------------------------------------------
    // The caller MUST have called the destructor manually BEFORE deallocating:
    //   p->~T();
    //   pool.deallocate(p);
    //
    // For trivially destructible types (most trading structs), the destructor
    // call is a no-op and the compiler elides it.
    //
    // Passing a pointer not obtained from this pool is undefined behaviour.
    void deallocate(T* p) noexcept {
        assert(p != nullptr && "PoolAllocator::deallocate() called with nullptr.");
        assert(in_use_ > 0  && "PoolAllocator::deallocate() called with no live objects.");

        // Reinterpret as Slot* to access the `next` field.
        Slot* s = reinterpret_cast<Slot*>(p);

        // Push onto free list.
        s->next = free_;
        free_   = s;
        --in_use_;
    }

    // -------------------------------------------------------------------------
    // Observers
    // -------------------------------------------------------------------------
    [[nodiscard]] std::size_t inUse()     const noexcept { return in_use_;             }
    [[nodiscard]] std::size_t available() const noexcept { return PoolSize - in_use_;  }
    [[nodiscard]] std::size_t capacity()  const noexcept { return PoolSize;            }
    [[nodiscard]] bool        full()      const noexcept { return free_ == nullptr;    }
    [[nodiscard]] bool        empty()     const noexcept { return in_use_ == 0;        }

    // Returns true if ptr was allocated from this pool.
    // O(1): checks pointer bounds within slots_ array.
    [[nodiscard]] bool owns(const T* ptr) const noexcept {
        const auto* p = reinterpret_cast<const Slot*>(ptr);
        return p >= slots_ && p < slots_ + PoolSize;
    }

private:
    // -------------------------------------------------------------------------
    // Data layout
    // -------------------------------------------------------------------------

    // The slab: PoolSize slots, each the size of max(sizeof(T), sizeof(Slot*)).
    // alignas(alignof(T)) ensures all slots are aligned to T's requirement.
    // The `Slot` union itself has alignof = max(alignof(T), alignof(Slot*)).
    alignas(alignof(T)) Slot slots_[PoolSize];

    // Head of the free list. null when pool is fully in use.
    Slot* free_;

    // Number of currently allocated (live) objects. Purely for diagnostics.
    std::size_t in_use_;
};

// AGENT: done
