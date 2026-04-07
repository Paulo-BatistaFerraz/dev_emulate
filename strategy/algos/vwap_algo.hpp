#pragma once
// =============================================================================
// strategy/algos/vwap_algo.hpp
// =============================================================================
// VwapAlgo: Volume-Weighted Average Price execution algorithm.
//
// DEV-003 INTERN TASK — READ ALL OF THIS BEFORE WRITING A SINGLE LINE
// ====================================================================
//
// Background
// ----------
// VWAP (Volume-Weighted Average Price) is one of the most widely used
// execution benchmarks in institutional trading.  The VWAP of a stock over
// a day is defined as:
//
//   VWAP = Σ (price_i * volume_i)  /  Σ (volume_i)
//
// where the sum is over all trades in the day.
//
// A VWAP execution algorithm tries to trade at the same average price as the
// market VWAP.  To do this, it weights its child order sizes according to the
// historical (or predicted) volume distribution across the day.
//
// Example: Suppose you want to buy 10,000 shares.  The day has 4 equal time
// buckets and historical volume distribution is:
//
//   Bucket 1 (9:30–10:00): 40% of daily volume
//   Bucket 2 (10:00–12:00): 20% of daily volume
//   Bucket 3 (12:00–14:00): 15% of daily volume
//   Bucket 4 (14:00–16:00): 25% of daily volume
//
// VWAP slice sizes:
//   Bucket 1: 10,000 * 0.40 = 4,000 shares
//   Bucket 2: 10,000 * 0.20 = 2,000 shares
//   Bucket 3: 10,000 * 0.15 = 1,500 shares
//   Bucket 4: 10,000 * 0.25 = 2,500 shares
//
// Compare to TWAP (equal slicing):
//   Each bucket: 10,000 / 4 = 2,500 shares
//
// The VWAP approach trades more when the market is more liquid, which reduces
// market impact.  Trading 4,000 shares when 40% of volume is flowing is
// less disruptive than trading 4,000 shares when only 15% is flowing.
//
// In-sample vs. out-of-sample VWAP
//   Our implementation uses real-time volume accumulation.  This is an
//   "in-sample" or "adaptive" VWAP: we observe actual volume in each bucket
//   and adjust future bucket allocations accordingly.
//
//   The alternative is "predicted" VWAP: use historical average volume
//   curves (U-shaped intraday profile for equities) to pre-set slice sizes.
//   Predicted VWAP is simpler but ignores unusual volume conditions on the
//   current day.
//
// TWAP vs VWAP comparison table
// ─────────────────────────────
// Property          │ TWAP              │ VWAP
// ──────────────────┼───────────────────┼─────────────────────────────
// Slice size        │ Equal             │ Proportional to bucket volume
// Complexity        │ Simple            │ Requires volume tracking
// Handles low vol   │ Same as high vol  │ Automatically trades less
// Handles high vol  │ Same as low vol   │ Automatically trades more
// Benchmark         │ TWAP              │ Day's VWAP
// Typical use case  │ Illiquid names    │ Liquid large-caps
//
//
// Your task (DEV-003)
// -------------------
// Implement the missing pieces in the VwapAlgo class below.  The skeleton is
// provided.  You need to:
//
//   1. In onBook(): // onBook is the function at class ExecutionAlgoBase which will be 
//      - Call ExecutionAlgoBase::onBook(msg) (the super call — maintains
//        best_bid_, best_ask_).
//      - Accumulate the incoming order quantity into the current bucket's
//        volume counter: bucket_volume_[current_bucket_] += msg.qty
//      - Check if the bucket duration has elapsed:
//          if (msg.timestamp_ns - bucket_start_ns_ >= bucket_dur_ns_):
//              advance to the next bucket
//      Note: only count volume from Add messages (same reasoning as base class).
//
//   2. In onSignal():
//      - Return immediately if isComplete() or isSessionDown().
//      - Compute this bucket's target slice quantity:
//
//            uint64_t total_vol = sum of all bucket_volume_
//
//            if (total_vol == 0):
//                // No volume observed — fall back to uniform TWAP slice
//                slice_qty = total_qty_ / num_buckets_
//            else:
//                uint64_t this_bucket_vol = bucket_volume_[current_bucket_]
//                slice_qty = total_qty_ * (this_bucket_vol / total_vol)
//
//      - Clamp slice_qty to remainingQty() so we don't over-fill.
//      - If slice_qty == 0: skip this bucket (no volume observed yet, or
//        we've already sent enough).
//      - Send a child order via session_.send() at the current best_ask_
//        (for buy orders).  You'll need to construct an IOrder implementation.
//        For now, you can use a stub/placeholder that captures qty + price.
//      - Advance current_bucket_ and update bucket_start_ns_.
//
//   3. Edge cases to handle:
//      - bucket_volume_[current_bucket_] == 0: use uniform TWAP slice.
//      - current_bucket_ >= num_buckets_: all buckets consumed, return.
//      - remainingQty() == 0: parent complete, return.
//      - session_down_ == true: do not send, return.
//      - best_ask_ == 0.0: no price yet, return.
//
//   4. Test your implementation with:
//      - Uniform volume: should produce equal slices (== TWAP behavior).
//      - Skewed volume: bucket with 2x volume should get 2x slice.
//      - Zero-volume bucket: should fall back to uniform slice.
//      - Partial fill carry-forward: if a bucket underfills, does the
//        remaining qty carry to the next bucket?  (Your choice — document it.)
//
// Files to create:
//   strategy/algos/vwap_algo.cpp  (the implementation file)
//
// DO NOT change the constructor signature — tests depend on it.
// DO NOT change the class name VwapAlgo.
// DO NOT remove or rename the existing fields.
//
// Questions?  See:
//   - strategy/algos/twap_algo.hpp   (simpler reference implementation)
//   - strategy/execution_algo.hpp    (base class — all inherited fields)
//   - interfaces/i_execution_algo.hpp (interface contract)
//   - docs/design/vwap-algo.md       (design doc — read before implementing)
// =============================================================================

