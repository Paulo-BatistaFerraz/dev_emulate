# dev_emulate Internship Simulation — Design Spec
**Date:** 2026-04-02  
**Approach:** Option C — Ticket-First

---

## Overview

Simulate a Jane Street-style trading systems internship using the `dev_emulate` C++ codebase.
Nine parallel agents expand the codebase from ~1,800 lines to ~156,000 lines of production-grade
C++17. Agents leave surgical holes and seeded bugs exactly where the intern's 7 daily tickets live.
The user then works through the tickets over 7 days, experiencing three internship rituals:
ticket workflow, oncall/debugging, and design review.

---

## 1. The 7 Intern Tickets

| Day | Ticket | Type | What the intern finds |
|-----|--------|------|-----------------------|
| 1 | DEV-001: OMS drops cancel-replace on PENDING_NEW orders | Bug fix | Failing test in `tests/oms/`; trace into `oms/state_machine.cpp` |
| 2 | DEV-002: Design doc for VWAP algo | Design review | `strategy/algos/vwap_algo.hpp` is a stub; TWAP is reference |
| 3 | DEV-003: Implement VWAP algo + unit tests | Feature | Stub with `// INTERN: implement this` |
| 4 | DEV-004: PnL calculator silently overflows on large positions | Oncall | Latency probe shows position drift; `int32` overflow in `pnl_calculator.cpp` |
| 5 | DEV-005: Add token-bucket rate limiter to risk pipeline | Feature | `// INTERN: add rate_limit_check.hpp` comment in `pre_trade_checks.hpp` |
| 6 | DEV-006: Book builder p99 latency spikes under load | Perf investigation | `book.hpp` uses `std::map`; benchmark → fix → re-benchmark |
| 7 | DEV-007: Hook SPSC queue into event loop + write demo | Integration | `EventLoop` polls `std::queue`; wire in `infra/threading/spsc_queue.hpp` |

---

## 2. Agent Build Plan

Nine agents run in parallel. Each owns one module directory. Cross-module types are defined
in the existing stubs and must not be redefined. `main.cpp` is untouched.

| Agent | Module | Target Lines | Seeded hole/bug |
|-------|--------|-------------|-----------------|
| A1 | `market_data/` | ~18,000 | `book.hpp` uses `std::map` for price levels (Day 6) |
| A2 | `protocol/` | ~20,000 | None — fully clean |
| A3 | `oms/` | ~22,000 | State machine missing `PENDING_NEW → CANCELLED` transition (Day 1) |
| A4 | `risk/` | ~18,000 | `pnl_calculator.cpp` uses `int32_t` for scaled PnL (Day 4); rate limiter is stub (Day 5) |
| A5 | `strategy/` | ~15,000 | `vwap_algo.hpp` is stub (Days 2–3) |
| A6 | `infra/` | ~20,000 | `EventLoop` uses `std::queue`, not SPSC (Day 7) |
| A7 | `connectivity/` | ~18,000 | None — fully clean |
| A8 | `telemetry/` | ~10,000 | None — fully clean |
| A9 | `tests/` + `bench/` | ~15,000 | Failing test for DEV-001 included intentionally |

**Total target: ~156,000 lines**

### Agent constraints
- C++17, no exceptions, `[[nodiscard]]` on all returns that must not be ignored
- snake_case, pragma once, no raw `new`/`delete` outside allocators
- Every seeded bug/stub has a comment: `// INTERN: <ticket-id> — <one-line hint>`
- End each file with `// AGENT: done` so coverage is auditable

---

## 3. Internship Experience Layer

### Ticket Workflow (Days 1, 3, 5, 7)
Each ticket is delivered as a Belvedere-style PDF in `docs/days/day-N/`.
Format: title → instructions → grading criteria → project description → relevant code specs → acceptance criteria.
The intern implements, opens a "PR" (described to the tech lead in chat), and receives real code review
feedback before it "merges."

### Design Review (Day 2)
The intern writes `docs/design/vwap-algo.md` using a provided template:
problem statement / constraints / approach / alternatives considered / open questions.
Tech lead gives specific pushback. Approval gates Day 3.

### Oncall Simulation (Day 4)
Day 4 starts with a "page": position drift detected on AAPL, no recent deploy.
The intern diagnoses from logs and metrics, finds the `int32` overflow, fixes it,
and writes a post-mortem to `docs/intern-log/day-4-postmortem.md`.

### Daily Rituals
- **Morning standup prompt** given by tech lead each day
- **Evening log**: 3 lines to `docs/intern-log/day-N.md` (what shipped, what was hard, what was learned)
- **Day 7 demo**: walk tech lead through the week's changes as a 10-minute team presentation

---

## 4. Documentation Structure

```
dev_emulate/
├── docs/
│   ├── bugs/                        # 6 MD files, one per seeded bug
│   │   ├── bug-001-oms-pending-new.md
│   │   ├── bug-002-pnl-int32-overflow.md
│   │   ├── bug-003-book-std-map-perf.md
│   │   ├── bug-004-vwap-stub.md
│   │   ├── bug-005-rate-limiter-stub.md
│   │   └── bug-006-spsc-not-wired.md
│   ├── days/
│   │   ├── day-1/DEV-001-oms-cancel-replace.pdf
│   │   ├── day-2/DEV-002-vwap-design.pdf
│   │   ├── day-3/DEV-003-vwap-impl.pdf
│   │   ├── day-4/DEV-004-pnl-oncall.pdf
│   │   ├── day-5/DEV-005-rate-limiter.pdf
│   │   ├── day-6/DEV-006-book-perf.pdf
│   │   └── day-7/DEV-007-spsc-eventloop.pdf
│   ├── design/                      # intern writes vwap-algo.md here (Day 2)
│   ├── intern-log/                  # daily 3-line logs + Day 4 postmortem
│   └── superpowers/specs/           # this file
```

### Bug MD format
Each `docs/bugs/bug-NNN-*.md` contains:
- File path + line number of the bug
- What the bug causes (observable symptom)
- Hint tier 1 (vague direction)
- Hint tier 2 (narrows the file)
- Hint tier 3 (near-exact location)
- Full answer (spoiler — read only after attempting)

### Day PDF format (Belvedere-style)
1. Firm name + project title
2. Instructions (what to deliver, grading criteria)
3. Project description (context, why this matters to the system)
4. Relevant code specifications (structs, interfaces, message formats as needed)
5. Acceptance criteria (numbered, testable)

---

## 5. Success Criteria

- All 9 agents complete without compilation errors in each module
- All 7 holes/bugs exist at the exact locations specified
- 7 PDFs generated and readable
- 6 bug MD files written with all tiers populated
- The intern can work through all 7 days using only the PDFs + codebase (no extra explanation needed)
- Day 7 demo is a coherent narrative across all 7 tickets
