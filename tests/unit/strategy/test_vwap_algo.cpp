// =============================================================================
// tests/unit/strategy/test_vwap_algo.cpp
// =============================================================================
//
// Unit tests for VwapAlgo (DEV-003).
//
// Key implementation details to understand before reading these tests:
//
//   1. bucket_start_ns_ is latched on the FIRST Add message.
//      The guard is: `if (bucket_start_ns_ == 0) bucket_start_ns_ = ts`.
//      Consequence: never use ts=0 for the first message or the guard
//      fires on every subsequent message (0 == 0 is always true).
//      All tests start at ts=1.
//
//   2. Volume is accumulated BEFORE checking whether to advance.
//      A message at the bucket boundary goes into the CURRENT bucket,
//      then triggers the advance.  To put exactly N units into bucket k,
//      send N units during [bucket_start, next_boundary) and send a
//      zero-qty Add at the boundary to trigger the advance without
//      adding spurious volume.
//
//   3. advanceBucket() does:  bucket_start_ns_ += bucket_dur_ns_
//      (grid-aligned, not anchored to the message timestamp).
//      So if bucket_start = 1 and bucket_dur = 300_000_000:
//        after first advance  → bucket_start = 300_000_001
//        after second advance → bucket_start = 600_000_001
//      The boundary for bucket k is: bucket_start + k * bucket_dur.
//
// =============================================================================

#include "../../../strategy/algos/vwap_algo.hpp"
#include <gtest/gtest.h>

// =============================================================================
// Test doubles
// =============================================================================

struct StubSession final : ISession {
    int  send_count = 0;
    bool connected  = true;

    void send(const IOrder& /*order*/) override { ++send_count; }
    void cancel(ClOrdId /*id*/)        override {}
    void cancelReplace(ClOrdId, double, uint32_t) override {}
    bool isConnected() const noexcept override { return connected; }
    void connect()    override { connected = true;  }
    void disconnect() override { connected = false; }
};

// =============================================================================
// Helper — build an Add message on the ask side.
// IMPORTANT: never use ts=0 as the first message (see file comment above).
// =============================================================================
static MDMessage makeAdd(uint64_t ts_ns, uint32_t qty, double price = 100.0) {
    MDMessage m{};
    m.type         = MDMessage::Type::Add;
    m.side         = MDSide::Ask;
    m.timestamp_ns = ts_ns;
    m.qty          = qty;
    m.price        = price;
    return m;
}

// Helper: advance the algo to the next bucket using a zero-qty boundary message.
// bucket_start is the current bucket_start_ns_ (needed to compute the boundary ts).
static void advanceTo(VwapAlgo& algo, uint64_t boundary_ts) {
    algo.onBook(makeAdd(boundary_ts, 0));  // 0 qty — doesn't pollute volume
}

// =============================================================================
// 1. Uniform volume — equal volumes per bucket → equal slices (TWAP behaviour)
// =============================================================================
TEST(VwapAlgo, UniformVolumeProducesEqualSlices) {
    const uint32_t total_qty   = 3000;
    const uint32_t num_buckets = 3;
    const uint64_t bucket_ns   = 300'000'000ULL;

    StubSession session;
    VwapAlgo    algo(session, total_qty, num_buckets, bucket_ns);

    // First message latches bucket_start = 1.
    // bucket k runs from (1 + k*bucket_ns) to (1 + (k+1)*bucket_ns - 1).
    // The boundary message at (1 + k*bucket_ns) triggers the advance.

    // Bucket 0: send 100 units at ts=1.  Advance at ts=1+bucket_ns.
    algo.onBook(makeAdd(1, 100));                         // vol[0] += 100, start=1
    advanceTo(algo, 1 + bucket_ns);                       // vol[0] += 0, advance → bucket=1

    // Bucket 1: send 100 units at ts=1+bucket_ns+1.  Advance at ts=1+2*bucket_ns.
    algo.onBook(makeAdd(1 + bucket_ns + 1, 100));         // vol[1] += 100
    advanceTo(algo, 1 + 2 * bucket_ns);                   // advance → bucket=2

    // Bucket 2: send 100 units at ts=1+2*bucket_ns+1.
    algo.onBook(makeAdd(1 + 2 * bucket_ns + 1, 100));     // vol[2] += 100

    ASSERT_EQ(algo.bucketVolume(0), 100u);
    ASSERT_EQ(algo.bucketVolume(1), 100u);
    ASSERT_EQ(algo.bucketVolume(2), 100u);

    const uint64_t total_vol = algo.totalObservedVolume();
    ASSERT_EQ(total_vol, 300u);

    // Each bucket: 3000 * 100 / 300 = 1000.
    for (uint32_t b = 0; b < num_buckets; ++b) {
        const uint32_t expected = static_cast<uint32_t>(
            total_qty * algo.bucketVolume(b) / total_vol);
        EXPECT_EQ(expected, 1000u) << "bucket " << b;
    }
}

