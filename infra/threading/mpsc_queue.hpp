#pragma once
// =============================================================================
// MpscQueue — Lock-Free Multi-Producer Single-Consumer Queue
// =============================================================================
//
// OVERVIEW
// --------
// The MPSC queue allows multiple producer threads to push concurrently while
// a single consumer thread pops. This is the right tool when several upstream
// components — e.g., multiple venue parsers, the alpha model thread, the OMS
// callback thread — all need to deliver messages to a single downstream loop
// (the strategy thread).
//
// Design: a singly-linked list where the "head" is the most recently pushed
// node and the "tail" is the oldest node not yet consumed. This is the classic
// Dmitry Vyukov MPSC intrusive linked-list algorithm, sometimes called the
// "non-blocking queue" or "one-producer-one-consumer trick extended to N".
//
//   head_ (atomic) ←——— most recently pushed node
//     ↓ next
//     ↓ next
//   tail_ (non-atomic) ———→ oldest unconsumed node (sentinel trick)
//
// SENTINEL NODE
// -------------
// At construction, we allocate one dummy "sentinel" node. Its data is never
// read. tail_ points at it. The invariant is:
//
//   tail_       = the node BEFORE the first real item
//   tail_->next = the first real item (or nullptr if empty)
//
// When the consumer wants to pop, it reads tail_->next. If non-null, that is
// the real item. The consumer then advances tail_ = old_tail_->next and
// deletes old_tail_ (the former sentinel). The new tail_ IS the sentinel now.
// This is the standard "pop sentinel" pattern.
//
// WHY THIS DESIGN IS SAFE FOR MPSC
// ---------------------------------
// The key insight: the head_ pointer is the only thing multiple producers
// race on. We use an atomic EXCHANGE (not CAS) to update head_:
//
//   Node* prev = head_.exchange(node, acq_rel);
//   prev->next.store(node, release);
//
// exchange() atomically writes the new node into head_ and returns the OLD
// head_. Each producer gets a unique "prev" even if two producers race —
// they each get a different previous node. The second line (prev->next.store)
// threads the new node into the list by pointing the previous last node at it.
//
// This is linearizable: from the consumer's perspective, nodes appear in the
// order their prev->next.store() completed, not the order they exchanged head_.
// In the brief window between exchange() and store(), the list is "broken" (a
// node is in head_ but its predecessor's next is still null). The consumer
// tolerates this by spinning on tail_->next until it becomes non-null — but
// in the MPSC variant used here, we don't spin: if tail_->next is null we
// return false (empty). The producer will eventually publish its node.
//
// ABA PROBLEM
// -----------
// The ABA problem occurs in CAS-based queues: a thread reads a pointer A,
// gets preempted, another thread pops and frees A, allocates a new node that
// happens to get the same address A, and the original thread's CAS succeeds
// incorrectly because it sees "A" and assumes nothing changed.
//
// This implementation is safe from ABA because:
//   1. We use exchange() on head_, not CAS. exchange() always succeeds;
//      it doesn't compare — so there's no stale-pointer comparison.
//   2. The consumer uses a non-atomic tail_ (only the consumer touches it)
//      and reads tail_->next with acquire. No CAS loop, no ABA exposure.
//   3. Memory management: we delete nodes in pop() only after we've advanced
//      tail_ past them. No node is freed while any other thread holds a
//      pointer to it (the head_ exchange gives each producer exclusive access
//      to its prev node for the store step).
//
// NOTE ON MEMORY ALLOCATION
// -------------------------
// This queue allocates one Node per push() via operator new. In the context
// of this trading emulator, MpscQueue is used for lower-frequency paths:
//   - OMS fill callbacks (< 100k/sec)
//   - Alpha signal delivery (< 10k/sec)
//   - Config reload messages (< 1/sec)
//
// It is NOT used on the market data hot path (SpscQueue handles that). The
// allocation cost (~50–100 ns) is acceptable for these paths. If you need a
// zero-alloc MPSC, use a fixed-size ring with per-producer slots and a
// consumer scan — but that requires knowing the number of producers at compile
// time and is considerably more complex.
//
// If hot-path MPSC is ever needed: use a thread-local PoolAllocator<Node> and
// pass a custom allocator to this class (future work, not needed now).
//
// THREAD SAFETY SUMMARY
// ---------------------
//   push()  — safe to call from any number of threads simultaneously
//   pop()   — MUST be called from exactly one thread (the consumer)
//   empty() — approximate; safe to call from the consumer thread only
//   ~MpscQueue() — NOT safe to call while producers are still pushing
//
// USAGE
// -----
//   MpscQueue<FillEvent> fills;
//
//   // OMS thread (and multiple venue threads) push fills:
//   fills.push(fill);
//
//   // Strategy thread drains:
//   FillEvent f;
//   while (fills.pop(f)) algo.onFill(f);

#include <atomic>
#include <cstddef>
#include <type_traits>
#include <utility>

template<typename T>
class MpscQueue {
public:
    // -------------------------------------------------------------------------
    // Node — the intrusive linked-list element
    // -------------------------------------------------------------------------
    // Declared public so external pool allocators can size Node correctly.
    // Do not use Node directly outside this class.
    struct Node {
        T data{};