#include "../execution_algo.hpp"
#include <vector>
#include <cstdint>
#include <numeric>    // std::accumulate

// ---------------------------------------------------------------------------
// VwapAlgo
// ---------------------------------------------------------------------------
class VwapAlgo final : public ExecutionAlgoBase {
public:
    // -----------------------------------------------------------------------
    // Constructor — DO NOT CHANGE SIGNATURE
    // -----------------------------------------------------------------------
    /// @param session            Venue session for sending child orders.
    /// @param total_qty          Total parent order quantity.
    /// @param num_buckets        Number of time buckets to divide the order
    ///                           schedule into.  Typical values: 12 (5-minute
    ///                           buckets over 1 hour) or 78 (5-min buckets
    ///                           over 6.5-hour trading day).
    /// @param bucket_duration_ns Duration of each time bucket in nanoseconds.
    ///                           Typical: 5 * 60 * 1'000'000'000ULL (5 min).
    VwapAlgo(ISession& session, uint32_t total_qty,
             uint32_t num_buckets, uint64_t bucket_duration_ns) // uint32_t represent 32 bits ie 4 bytes
        : ExecutionAlgoBase(session, total_qty)
        , num_buckets_(num_buckets)
        , bucket_dur_ns_(bucket_duration_ns)
        , bucket_volume_(num_buckets, 0)   // initialised to zero
    {}

    // -----------------------------------------------------------------------
    // IExecutionAlgo overrides
    // -----------------------------------------------------------------------

    /// Process a book update.
    /// INTERN: accumulate volume into bucket_volume_[current_bucket_].
    
    /// Check if bucket duration has elapsed and advance current_bucket_.
    void onBook(const MDMessage& msg) noexcept override {
        // Always call the base class to maintain best_bid_ and best_ask_.
        ExecutionAlgoBase::onBook(msg);

        // INTERN: Your implementation goes here.
        //

        if (msg.type == MDMessage::Type::Add) {
            if (bucket_start_ns_ == 0)
                bucket_start_ns_ = msg.timestamp_ns;  // first message — start the clock

            if (current_bucket_ < num_buckets_)
                bucket_volume_[current_bucket_] += msg.qty;  // accumulate volume into current bucket

            if (msg.timestamp_ns - bucket_start_ns_ >= bucket_dur_ns_)
                advanceBucket();  // bucket duration elapsed — move to next
        }
        // Pseudocode: // Pseudocode is a way to describe the logic of a program in a way that is easy to understand and follow.
        //
        //   if (msg.type == Add):
        //       if (bucket_start_ns_ == 0):
        //           bucket_start_ns_ = msg.timestamp_ns   // first message
        //
        //       // Accumulate volume in the current bucket
        //       if (current_bucket_ < num_buckets_):
        //           bucket_volume_[current_bucket_] += msg.qty
        //
        //       // Check if the bucket has elapsed
        //       if (msg.timestamp_ns - bucket_start_ns_ >= bucket_dur_ns_):
        //           advanceBucket()
    }