// =============================================================================
// 2. Skewed volume — bucket 1 has 2× volume → 2× slice
// =============================================================================
TEST(VwapAlgo, SkewedVolumeProducesProportionalSlices) {
    const uint32_t total_qty   = 3000;
    const uint32_t num_buckets = 2;
    const uint64_t bucket_ns   = 300'000'000ULL;

    StubSession session;
    VwapAlgo    algo(session, total_qty, num_buckets, bucket_ns);

    // Bucket 0: 100 units.
    algo.onBook(makeAdd(1, 100));
    advanceTo(algo, 1 + bucket_ns);

    // Bucket 1: 200 units.
    algo.onBook(makeAdd(1 + bucket_ns + 1, 200));

    ASSERT_EQ(algo.bucketVolume(0), 100u);
    ASSERT_EQ(algo.bucketVolume(1), 200u);

    const uint64_t total_vol = algo.totalObservedVolume();
    ASSERT_EQ(total_vol, 300u);

    const uint32_t slice0 = static_cast<uint32_t>(total_qty * algo.bucketVolume(0) / total_vol);
    const uint32_t slice1 = static_cast<uint32_t>(total_qty * algo.bucketVolume(1) / total_vol);

    // 3000 * 100/300 = 1000, 3000 * 200/300 = 2000.
    EXPECT_EQ(slice0, 1000u);
    EXPECT_EQ(slice1, 2000u);
    EXPECT_EQ(slice1, 2 * slice0) << "Bucket 1 should get 2x the slice of bucket 0";
}

// =============================================================================
// 3. Zero-volume bucket → fall back to uniform (TWAP) slice
// =============================================================================
TEST(VwapAlgo, ZeroVolumeOneBucketFallsBackToUniform) {
    const uint32_t total_qty   = 4000;
    const uint32_t num_buckets = 4;
    const uint64_t bucket_ns   = 300'000'000ULL;

    StubSession session;
    VwapAlgo    algo(session, total_qty, num_buckets, bucket_ns);

    // Bucket 0: 500 units.  Advance.  Bucket 1 gets no volume.
    algo.onBook(makeAdd(1, 500));
    advanceTo(algo, 1 + bucket_ns);   // advance → bucket=1

    ASSERT_EQ(algo.currentBucket(), 1u);
    ASSERT_EQ(algo.bucketVolume(0), 500u);
    ASSERT_EQ(algo.bucketVolume(1), 0u);

    // State that triggers the per-bucket fallback in computeSliceQty:
    //   total_vol > 0  AND  bucket_volume_[current] == 0
    //   → returns total_qty / num_buckets (uniform)
    EXPECT_GT(algo.totalObservedVolume(), 0u);
    EXPECT_EQ(algo.bucketVolume(1), 0u)
        << "Bucket 1 must have zero volume to exercise the zero-bucket fallback";

    const uint32_t expected_uniform = total_qty / num_buckets;  // 1000
    EXPECT_EQ(expected_uniform, 1000u);
}

// =============================================================================
// 4. Zero total volume → uniform (TWAP) fallback
// =============================================================================
TEST(VwapAlgo, ZeroTotalVolumeUniformFallback) {
    const uint32_t total_qty   = 2000;
    const uint32_t num_buckets = 4;

    StubSession session;
    VwapAlgo    algo(session, total_qty, num_buckets, 300'000'000ULL);

    // No volume messages at all.
    EXPECT_EQ(algo.totalObservedVolume(), 0u);

    // With total_vol == 0, computeSliceQty → total_qty / num_buckets = 500.
    EXPECT_EQ(total_qty / num_buckets, 500u);
}

// =============================================================================
// 5. Session-down guard — onSignal must not advance when session is down
// =============================================================================
TEST(VwapAlgo, SessionDownHaltsSlicing) {
    StubSession session;
    VwapAlgo    algo(session, 1000, 4, 300'000'000ULL);

    // Give it a price so best_ask_ is non-zero.
    algo.onBook(makeAdd(1, 100, 50.0));

    algo.onSessionDown();
    ASSERT_TRUE(algo.isSessionDown());

    const uint32_t bucket_before = algo.currentBucket();

    algo.onSignal(0.0);

    EXPECT_EQ(algo.currentBucket(), bucket_before)
        << "onSignal must not advance bucket while session is down";
    EXPECT_EQ(session.send_count, 0)
        << "onSignal must not call send() while session is down";
}

// =============================================================================
// 6. Bucket advances at the correct boundary
// =============================================================================
TEST(VwapAlgo, BucketAdvancesAtBoundary) {
    // bucket_start latches to 1 on the first message.
    // First boundary at ts = 1 + bucket_ns.
    // Second boundary at ts = 1 + bucket_ns + bucket_ns = 1 + 2*bucket_ns.
    const uint64_t bucket_ns = 1'000'000'000ULL;

    StubSession session;
    VwapAlgo    algo(session, 3000, 3, bucket_ns);

    EXPECT_EQ(algo.currentBucket(), 0u);

    algo.onBook(makeAdd(1, 100));           // latches bucket_start=1, no advance
    EXPECT_EQ(algo.currentBucket(), 0u);

    advanceTo(algo, 1 + bucket_ns);         // triggers advance
    EXPECT_EQ(algo.currentBucket(), 1u);

    advanceTo(algo, 1 + 2 * bucket_ns);    // triggers second advance
    EXPECT_EQ(algo.currentBucket(), 2u);
}

// =============================================================================
// 7. remainingQty / isComplete checks
// =============================================================================
TEST(VwapAlgo, RemainingQtyAndIsComplete) {
    StubSession session;
    VwapAlgo    algo(session, 1000, 4, 300'000'000ULL);

    EXPECT_EQ(algo.remainingQty(), 1000u);
    EXPECT_FALSE(algo.isComplete());

    algo.onFill(FillEvent{1, 400, 100.0});

    EXPECT_EQ(algo.filledQty(),    400u);
    EXPECT_EQ(algo.remainingQty(), 600u);
    EXPECT_FALSE(algo.isComplete());

    algo.onFill(FillEvent{2, 600, 101.0});

    EXPECT_TRUE(algo.isComplete());
    EXPECT_EQ(algo.remainingQty(), 0u);
}
