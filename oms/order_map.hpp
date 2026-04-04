#pragma once
// ============================================================================
// oms/order_map.hpp
// ============================================================================
//
// OrderMap — the OMS's live order book.
//
// A flat hash map from ClOrdId (uint64_t) to IOrder* (raw pointer).
// This is the central lookup structure for the entire OMS. Every execution
// report that arrives from the exchange carries our ClOrdId (FIX tag 11),
// and we use it to find the order object in O(1).
//
// DESIGN DECISIONS
// ----------------
//
// Why raw pointers?
//   IOrder objects are allocated on a PoolAllocator (see infra/memory/)
//   for deterministic, no-heap-fragmentation memory. Raw pointers avoid the
//   overhead of shared_ptr reference counting on the hot path. Lifetime is
//   managed by the OMS: orders are inserted on submit, removed on terminal
//   state via OMS::removeTerminal().
//
// Why std::unordered_map?
//   - O(1) average lookup, insert, erase.
//   - ClOrdId is uint64_t — the default hash is the identity function on
//     most implementations, which is optimal for dense sequential IDs.
//   - Alternative: a flat open-addressing hash map (e.g., robin_hood::unordered_map)
//     would give better cache locality and faster iteration. This is a valid
//     upgrade if profiling shows OrderMap is a bottleneck.
//   - Alternative: a sorted array + binary search would give better worst-case
//     behaviour if the hash degrades, but O(log n) insert/erase.
//
// Why not a fixed-size array indexed by ClOrdId?
//   - ClOrdId values may not be dense (if generated from timestamps or
//     cryptographic tokens). A direct-index array wastes memory for sparse IDs.
//   - However, if the OMS generates sequential IDs starting at 1 (as ours does),
//     a dense array with capacity = max_open_orders is strictly better.
//     Consider this as a future optimisation.
//
// THREAD SAFETY
// -------------
// OrderMap is NOT thread-safe. It is intended for use from a single thread
// (the OMS's strategy event loop). Do not call insert/find/remove from
// multiple threads concurrently.
//
// EXPECTED SIZE
// -------------
// In a typical equity trading strategy, the number of live orders at any one
// time is small (< 100). The map will have a handful of entries. std::unordered_map
// is more than sufficient. Memory is not a concern at this scale.
//
// ============================================================================

#include <unordered_map>
#include <cstdint>
#include <cstddef>
#include <functional>   // std::function for forEach
#include "../interfaces/i_order.hpp"

// ============================================================================
// OrderMap
// ============================================================================
class OrderMap {
public:
    // -------------------------------------------------------------------------
    // insert() — add an order to the map.
    //
    // id    : the ClOrdId, assigned by the OMS before calling submit().
    //         Must be unique. If a duplicate id is inserted, the previous entry
    //         is overwritten (std::unordered_map::operator[] semantics).
    //         In production, ensure ClOrdId uniqueness in the OMS's id generator.
    //
    // order : raw pointer to the IOrder object. Must not be nullptr.
    //         The order's ClOrdId (order->id()) should equal the id parameter;
    //         the map does not enforce this invariant.
    //
    // Called by OMS::submit() after risk checks pass, before execute().
    // -------------------------------------------------------------------------
    void insert(ClOrdId id, IOrder* order) {
        map_[id] = order;
    }

    // -------------------------------------------------------------------------
    // find() — look up an order by ClOrdId.
    //
    // Returns a raw pointer to the IOrder, or nullptr if not found.
    //
    // This is the hot-path method. Called on every inbound execution report.
    // noexcept: std::unordered_map::find() does not throw for non-throwing
    // comparators and hashers (which uint64_t has).
    // -------------------------------------------------------------------------
    [[nodiscard]] IOrder* find(ClOrdId id) const noexcept {
        auto it = map_.find(id);
        return it != map_.end() ? it->second : nullptr;
    }

    // -------------------------------------------------------------------------
    // remove() — remove an order from the map.
    //
    // Safe to call for an id that is not in the map (no-op).
    // Does NOT deallocate the IOrder object — that is the OMS/pool's job.
    //
    // Called by OMS::removeTerminal() after the strategy confirms it is done
    // with the order.
    // -------------------------------------------------------------------------
    void remove(ClOrdId id) noexcept {
        map_.erase(id);
    }

    // -------------------------------------------------------------------------
    // size() — number of entries currently in the map.
    //
    // This includes ALL orders: New, PendingAck, Acked, PartialFill, etc.
    // Orders are not removed automatically on terminal state — the OMS removes
    // them explicitly. So size() counts all orders the OMS is still tracking,
    // not just live/cancellable ones.
    // -------------------------------------------------------------------------
    [[nodiscard]] std::size_t size() const noexcept { return map_.size(); }