        // next is atomic so the producer's store (prev->next = new_node) is
        // visible to the consumer without a separate fence.
        std::atomic<Node*> next{nullptr};

        Node() = default;

        explicit Node(T d) : data(std::move(d)) {}
    };

    // -------------------------------------------------------------------------
    // Construction / Destruction
    // -------------------------------------------------------------------------

    MpscQueue() {
        // Allocate the sentinel (dummy) node. Its data is never read.
        // The sentinel ensures tail_->next is always a valid pointer to check.
        // Without the sentinel, empty-check would require comparing head_ and
        // tail_ which are on different threads and would require synchronisation.
        Node* sentinel = new Node{};
        head_.store(sentinel, std::memory_order_relaxed);
        tail_ = sentinel;
    }

    ~MpscQueue() {
        // Drain any remaining items so we don't leak their storage.
        // After draining, head_ == tail_ == the last sentinel.
        // We must delete that final sentinel manually.
        T throwaway{};
        while (pop(throwaway)) {}
        // tail_ now IS head_ (the final sentinel). Delete it.
        delete tail_;
    }

    // Non-copyable, non-movable — we hold raw pointers.
    MpscQueue(const MpscQueue&)            = delete;
    MpscQueue& operator=(const MpscQueue&) = delete;
    MpscQueue(MpscQueue&&)                 = delete;
    MpscQueue& operator=(MpscQueue&&)      = delete;

    // -------------------------------------------------------------------------
    // push() — SAFE FOR MULTIPLE PRODUCER THREADS
    // -------------------------------------------------------------------------
    // Allocates a new node and appends it to the list.
    // The atomic exchange on head_ is the entire synchronisation point.
    // Two producers can call push() simultaneously without data races.
    void push(T val) {
        // Allocate and initialise new node outside the critical section.
        // new is safe here: each producer allocates its OWN node — no sharing.
        Node* node = new Node(std::move(val));
        // node->next is already nullptr from the constructor.

        // Atomically swing head_ to the new node, getting back the old head_.
        // acq_rel = release for store (our node is visible after this) +
        //           acquire for load (we see the old head_'s prior writes).
        Node* prev = head_.exchange(node, std::memory_order_acq_rel);

        // Link the old head_ to the new node.
        // This is the ONLY write to prev->next that will ever happen
        // (prev was the exclusive head_ before our exchange, and no other
        // thread can exchange it again — we own it now).
        // Release: ensures node's data is visible to the consumer after this.
        prev->next.store(node, std::memory_order_release);
    }

    // -------------------------------------------------------------------------
    // pop() — CONSUMER THREAD ONLY
    // -------------------------------------------------------------------------
    // Returns true and writes the value into `val` if an item was available.
    // Returns false if the queue appeared empty at the time of the call.
    //
    // The "appeared empty" caveat: if a producer is mid-push (between the
    // head_.exchange and prev->next.store), pop() will return false even though
    // an item is in-flight. The item will be available on the next pop() call.
    // This is correct behaviour for a non-blocking queue — do not assume that
    // a false return means the queue will stay empty.
    [[nodiscard]] bool pop(T& val) noexcept {
        // tail_ is our sentinel. We check what follows it.
        Node* const sentinel = tail_;

        // Acquire load: pairs with the producer's release store of next.
        // Ensures we see the node's data after the store completes.
        Node* const next = sentinel->next.load(std::memory_order_acquire);

        if (next == nullptr) {
            return false; // empty (or a push is mid-flight)
        }

        // next->data is now the oldest unconsumed item.
        // We move it out (or copy if not movable).
        val = std::move(next->data);

        // Advance tail_: the node we just read FROM (the sentinel) is now
        // consumed and can be freed. The node we read (next) becomes the new
        // sentinel. This maintains the invariant: tail_ is always the dummy.
        tail_ = next;

        // Free the old sentinel. Safe: no other thread holds a pointer to it.
        // The producers only ever access tail_ indirectly via head_->next
        // traversal — but they never dereference tail_ directly.
        delete sentinel;

        return true;
    }

    // -------------------------------------------------------------------------
    // empty() — CONSUMER THREAD ONLY (approximate)
    // -------------------------------------------------------------------------
    // Returns true if no items are visible to the consumer right now.
    // A concurrent push() may be in-flight (between exchange and store),
    // making empty() transiently true even when the queue is "logically" non-empty.
    [[nodiscard]] bool empty() const noexcept {
        return tail_->next.load(std::memory_order_acquire) == nullptr;
    }

private:
    // -------------------------------------------------------------------------
    // Data layout
    // -------------------------------------------------------------------------

    // head_ is the "producer's side" — multiple producers race on this.
    // It is atomic and cache-line separated from tail_ to avoid false sharing
    // between the producer cores writing head_ and the consumer reading tail_.
    //
    // The alignment is especially important here because on multi-socket NUMA
    // systems, false sharing across a cache line can become a coherency storm
    // if 8 producer threads are all hammering the same line.
    alignas(64) std::atomic<Node*> head_{nullptr};

    // tail_ is the "consumer's side" — only the consumer reads/writes it.
    // It is NOT atomic (no other thread touches it), so no synchronisation cost.
    // The alignas ensures it is on a separate cache line from head_.
    alignas(64) Node* tail_{nullptr};
};

// AGENT: done