    /// Process a fill confirmation.
    void onFill(const FillEvent& fill) override {
        ExecutionAlgoBase::onFill(fill);
    }

    /// Called by the timer wheel at each bucket boundary.
    /// INTERN: compute weighted slice qty and send a child order via session_.
    void onSignal(double /*alpha*/) override {
        // INTERN: Your implementation goes here.
        //
        if (isComplete() || isSessionDown()) {
            return;
        }
        if (current_bucket_ >= num_buckets_) {
            return;
        }
        if (best_ask_ == 0.0) return;

        const uint64_t total_vol = totalObservedVolume();
        uint32_t slice_qty = computeSliceQty(total_vol);
        slice_qty = std::min(slice_qty, remainingQty());

        if (slice_qty == 0) { advanceBucket(); return; }

        // Child order sent through session (stub — no IOrder factory yet)
        // TODO: construct LimitOrder and call session_.send(*order)

        advanceBucket();
    }

    /// Handle session disconnect.
    void onSessionDown() override {
        ExecutionAlgoBase::onSessionDown();
        // INTERN: you may want to cancel any outstanding child orders here.
        // Call session_.cancel(id) for each outstanding child order id.
        // To do this you'll need to track outstanding child order ids —
        // add a member field (e.g. std::vector<ClOrdId> outstanding_ids_).
    }

    // -----------------------------------------------------------------------
    // Accessors — useful for unit tests
    // -----------------------------------------------------------------------

    /// Returns the volume accumulated in bucket i.
    [[nodiscard]] uint64_t bucketVolume(uint32_t i) const noexcept {
        if (i < num_buckets_) return bucket_volume_[i];
        return 0;
    }

    /// Returns the index of the current (active) bucket.
    [[nodiscard]] uint32_t currentBucket() const noexcept {
        return current_bucket_;
    }

    /// Returns the number of buckets.
    [[nodiscard]] uint32_t numBuckets() const noexcept {
        return num_buckets_;
    }

    /// Returns the total accumulated volume across all buckets.
    [[nodiscard]] uint64_t totalObservedVolume() const noexcept {
        uint64_t total = 0;
        for (const auto& v : bucket_volume_) total += v;
        return total;
    }

private:
    // -----------------------------------------------------------------------
    // State
    // -----------------------------------------------------------------------
    uint32_t              num_buckets_;       // total number of buckets
    uint64_t              bucket_dur_ns_;     // duration of each bucket (ns)
    std::vector<uint64_t> bucket_volume_;     // observed volume per bucket
    uint32_t              current_bucket_ = 0;   // current active bucket index
    uint64_t              bucket_start_ns_ = 0;  // timestamp when current bucket started

    // -----------------------------------------------------------------------
    // Private helpers
    // -----------------------------------------------------------------------

    /// Advance to the next bucket.
    /// Updates current_bucket_ and resets bucket_start_ns_.
    /// INTERN: call this when (msg.timestamp_ns - bucket_start_ns_ >= bucket_dur_ns_).
    void advanceBucket() noexcept {
        if (current_bucket_ < num_buckets_) {
            ++current_bucket_;
        }
        bucket_start_ns_ += bucket_dur_ns_;
        // Note: we add bucket_dur_ns_ rather than setting to current time.
        // This prevents bucket "drift" — if a bucket is e.g. 300ms late,
        // we don't want to start the next bucket 300ms late as well.
        // By adding bucket_dur_ns_ we maintain a regular grid.
    }

    /// Compute the slice quantity for the current bucket.
    ///
    /// INTERN: implement this.
    /// @param total_vol  Sum of bucket_volume_ across all buckets.
    /// @return           The slice quantity for the current bucket.
    ///
    [[nodiscard]] uint32_t computeSliceQty(uint64_t total_vol) const noexcept {
        // Zero-volume fallback: uniform slice (like TWAP)
        if (total_vol == 0 || bucket_volume_[current_bucket_] == 0)
            return total_qty_ / num_buckets_;
        // VWAP formula: weight this bucket by its share of total observed volume
        return static_cast<uint32_t>(
            total_qty_ * bucket_volume_[current_bucket_] / total_vol);
    }

    // INTERN: add any additional helper methods you need.

};

// AGENT: done
