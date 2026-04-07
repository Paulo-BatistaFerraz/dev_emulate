# VWAP Execution Algorithm — Design Document

**Author:** Intern  
**Day:** 2  
**Status:** Approved — proceed to DEV-003

---

## Problem Statement

The trading desk needs to execute large parent orders without moving the market against
themselves. TWAP exists but ignores market volume — it sends equal slices regardless of
whether the market is busy or quiet. VWAP weights each slice by observed volume so we
participate proportionally to natural market flow, reducing price impact.

---

## Constraints

- Price or volume in a time bucket can be zero (market halt, no trades, data gap)
- Must implement the `IExecutionAlgo` interface
- Cannot block the main thread — slice timing is event-driven
- Must handle the full trading day (9:30am–4:00pm ET)

---

## Approach

Divide the trading day into N equal time buckets. For each bucket, observe the volume
traded in the market. Compute each slice size as:

```
slice_qty = total_qty × (bucket_volume / total_observed_volume)
```

**Zero-volume edge case:** if a bucket has zero observed volume, fall back to the previous
bucket's volume. If that is also zero, use a uniform TWAP slice (total_qty / N) as a last
resort. Never skip a bucket entirely — always send something.

---

## Alternatives

**Time-of-day fixed schedule** — instead of observing live volume, use a pre-built
historical volume curve (e.g. "9–10am is always 15% of daily volume, 2–4pm is always
30%"). Simpler, no dependency on live data. Downside: stale on unusual days (earnings,
halts, macro events). Good fallback when the live volume feed is down.

---

## Open Questions

1. What is our source of observed volume — the market trade feed, our own fills, or a
   third-party data vendor? If the feed drops mid-day, what do we do?

2. How do we handle the open auction (9:30am)? Volume spikes massively in the first 5
   minutes — do we participate or wait for the auction to clear?