    // -------------------------------------------------------------------------
    // empty() — true iff no orders are currently tracked.
    // -------------------------------------------------------------------------
    [[nodiscard]] bool empty() const noexcept { return map_.empty(); }

    // -------------------------------------------------------------------------
    // contains() — check for existence without returning the pointer.
    //
    // Useful when you want to assert uniqueness before insert, or in tests
    // where you only need to verify presence.
    // -------------------------------------------------------------------------
    [[nodiscard]] bool contains(ClOrdId id) const noexcept {
        return map_.count(id) != 0;
    }

    // -------------------------------------------------------------------------
    // forEach() — iterate over all tracked orders.
    //
    // Calls fn(id, order) for each entry. The callback must not modify the
    // map during iteration (no insert/remove inside fn).
    //
    // Use cases:
    //   - Dump all open orders for debugging.
    //   - Cancel all orders on disconnect (position unwind).
    //   - Reconcile against exchange order status responses.
    //
    // The callback signature: void(ClOrdId, IOrder*)
    // -------------------------------------------------------------------------
    void forEach(const std::function<void(ClOrdId, IOrder*)>& fn) const {
        for (const auto& [id, order] : map_) {
            fn(id, order);
        }
    }

    // -------------------------------------------------------------------------
    // countByState() — count orders in a specific lifecycle state.
    //
    // Iterates the entire map — O(n). Not suitable for hot paths. Use for
    // telemetry, status reports, and unit tests.
    //
    // Example:
    //   auto live = order_map.countByState(OrderState::Acked);
    // -------------------------------------------------------------------------
    [[nodiscard]] std::size_t countByState(OrderState state) const noexcept {
        std::size_t count = 0;
        for (const auto& [id, order] : map_) {
            if (order != nullptr && order->state() == state) {
                ++count;
            }
        }
        return count;
    }

    // -------------------------------------------------------------------------
    // cancelAll() — cancel all orders that are in a live state.
    //
    // Calls session.cancel() for each order in Acked or PartialFill state.
    // Sets each such order's state to PendingCancel.
    //
    // USE CASE: called during a controlled disconnect or position unwind.
    // The exchange may or may not receive all cancel requests if the network
    // is down. After reconnect, issue order status requests to reconcile.
    //
    // Returns the number of cancel requests sent.
    // -------------------------------------------------------------------------
    uint32_t cancelAll(ISession& session) noexcept {
        uint32_t count = 0;
        for (auto& [id, order] : map_) {
            if (order == nullptr) continue;
            const auto st = order->state();
            if (st == OrderState::Acked || st == OrderState::PartialFill) {
                order->cancel(session);
                ++count;
            }
        }
        return count;
    }

    // -------------------------------------------------------------------------
    // removeAllTerminal() — sweep and remove all orders in terminal states.
    //
    // Removes Filled, Cancelled, and Rejected orders from the map.
    // Does NOT deallocate the order objects — the caller (pool/OMS) owns them.
    //
    // Returns the number of entries removed.
    //
    // Call this periodically (e.g., once per second) to prevent the map from
    // growing unboundedly in a long-running strategy that submits many orders.
    // -------------------------------------------------------------------------
    uint32_t removeAllTerminal() noexcept {
        uint32_t removed = 0;
        for (auto it = map_.begin(); it != map_.end(); ) {
            IOrder* o = it->second;
            if (o != nullptr) {
                const auto st = o->state();
                if (st == OrderState::Filled
                 || st == OrderState::Cancelled
                 || st == OrderState::Rejected) {
                    it = map_.erase(it);
                    ++removed;
                    continue;
                }
            }
            ++it;
        }
        return removed;
    }

    // -------------------------------------------------------------------------
    // reserve() — pre-allocate bucket capacity.
    //
    // Call at startup with your expected maximum number of concurrent open
    // orders to avoid rehashing. For most strategies this is < 100.
    //
    // Example: order_map_.reserve(64);
    // -------------------------------------------------------------------------
    void reserve(std::size_t capacity) {
        map_.reserve(capacity);
    }

private:
    // The underlying hash map.
    // Key:   ClOrdId (uint64_t) — our assigned order identifier.
    // Value: IOrder* — raw pointer, not owned by the map.
    //
    // The default hasher for uint64_t is std::hash<uint64_t>, which on most
    // platforms is the identity function. Since our ClOrdIds are sequential
    // integers starting at 1, there will be minimal hash collisions.
    std::unordered_map<ClOrdId, IOrder*> map_;
};

// AGENT: done
