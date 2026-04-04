# dev_emulate — Internship Onboarding

Welcome. This is a simulated C++ trading systems internship.
You will work through 7 daily tickets over 7 days, spending ~300–600 lines of manual code per day.
The codebase ships with seeded bugs at exact locations. Your job is to find and fix them.

---

## System Overview

This is a simplified but realistic HFT-adjacent trading system with five layers:

```
Market Data Feed
      ↓
  Dispatcher (Observer)
      ↓
  BookBuilder + PositionTracker + PnlCalculator
      ↓
  EventLoop → Strategy (VWAP / TWAP / Sniper)
      ↓
  Risk Pipeline (Chain of Responsibility)
      ↓
  OMS → ISession → [NASDAQ OUCH / NYSE FIX / CBOE BOE]
      ↓
  Exchange (simulated)
```

Key design patterns in play:
- **Chain of Responsibility** — `RiskPipeline` runs checks in sequence. Adding a check = one new file.
- **Observer** — `Dispatcher` fan-outs market data to all listeners. No coupling between publisher and subscribers.
- **Command** — `IOrder::execute()` knows how to submit itself. The OMS never switches on order type.
- **Strategy** — `IExecutionAlgo` is the execution algorithm. Swappable without touching the OMS.
- **Proxy** — `ISession` is a thin wrapper around the venue connection. The OMS sends to an interface, not a wire.

---

## Build

**Requirements:** CMake 3.16+, MinGW g++ 13+ (C++17), internet access (GTest fetched on first build)

```bash
cmake -B build -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Debug
cmake --build build
```

**Run tests:**
```bash
./build/tests/unit/test_state_machine.exe
```

---

## Day-by-Day Schedule

| Day | Ticket | Topic | Files |
|-----|--------|-------|-------|
| 1   | DEV-001 | Missing state transition (silent cancel-drop bug) | `oms/state_machine.cpp` |
| 2   | Design Review | Explain the risk pipeline architecture | `risk/`, `interfaces/` |
| 3   | DEV-006 | O(log n) hot-path lookup in BookBuilder | `market_data/book_builder.cpp` |
| 4   | DEV-005 | Oncall: PositionTracker not wired to risk checks | `risk/checks/`, `oms/oms.cpp` |
| 5   | DEV-003 | VWAP algo stub (implement it) | `strategy/algos/vwap_algo.hpp` |
| 6   | DEV-004 | int32_t overflow in P&L scaling | `risk/pnl_calculator.cpp` |
| 7   | DEV-007 | Write missing integration test | `tests/integration/` |

Each day has:
- A PDF in `docs/days/day-N/` (your daily ticket brief)
- A hint file in `docs/bugs/DEV-XXX.md` (3-tier hint system — try to need only Tier 1)

---

## Day 1: Your First Task

**Start here:**

1. Read `docs/days/day-1/day-1-ticket.pdf`
2. Run the failing tests:
   ```bash
   ./build/tests/unit/test_state_machine.exe
   ```
3. Observe which two tests fail and read their failure messages.
4. Open `oms/state_machine.cpp`. Find the `// INTERN: DEV-001` comment.
5. Fix the bug. Two lines of code.
6. Run the tests again. All 19 should pass.

**Time estimate:** 30–90 minutes. If you're stuck after 30 minutes, read `docs/bugs/DEV-001.md` Tier 1.

---

## Bug Hint System

Each seeded bug has a 3-tier hint file in `docs/bugs/`:

| Tier | What it gives you |
|------|-------------------|
| 1 | Where to look — file, function, symptom |
| 2 | Narrows to the specific line and explains why it's wrong |
| 3 | The exact fix with code |

Try to solve with Tier 1 only. Use Tier 2 if stuck after 20 minutes. Use Tier 3 only if stuck after 45 minutes.

---

## Code Style

- C++17, no exceptions on the hot path
- `noexcept` on any function called more than 1000×/sec
- No `std::function` on the hot path (use function pointers)
- No `dynamic_cast` outside tests
- `[[nodiscard]]` on all accessors that return values used for decisions
- Comments explain WHY, not WHAT (the code shows what)

---

## Architecture Invariants You Must Not Break

1. **IOrder never touches the wire directly.** All sends go through `ISession`.
2. **Risk checks are pure functions.** `IRiskCheck::check()` is const-correct and has no side effects.
3. **The Dispatcher has no knowledge of its subscribers.** It only calls `IMarketDataListener::onBook()` and `onTrade()`.
4. **The OMS owns order lifetime.** Never store a raw `IOrder*` outside the OMS's `OrderMap`.
5. **No heap allocation on the hot path** (market data callback → order send pipeline). Use pool allocator or stack.

---

## Key Files to Read First

Before starting Day 1, read these in order (20 minutes total):

1. `interfaces/i_order.hpp` — the Command pattern base
2. `oms/state_machine.hpp` — the state machine interface
3. `oms/state_machine.cpp` — find the `INTERN:` comment
4. `tests/unit/oms/test_state_machine.cpp` — the failing test

---

## Asking for Help

If you're stuck, re-read the failing test's error message first. GTest messages are intentionally verbose.

The `INTERN:` comment at the bug site tells you exactly what the symptom is in plain English.

If you still can't figure it out, use the hint file. That's what it's for.

Good luck.
