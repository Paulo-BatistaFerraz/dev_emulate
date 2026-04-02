# dev_emulate Internship Simulation — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Expand dev_emulate from ~1,800 lines to ~156,000 lines of production-grade C++17, seeding 7 surgical holes/bugs for the intern's daily tickets, then generate all supporting documentation (bug hint files + Belvedere-style day PDFs).

**Architecture:** Nine parallel agents each own one module directory and write production-grade C++17 against the existing interface stubs. Cross-module types are locked (never redefined). After agents finish, a documentation phase generates 6 bug MD files and 7 day PDFs via reportlab.

**Tech Stack:** C++17, GTest, reportlab (Python), CMakeLists.txt per-subdirectory pattern.

---

## Phase 1 — Agent Dispatch (all 9 in parallel)

### Task 1: Agent A1 — market_data/

**Files:**
- Modify: `market_data/book_builder.hpp` + `market_data/book_builder.cpp`
- Modify: `market_data/conflator.hpp` + `market_data/conflator.cpp`
- Modify: `market_data/normalizer.hpp` + `market_data/normalizer.cpp`
- Modify: `market_data/sequencer.hpp` + `market_data/sequencer.cpp`

- [ ] **Dispatch agent with this exact prompt:**

```
You are implementing the market_data/ module of a C++17 trading system emulator.
Base directory: C:\Users\paulo\Desktop\Repositories\dev_emulate

Read ALL files in these directories before writing anything:
  market_data/      (all .hpp and .cpp stubs)
  interfaces/       (all .hpp — these are your contracts, never redefine them)
  protocol/         (itch_messages.hpp — you depend on these structs)

RULES:
- C++17 only. No exceptions. [[nodiscard]] on all non-void returns.
- snake_case everywhere. #pragma once. No raw new/delete.
- Never redefine MDMessage, TradeMessage, MDSide, or any type in interfaces/.
- End every file you write with: // AGENT: done
- Every seeded bug/stub has a comment: // INTERN: <ticket-id> — <hint>

IMPLEMENT the following (production-grade, fully functional):

1. book_builder.cpp — Full incremental order book from ITCH messages.
   - Internal order lookup: use std::map<uint64_t, OrderEntry> for order_ref tracking.
     OrderEntry = { MDSide side, double price, uint32_t qty }.
     SEED this as: // INTERN: DEV-006 — why is this not unordered?
   - onAdd: insert into order map, insert price level into book.bids or book.asks sorted array,
     maintaining sort (bids descending by price, asks ascending by price).
     If level exists: add qty. If full (10 levels): drop.
   - onCancel: reduce qty at order's price level. Remove level if qty == 0.
   - onDelete: same as onCancel but removes entire order.
   - onReplace: delete old order_ref, add new order_ref at new price/qty.
   - onExecute: reduce qty by executed_shares. Remove if depleted.
   - toMDMessage(): return MDMessage with symbol, timestamp_ns from last update,
     type=Modify, best bid price/qty, side=Bid.

2. normalizer.hpp + normalizer.cpp — Translates raw ITCH structs to MDMessage/TradeMessage.
   - normalize(const itch::AddOrder&)        → MDMessage{type=Add, ...}
   - normalize(const itch::OrderCancel&)     → MDMessage{type=Cancel, ...}
   - normalize(const itch::OrderDelete&)     → MDMessage{type=Cancel, ...}
   - normalize(const itch::OrderReplace&)    → two MDMessages (Cancel + Add)
   - normalize(const itch::OrderExecuted&)   → MDMessage{type=Trade, ...}
   - normalize(const itch::Trade&)           → TradeMessage
   - All prices: use itch::toPrice() for conversion.
   - All timestamps: copy directly from itch struct.
   - symbol: use stock_locate as symbol id (uint32_t).

3. sequencer.hpp + sequencer.cpp — Gap detection and retransmit request tracking.
   - Track expected_seq_num (uint64_t), starting at 1.
   - onMessage(uint64_t seq_num, ...) → returns bool (in-sequence = true).
   - If seq_num == expected: increment expected, return true.
   - If seq_num > expected: record gap [expected, seq_num-1], buffer message,
     trigger onGapDetected callback (std::function<void(uint64_t from, uint64_t to)>).
     Return false.
   - If seq_num < expected: duplicate, discard, return false.
   - pendingGaps() → vector of {from, to} pairs.
   - onRetransmit(seq_num, msg) → fills gap buffer, flushes in-order if possible.

4. conflator.hpp + conflator.cpp — Rate-limit market data to downstream.
   - Template on clock (default: std::chrono::steady_clock) for testability.
   - maxRateHz (uint32_t, constructor param): max messages per second per symbol.
   - shouldPass(uint32_t symbol, uint64_t now_ns) → bool.
   - Uses token bucket per symbol: replenish at maxRateHz tokens/sec,
     consume 1 per message. Cap bucket at maxRateHz.
   - Thread-safe: use std::mutex per symbol bucket (not global).
```

- [ ] **Verify agent wrote all 4 files with `// AGENT: done` at end of each**
- [ ] **Verify `// INTERN: DEV-006` comment exists in book_builder.cpp**

---

### Task 2: Agent A2 — protocol/

**Files:**
- Modify: `protocol/fix_codec.hpp` + `protocol/fix_codec.cpp`
- Modify: `protocol/ouch_messages.hpp`
- Modify: `protocol/wire_utils.hpp`

- [ ] **Dispatch agent with this exact prompt:**

```
You are implementing the protocol/ module of a C++17 trading system emulator.
Base directory: C:\Users\paulo\Desktop\Repositories\dev_emulate

Read ALL files in:
  protocol/         (all stubs)
  interfaces/       (i_order.hpp — for tag mapping)

RULES: C++17, no exceptions, [[nodiscard]], snake_case, #pragma once, no raw new/delete.
End every file with: // AGENT: done
No seeded bugs in this module — write everything fully correct.

IMPLEMENT:

1. wire_utils.hpp — Byte-order utilities (header-only).
   - bswap16(uint16_t), bswap32(uint32_t), bswap64(uint64_t) — constexpr, uses __builtin_bswap or manual shift.
   - ntoh16/ntoh32/ntoh64, hton16/hton32/hton64 — call bswap on little-endian (detect via __BYTE_ORDER__).
   - readBE<T>(const uint8_t* buf) → reads big-endian T from buffer.
   - writeBE<T>(uint8_t* buf, T val) → writes big-endian T to buffer.

2. ouch_messages.hpp — NASDAQ OUCH 4.2 outbound (client→exchange) and inbound (exchange→client).
   Outbound (client sends):
   - EnterOrder: msg_type='O', cl_ord_id[14], side(B/S), qty(uint32), stock[8], price(uint32 x10000),
     time_in_force(uint32), firm[4], display('Y'/'N'), capacity('A'/'P'/'R'), int_or_ext('I'/'E')
   - CancelOrder: msg_type='X', cl_ord_id[14], qty(uint32)
   - ReplaceOrder: msg_type='U', orig_cl_ord_id[14], new_cl_ord_id[14], qty(uint32), price(uint32)
   Inbound (exchange sends):
   - OrderAccepted: msg_type='A', timestamp(uint64), cl_ord_id[14], side, qty, stock[8], price,
     time_in_force, firm[4], display, order_ref(uint64), capacity, int_or_ext, min_qty(uint32), crosses(char)
   - OrderRejected: msg_type='J', timestamp(uint64), cl_ord_id[14], reason(char)
   - OrderExecuted: msg_type='E', timestamp(uint64), cl_ord_id[14], executed_qty(uint32),
     execution_price(uint32), liquidity_flag(char), match_number(uint64)
   - OrderCanceled: msg_type='C', timestamp(uint64), cl_ord_id[14], decremented_qty(uint32), reason(char)
   - OrderReplaced: msg_type='U', timestamp(uint64), orig_cl_ord_id[14], new_cl_ord_id[14],
     qty(uint32), price(uint32), time_in_force(uint32), display, order_ref(uint64), capacity, int_or_ext
   All structs #pragma pack(push,1) / #pragma pack(pop).
   Helper: inline double ouchToPrice(uint32_t wire) noexcept { return wire / 10000.0; }
   Helper: inline uint32_t priceToOuch(double p) noexcept { return static_cast<uint32_t>(p * 10000); }

3. fix_codec.hpp + fix_codec.cpp — Minimal FIX 4.2 encoder/decoder for NewOrderSingle and ExecutionReport.

   fix_codec.hpp:
   ```cpp
   #pragma once
   #include <string>
   #include <unordered_map>
   #include <cstdint>

   namespace fix {

   // Tags used in this system
   enum Tag : uint16_t {
       BeginString=8, BodyLength=9, MsgType=35, SenderCompID=49, TargetCompID=56,
       MsgSeqNum=34, SendingTime=52, ClOrdID=11, Symbol=55, Side=54,
       OrderQty=38, OrdType=40, Price=44, TimeInForce=59, TransactTime=60,
       ExecID=17, OrdStatus=39, ExecType=150, LeavesQty=151, CumQty=14,
       AvgPx=6, CheckSum=10
   };

   struct Message {
       std::unordered_map<uint16_t, std::string> fields;
       [[nodiscard]] std::string get(Tag t) const;
       void set(Tag t, std::string val);
       [[nodiscard]] bool has(Tag t) const noexcept;
   };

   [[nodiscard]] std::string encode(const Message& msg) noexcept;
   [[nodiscard]] Message     decode(const std::string& raw);

   [[nodiscard]] Message newOrderSingle(const std::string& cl_ord_id,
                                        const std::string& symbol,
                                        char side,           // '1'=buy, '2'=sell
                                        uint32_t qty,
                                        double price);

   [[nodiscard]] Message executionReport(const std::string& cl_ord_id,
                                         const std::string& exec_id,
                                         char ord_status,    // '0'=new,'1'=partial,'2'=filled,'8'=rejected
                                         char exec_type,
                                         uint32_t leaves_qty,
                                         uint32_t cum_qty,
                                         double avg_px);
   } // namespace fix
   ```

   fix_codec.cpp: implement encode() with SOH (\x01) delimiters, BodyLength and CheckSum calculated.
   decode() splits on SOH, parses tag=value pairs. Verify CheckSum on decode (throw std::runtime_error on mismatch).
   newOrderSingle and executionReport populate the standard fields shown above.
```

- [ ] **Verify all protocol/ files written with `// AGENT: done`**

---

### Task 3: Agent A3 — oms/

**Files:**
- Modify: `oms/state_machine.cpp`
- Modify: `oms/execution_report.hpp` + `oms/execution_report.cpp`
- Modify: `oms/pending_queue.hpp`
- Modify: `oms/orders/market_order.hpp`

- [ ] **Dispatch agent with this exact prompt:**

```
You are implementing the oms/ module of a C++17 trading system emulator.
Base directory: C:\Users\paulo\Desktop\Repositories\dev_emulate

Read ALL files in:
  oms/          (all stubs including orders/)
  interfaces/   (i_order.hpp, i_session.hpp)

RULES: C++17, no exceptions, [[nodiscard]], snake_case, #pragma once, no raw new/delete.
End every file with: // AGENT: done
SEED ONE BUG as instructed below.

IMPLEMENT:

1. oms/state_machine.cpp — implement StateMachine::validate() and StateMachine::toString().

   validate() legal transitions (return true only for these):
     New          → PendingAck      ✓
     PendingAck   → Acked           ✓
     PendingAck   → Rejected        ✓
     Acked        → PartialFill     ✓
     Acked        → Filled          ✓
     Acked        → PendingCancel   ✓
     PartialFill  → Filled          ✓
     PartialFill  → PendingCancel   ✓
     PendingCancel → Cancelled      ✓
     PendingCancel → Filled         ✓ (race: filled before cancel)

   SEED BUG — DO NOT add these transitions (they are intentionally missing):
     PendingAck → PendingCancel    ← missing (DEV-001 bug)
     PendingAck → Cancelled        ← missing (DEV-001 bug)
   Add this comment above the validate() implementation:
     // INTERN: DEV-001 — cancel-replace on PENDING_NEW orders gets rejected. Why?

   toString(): return string literal for each OrderState enum value.

2. oms/orders/market_order.hpp — Concrete MarketOrder implementing IOrder.
   ```cpp
   #pragma once
   #include "../../interfaces/i_order.hpp"
   #include "../../infra/logging/binary_logger.hpp"

   class MarketOrder final : public IOrder {
   public:
       MarketOrder(ClOrdId id, Symbol sym, uint32_t qty, bool is_buy)
           : id_(id), sym_(sym), qty_(qty), is_buy_(is_buy), state_(OrderState::New) {}

       void execute(ISession& session) override;
       void cancel(ISession& session)  override;
       void serialize(BinaryLogger& log) const override;

       ClOrdId    id()     const noexcept override { return id_; }
       Symbol     symbol() const noexcept override { return sym_; }
       OrderState state()  const noexcept override { return state_; }
       uint32_t   qty()    const noexcept          { return qty_; }
       bool       isBuy()  const noexcept          { return is_buy_; }

       void setState(OrderState s) noexcept { state_ = s; }

   private:
       ClOrdId    id_;
       Symbol     sym_;
       uint32_t   qty_;
       bool       is_buy_;
       OrderState state_;
   };
   ```
   In a corresponding market_order.cpp: execute() calls session.send(*this) and sets state to PendingAck.
   cancel() calls session.cancel(id_) and sets state to PendingCancel.
   serialize() writes id_, sym_, qty_, is_buy_, state_ as raw bytes to log.

3. oms/pending_queue.hpp — FIFO queue of IOrder* waiting for ack.
   ```cpp
   #pragma once
   #include <deque>
   #include "../interfaces/i_order.hpp"

   class PendingQueue {
   public:
       void push(IOrder* order)              { queue_.push_back(order); }
       IOrder* front() const noexcept        { return queue_.empty() ? nullptr : queue_.front(); }
       void    pop()   noexcept              { if (!queue_.empty()) queue_.pop_front(); }
       bool    empty() const noexcept        { return queue_.empty(); }
       std::size_t size() const noexcept     { return queue_.size(); }
   private:
       std::deque<IOrder*> queue_;
   };
   ```

4. oms/execution_report.hpp + oms/execution_report.cpp — Handles inbound ExecutionReport from venue.
   execution_report.hpp:
   ```cpp
   #pragma once
   #include <cstdint>
   #include "../interfaces/i_order.hpp"
   #include "order_map.hpp"
   #include "state_machine.hpp"

   enum class ExecType : uint8_t {
       New=0, PartialFill, Fill, Cancelled, Replaced, Rejected, Expired
   };

   struct ExecutionReport {
       ClOrdId  cl_ord_id;
       uint64_t exec_id;
       ExecType exec_type;
       uint32_t leaves_qty;
       uint32_t cum_qty;
       double   avg_px;
   };

   class ExecutionReportHandler {
   public:
       explicit ExecutionReportHandler(OrderMap& map) : map_(map) {}
       void onReport(const ExecutionReport& rpt) noexcept;
   private:
       OrderMap& map_;
   };
   ```
   execution_report.cpp: onReport() looks up cl_ord_id in map, maps ExecType to target OrderState,
   calls StateMachine::validate(current, target), if valid calls order->setState(target).
   On invalid transition: log "WARN: illegal transition" to stderr (no throw).
   ExecType → OrderState mapping:
     New         → Acked
     PartialFill → PartialFill
     Fill        → Filled
     Cancelled   → Cancelled
     Replaced    → Acked
     Rejected    → Rejected
     Expired     → Cancelled
```

- [ ] **Verify `// INTERN: DEV-001` comment exists in state_machine.cpp**
- [ ] **Verify PendingAck→PendingCancel is NOT in the valid transition list**

---

### Task 4: Agent A4 — risk/

**Files:**
- Modify: `risk/position_tracker.cpp`
- Modify: `risk/pnl_calculator.cpp`
- Modify: `risk/pre_trade_checks.hpp` + `risk/pre_trade_checks.cpp`
- Modify: `risk/kill_switch.hpp`
- Create: `risk/checks/rate_limit_check.hpp` (STUB ONLY)

- [ ] **Dispatch agent with this exact prompt:**

```
You are implementing the risk/ module of a C++17 trading system emulator.
Base directory: C:\Users\paulo\Desktop\Repositories\dev_emulate

Read ALL files in:
  risk/         (all stubs including checks/)
  interfaces/   (all .hpp)
  market_data/  (md_message.hpp only)

RULES: C++17, no exceptions, [[nodiscard]], snake_case, #pragma once, no raw new/delete.
End every file with: // AGENT: done
SEED TWO BUGS as instructed below.

IMPLEMENT:

1. risk/position_tracker.cpp — implement all declared methods.
   - onFill(sym, signed_qty, fill_price):
     positions_[sym].net_qty += signed_qty (positive=long, negative=short).
     Update avg_cost using VWAP formula:
       if adding to position: new_avg = (old_qty*old_avg + |delta|*fill_price) / new_qty
       if reducing: avg_cost unchanged.
   - notionalExposure(sym): return abs(net_qty) * mark_price. If no mark_price, use avg_cost.
   - onBook(msg): if msg.type==Add, update positions_[sym].mark_price = msg.price (best estimate).
   - onTrade(msg): update positions_[msg.symbol].mark_price = msg.price.

2. risk/pnl_calculator.cpp — implement all declared methods.
   SEED BUG: use int32_t for internal PnL accumulation.
   ```cpp
   // INTERN: DEV-004 — PnL drifts on large positions. Hint: check the accumulator type.
   void PnlCalculator::onFill(uint32_t symbol, double qty, double price, bool is_buy) noexcept {
       int32_t scaled = static_cast<int32_t>(qty * price * 1e4);  // BUG: overflows on large notional
       if (is_buy)  realized_pnl_ -= static_cast<double>(scaled) / 1e4;
       else         realized_pnl_ += static_cast<double>(scaled) / 1e4;
   }
   ```
   onBook(msg): unrealized_pnl_ += (msg.price - last_mark_[msg.symbol]) * open_qty_[msg.symbol].
   Update last_mark_[msg.symbol] = msg.price.
   onTrade: same as onBook but use msg.price.
   Add private members: std::unordered_map<uint32_t,double> last_mark_, open_qty_.

3. risk/kill_switch.hpp — KillSwitch class (not check — this is the state holder).
   ```cpp
   #pragma once
   #include <atomic>
   class KillSwitch {
   public:
       void arm()    noexcept { armed_.store(true,  std::memory_order_release); }
       void disarm() noexcept { armed_.store(false, std::memory_order_release); }
       bool isArmed() const noexcept { return armed_.load(std::memory_order_acquire); }
   private:
       std::atomic<bool> armed_{false};
   };
   ```

4. risk/pre_trade_checks.hpp + risk/pre_trade_checks.cpp — Aggregate pre-trade validator.
   pre_trade_checks.hpp:
   ```cpp
   #pragma once
   #include "../interfaces/i_risk_check.hpp"
   #include "risk_pipeline.hpp"

   // Convenience wrapper: builds a standard pre-trade pipeline.
   // Usage: PreTradeChecks ptc(max_pos, max_notional); ptc.run(order, ctx);
   class PreTradeChecks {
   public:
       PreTradeChecks(double max_position, double max_notional);
       [[nodiscard]] RiskResult run(const IOrder& order, const RiskContext& ctx) noexcept;
       const char* lastFailure() const noexcept;
   private:
       RiskPipeline pipeline_;
       // checks stored by value so PreTradeChecks owns them
       // NOTE: rate limiter added via DEV-005
   };
   ```
   pre_trade_checks.cpp: constructor builds pipeline with PositionCheck(max_position),
   NotionalCheck(max_notional), KillSwitchCheck. run() delegates to pipeline_.run().

5. risk/checks/rate_limit_check.hpp — STUB ONLY.
   ```cpp
   #pragma once
   #include "../../interfaces/i_risk_check.hpp"
   // INTERN: DEV-005 — Implement token-bucket rate limiter here.
   // Register it in risk/pre_trade_checks.cpp after PositionCheck.
   // Target: reject orders exceeding max_rate_per_sec.
   // Hint: token bucket replenishes at max_rate_per_sec tokens/sec.
   //       Consume 1 token per order. Bucket capacity = max_rate_per_sec.
   class RateLimitCheck final : public IRiskCheck {
   public:
       explicit RateLimitCheck(uint32_t max_rate_per_sec);
       RiskResult check(const IOrder& order, const RiskContext& ctx) noexcept override;
       const char* name() const noexcept override { return "RateLimitCheck"; }
   private:
       uint32_t max_rate_;
       // TODO: token bucket state
   };
   // AGENT: done
   ```
```

- [ ] **Verify `// INTERN: DEV-004` and `int32_t scaled` exist in pnl_calculator.cpp**
- [ ] **Verify `// INTERN: DEV-005` exists in rate_limit_check.hpp**

---

### Task 5: Agent A5 — strategy/

**Files:**
- Modify: `strategy/execution_algo.hpp` + `strategy/execution_algo.cpp`
- Modify: `strategy/alpha_model.hpp`
- Modify: `strategy/signal.hpp`
- Create: `strategy/algos/vwap_algo.hpp` (STUB ONLY)

- [ ] **Dispatch agent with this exact prompt:**

```
You are implementing the strategy/ module of a C++17 trading system emulator.
Base directory: C:\Users\paulo\Desktop\Repositories\dev_emulate

Read ALL files in:
  strategy/         (all stubs including algos/)
  interfaces/       (all .hpp)
  market_data/      (md_message.hpp)

RULES: C++17, no exceptions, [[nodiscard]], snake_case, #pragma once, no raw new/delete.
End every file with: // AGENT: done
SEED ONE STUB as instructed below.

IMPLEMENT:

1. strategy/signal.hpp — Signal types passed from AlphaModel to EventLoop.
   ```cpp
   #pragma once
   #include <cstdint>
   enum class SignalType : uint8_t {
       None, BuyAlpha, SellAlpha, NeutralAlpha, UrgentBuy, UrgentSell
   };
   struct Signal {
       SignalType type     = SignalType::None;
       double     strength = 0.0;   // 0.0 – 1.0
       uint32_t   symbol   = 0;
       uint64_t   ts_ns    = 0;
   };
   ```

2. strategy/alpha_model.hpp — Generates alpha signals from book state.
   ```cpp
   #pragma once
   #include "signal.hpp"
   #include "../market_data/md_message.hpp"
   #include <unordered_map>

   class AlphaModel {
   public:
       // Called on every book update — returns signal if threshold crossed.
       [[nodiscard]] Signal onBook(const MDMessage& msg) noexcept;

       // Configurable alpha threshold
       void setThreshold(double t) noexcept { threshold_ = t; }

   private:
       double threshold_ = 0.02;   // 2bps default
       std::unordered_map<uint32_t, double> prev_mid_;

       double computeMidMove(uint32_t sym, double new_mid) noexcept;
   };
   ```
   alpha_model.cpp (create this file):
   onBook(): if msg.type != Add, return {None}. Compute new_mid from msg.price.
   delta = computeMidMove(sym, new_mid). If delta > threshold_: BuyAlpha, strength=delta/threshold_.
   If delta < -threshold_: SellAlpha. Else: None.
   computeMidMove: delta = new_mid - prev_mid_[sym]; prev_mid_[sym] = new_mid; return delta.

3. strategy/execution_algo.hpp + strategy/execution_algo.cpp — Base class for algos.
   execution_algo.hpp:
   ```cpp
   #pragma once
   #include "../interfaces/i_execution_algo.hpp"
   #include "../interfaces/i_session.hpp"
   #include "../risk/risk_pipeline.hpp"

   // Base for TWAP, VWAP, etc.
   // Handles common state: session ref, filled qty, best bid/ask tracking.
   class ExecutionAlgoBase : public IExecutionAlgo {
   public:
       ExecutionAlgoBase(ISession& session, uint32_t total_qty)
           : session_(session), total_qty_(total_qty) {}

       void onBook(const MDMessage& msg) noexcept override;
       void onFill(const FillEvent& fill) override;
       void onSessionDown() override { session_down_ = true; }

       uint32_t filledQty()   const noexcept { return filled_qty_; }
       uint32_t remainingQty() const noexcept { return total_qty_ - filled_qty_; }
       double   bestBid()     const noexcept { return best_bid_; }
       double   bestAsk()     const noexcept { return best_ask_; }
       bool     isSessionDown() const noexcept { return session_down_; }

   protected:
       ISession& session_;
       uint32_t  total_qty_;
       uint32_t  filled_qty_  = 0;
       double    best_bid_    = 0.0;
       double    best_ask_    = 0.0;
       bool      session_down_ = false;
   };
   ```
   execution_algo.cpp: onBook updates best_bid_/best_ask_ from msg.
   onFill: filled_qty_ += fill.filled_qty.

4. strategy/algos/vwap_algo.hpp — STUB ONLY.
   ```cpp
   #pragma once
   #include "../execution_algo.hpp"
   // INTERN: DEV-003 — Implement VWAP algo here after writing your design doc (DEV-002).
   //
   // VWAP slices a parent order proportional to observed market volume in each time bucket.
   // Reference: TwapAlgo in strategy/algos/twap_algo.hpp divides equally — VWAP weights by volume.
   //
   // Required interface (must match IExecutionAlgo):
   //   void onBook(const MDMessage&)  override;
   //   void onFill(const FillEvent&)  override;
   //   void onSignal(double alpha)    override;   // fires on slice timer
   //   void onSessionDown()           override;
   //
   // Constructor params to support:
   //   VwapAlgo(ISession& session, uint32_t total_qty, uint32_t num_buckets, uint64_t bucket_duration_ns)
   class VwapAlgo final : public ExecutionAlgoBase {
   public:
       VwapAlgo(ISession& session, uint32_t total_qty,
                uint32_t num_buckets, uint64_t bucket_duration_ns);
       void onBook  (const MDMessage&) noexcept override { /* INTERN: implement */ }
       void onFill  (const FillEvent& f) override { ExecutionAlgoBase::onFill(f); }
       void onSignal(double /*alpha*/)   override { /* INTERN: implement */ }
       void onSessionDown()              override { ExecutionAlgoBase::onSessionDown(); }
   private:
       uint32_t num_buckets_;
       uint64_t bucket_dur_ns_;
       // INTERN: add volume tracking state here
   };
   // AGENT: done
   ```
```

- [ ] **Verify `// INTERN: DEV-003` exists in vwap_algo.hpp**
- [ ] **Verify twap_algo.hpp is untouched**

---

### Task 6: Agent A6 — infra/

**Files:**
- Modify: `infra/threading/spsc_queue.hpp`
- Modify: `infra/threading/mpsc_queue.hpp`
- Modify: `infra/threading/busy_spin.hpp`
- Modify: `infra/threading/cpu_affinity.hpp`
- Modify: `infra/memory/arena.hpp`
- Modify: `infra/memory/pool_allocator.hpp`
- Modify: `infra/memory/huge_pages.hpp`
- Modify: `infra/time/tsc_clock.hpp`
- Modify: `infra/time/timer_wheel.hpp`
- Modify: `infra/time/ptp_sync.hpp`
- Modify: `infra/logging/binary_logger.hpp`
- Modify: `infra/logging/async_logger.hpp` + `infra/logging/async_logger.cpp`
- Modify: `infra/logging/log_replay.hpp`
- Modify: `infra/config/config_loader.hpp` + `infra/config/config_loader.cpp`
- Modify: `infra/config/symbol_universe.hpp`
- Modify: `strategy/event_loop.hpp` (ADD SEED ONLY — see below)

- [ ] **Dispatch agent with this exact prompt:**

```
You are implementing the infra/ module of a C++17 trading system emulator.
Base directory: C:\Users\paulo\Desktop\Repositories\dev_emulate

Read ALL files in:
  infra/        (all subdirectories)
  strategy/     (event_loop.hpp — you will add one comment to it)
  interfaces/   (all .hpp)

RULES: C++17, no exceptions, [[nodiscard]], snake_case, #pragma once, no raw new/delete.
End every file with: // AGENT: done
SEED ONE COMMENT in event_loop.hpp as instructed.

IMPLEMENT (all header-only unless noted):

1. infra/threading/spsc_queue.hpp — Lock-free single-producer single-consumer queue.
   - Template<typename T, std::size_t Capacity> (Capacity must be power of 2).
   - Internal: std::array<T, Capacity> buffer_, std::atomic<std::size_t> head_{0}, tail_{0}.
   - push(const T& val) noexcept → bool (false if full).
   - pop(T& val) noexcept → bool (false if empty).
   - empty() const noexcept → bool.
   - size() const noexcept → approximate size (head-tail).
   - Memory order: push uses release on tail, pop uses acquire on head.
   - Align head_ and tail_ to separate cache lines with alignas(64).

2. infra/threading/mpsc_queue.hpp — Lock-free multi-producer single-consumer (Michael-Scott style).
   - Template<typename T>.
   - Node: struct Node { T data; std::atomic<Node*> next{nullptr}; };
   - push(T val): allocate node (new), append to tail with CAS.
   - pop(T& val): dequeue from head, return false if empty.
   - ~MpscQueue(): drain and delete all nodes.

3. infra/threading/busy_spin.hpp — Busy-spin pause utilities (header-only).
   - pause() noexcept: inline asm "pause" on x86, std::this_thread::yield() fallback.
   - spinUntil(std::function<bool()> pred, uint32_t max_spins=1000) → bool.

4. infra/threading/cpu_affinity.hpp — CPU pinning (header-only).
   - setAffinity(int cpu_id) noexcept → bool.
   - On Windows: use SetThreadAffinityMask.
   - On Linux: use pthread_setaffinity_np.
   - getNumCores() noexcept → uint32_t.

5. infra/memory/arena.hpp — Bump-pointer arena allocator (header-only).
   - Template<std::size_t Size>.
   - allocate<T>(std::size_t n=1) → T* (bump ptr, no dealloc).
   - reset() noexcept: reset bump pointer to start.
   - bytesUsed() const noexcept → std::size_t.
   - Backing store: alignas(64) std::array<uint8_t, Size> buf_.

6. infra/memory/pool_allocator.hpp — Fixed-size object pool (header-only).
   - Template<typename T, std::size_t PoolSize>.
   - allocate() → T* (from free list).
   - deallocate(T* ptr) noexcept.
   - Free list: intrusive linked list inside unused objects (union trick).
   - Owns backing store: alignas(alignof(T)) std::array<storage_t, PoolSize>.

7. infra/memory/huge_pages.hpp — Huge page hints (header-only, best-effort).
   - madviseHuge(void* ptr, std::size_t len) noexcept → bool.
   - On Linux: calls madvise(ptr, len, MADV_HUGEPAGE).
   - On Windows/other: returns false (no-op).

8. infra/time/tsc_clock.hpp — RDTSC-based nanosecond clock (header-only).
   - rdtsc() noexcept → uint64_t (inline asm or __rdtsc()).
   - struct TscClock { uint64_t nowNs() const noexcept; };
   - Calibrate: measure TSC ticks per second against std::chrono::steady_clock at construction.
   - Store ns_per_tick_ (double), offset_ns_ (uint64_t).
   - nowNs(): return static_cast<uint64_t>(rdtsc() * ns_per_tick_) + offset_ns_.

9. infra/time/timer_wheel.hpp — Hierarchical timing wheel for scheduled callbacks (header-only).
   - Single-level wheel, 1024 slots, 1ms tick resolution.
   - schedule(uint64_t delay_ns, std::function<void()> cb) — places cb in slot.
   - tick(uint64_t now_ns) — fires all callbacks due by now_ns.
   - Uses std::vector<std::function<void()>> per slot.

10. infra/time/ptp_sync.hpp — PTP/GPS time sync stub (header-only).
    - struct PtpClock { uint64_t nowNs() const noexcept; bool isSynced() const noexcept; };
    - Falls back to std::chrono::system_clock if not synced.
    - isSynced() always returns false in stub (no hardware).

11. infra/logging/binary_logger.hpp — Lock-free binary logger (header-only).
    - write(const void* data, std::size_t len) noexcept — memcpy into ring buffer.
    - Ring buffer: alignas(64) std::array<uint8_t, BufferSize> buf_ (Template param, default 1MB).
    - write_pos_ and read_pos_ as std::atomic<uint64_t>.
    - Overflow: drop oldest (advance read_pos_) — log to stderr "WARN: logger overflow".

12. infra/logging/async_logger.hpp + async_logger.cpp — Async file logger.
    async_logger.hpp:
    ```cpp
    #pragma once
    #include <string>
    #include <thread>
    #include <atomic>
    #include "binary_logger.hpp"

    class AsyncLogger {
    public:
        explicit AsyncLogger(const std::string& path, std::size_t flush_interval_ms = 100);
        ~AsyncLogger();
        void log(const void* data, std::size_t len) noexcept;
        void flush() noexcept;
        void stop() noexcept;
    private:
        BinaryLogger<> ring_;
        std::thread    worker_;
        std::atomic<bool> running_{true};
        std::string    path_;
        std::size_t    flush_ms_;
        void workerLoop();
    };
    ```
    async_logger.cpp: workerLoop sleeps flush_interval_ms, drains ring_ to file via fwrite.
    Constructor launches workerLoop thread. Destructor calls stop() then join().

13. infra/logging/log_replay.hpp — Replays a binary log file (header-only).
    - LogReplay(const std::string& path).
    - next(void* buf, std::size_t max_len) → std::size_t (bytes read, 0=EOF).
    - Reads length-prefixed records from file.

14. infra/config/config_loader.hpp + config_loader.cpp — JSON config loader.
    config_loader.hpp:
    ```cpp
    #pragma once
    #include <string>
    #include <unordered_map>
    #include <stdexcept>

    class ConfigLoader {
    public:
        explicit ConfigLoader(const std::string& path);
        [[nodiscard]] std::string get(const std::string& key) const;
        [[nodiscard]] int         getInt(const std::string& key) const;
        [[nodiscard]] double      getDouble(const std::string& key) const;
        [[nodiscard]] bool        has(const std::string& key) const noexcept;
    private:
        std::unordered_map<std::string, std::string> values_;
        void parseJson(const std::string& content);
    };
    ```
    config_loader.cpp: parseJson handles flat key:value JSON (no nested objects needed).
    Extracts "key": "value" and "key": number pairs. No external JSON library.

15. infra/config/symbol_universe.hpp — Symbol ID ↔ ticker mapping (header-only).
    ```cpp
    #pragma once
    #include <string>
    #include <unordered_map>
    #include <cstdint>
    class SymbolUniverse {
    public:
        void add(uint32_t id, std::string ticker) { id_to_ticker_[id] = ticker; ticker_to_id_[ticker] = id; }
        [[nodiscard]] std::string tickerOf(uint32_t id) const;
        [[nodiscard]] uint32_t    idOf(const std::string& ticker) const;
        [[nodiscard]] bool        has(uint32_t id) const noexcept { return id_to_ticker_.count(id) > 0; }
    private:
        std::unordered_map<uint32_t, std::string> id_to_ticker_;
        std::unordered_map<std::string, uint32_t> ticker_to_id_;
    };
    ```

16. SEED in strategy/event_loop.hpp — add this comment to the EventLoop class private section:
    ```cpp
    // INTERN: DEV-007 — EventLoop currently has no internal queue.
    // Callers invoke onBook() synchronously from the feed thread.
    // Wire in SpscQueue<MDMessage, 4096> from infra/threading/spsc_queue.hpp
    // so the feed thread pushes and the strategy thread pops.
    // This decouples market data ingestion from strategy execution.
    ```
```

- [ ] **Verify SPSC, MPSC, Arena, PoolAllocator, TscClock, TimerWheel, AsyncLogger, ConfigLoader all written**
- [ ] **Verify `// INTERN: DEV-007` exists in event_loop.hpp**

---

### Task 7: Agent A7 — connectivity/

**Files:**
- Modify/Create all files under `connectivity/nasdaq/`, `connectivity/nyse/`, `connectivity/cboe/`
- Modify: `connectivity/session_manager.hpp` + `connectivity/session_manager.cpp`

- [ ] **Dispatch agent with this exact prompt:**

```
You are implementing the connectivity/ module of a C++17 trading system emulator.
Base directory: C:\Users\paulo\Desktop\Repositories\dev_emulate

Read ALL files in:
  connectivity/   (all stubs and subdirectories)
  interfaces/     (all .hpp)
  protocol/       (itch_messages.hpp, ouch_messages.hpp, fix_codec.hpp, wire_utils.hpp)
  market_data/    (md_message.hpp, normalizer.hpp)

RULES: C++17, no exceptions, [[nodiscard]], snake_case, #pragma once, no raw new/delete.
No seeded bugs in this module — write everything fully correct.
End every file with: // AGENT: done

NOTE: This is a SIMULATION. No real sockets. Use std::function callbacks and
in-memory buffers to simulate send/receive. All "socket" operations are stubs
that record calls for testing.

IMPLEMENT:

1. connectivity/nasdaq/ouch_session.hpp + ouch_session.cpp — Simulated NASDAQ OUCH session.
   - Implements ISession.
   - Constructor: OuchSession(std::string host, uint16_t port).
   - connect(): sets connected_=true, logs "OUCH connected to host:port".
   - disconnect(): sets connected_=false.
   - send(const IOrder&): encodes to ouch::EnterOrder, calls onSend_ callback (std::function<void(std::vector<uint8_t>)>).
   - cancel(ClOrdId): encodes to ouch::CancelOrder, calls onSend_.
   - cancelReplace(ClOrdId, double, uint32_t): encodes to ouch::ReplaceOrder, calls onSend_.
   - setSendCallback(std::function<void(std::vector<uint8_t>)> cb): registers callback.
   - simulateInbound(const std::vector<uint8_t>& msg): decodes inbound OUCH msg, fires onAccepted_/onExecuted_/onCanceled_ callbacks.
   - All callback setters: setOnAccepted, setOnExecuted, setOnCanceled, setOnRejected.

2. connectivity/nasdaq/itch_parser.hpp + itch_parser.cpp — Parses raw ITCH 5.0 byte stream.
   - parse(const uint8_t* buf, std::size_t len) → parses first complete message, returns bytes consumed.
   - Dispatches to registered callbacks by msg_type byte.
   - setOnAddOrder(std::function<void(const itch::AddOrder&)>).
   - setOnOrderExecuted(std::function<void(const itch::OrderExecuted&)>).
   - setOnOrderCancel(std::function<void(const itch::OrderCancel&)>).
   - setOnOrderDelete(std::function<void(const itch::OrderDelete&)>).
   - setOnOrderReplace(std::function<void(const itch::OrderReplace&)>).
   - setOnTrade(std::function<void(const itch::Trade&)>).
   - Handles byte-swapping via wire_utils.hpp for all numeric fields.

3. connectivity/nasdaq/moldudp_receiver.hpp — MoldUDP64 framing (header-only stub).
   - struct MoldUDP64Header { char session[10]; uint64_t seq_num; uint16_t msg_count; };
   - parse(const uint8_t* buf, std::size_t len, std::function<void(const uint8_t*, std::size_t, uint64_t)> on_msg).
   - Iterates message count, calls on_msg for each with payload and seq_num.

4. connectivity/nyse/fix_session.hpp + fix_session.cpp — Simulated NYSE FIX session.
   - Implements ISession.
   - Uses fix::encode/decode from protocol/fix_codec.hpp.
   - send(const IOrder&): builds fix::newOrderSingle, encodes, calls onSend_.
   - cancel/cancelReplace: builds corresponding FIX messages.
   - simulateInbound(const std::string& raw_fix): decodes, dispatches to onExecReport_.
   - seq_num_ (uint32_t): auto-increments per message sent.

5. connectivity/nyse/pillar_feed.hpp + pillar_feed.cpp — NYSE Pillar market data (simplified).
   - Simulates the Pillar binary feed with Add/Modify/Delete/Trade messages.
   - struct PillarAdd    { uint32_t security_id; uint64_t order_id; char side; uint32_t qty; uint32_t price; };
   - struct PillarModify { uint32_t security_id; uint64_t order_id; uint32_t new_qty; uint32_t new_price; };
   - struct PillarDelete { uint32_t security_id; uint64_t order_id; };
   - struct PillarTrade  { uint32_t security_id; uint32_t qty; uint32_t price; char aggressor; };
   - PillarFeedParser: parse(const uint8_t*, std::size_t) with typed callbacks (same pattern as itch_parser).

6. connectivity/cboe/boe_session.hpp + boe_session.cpp — CBOE BOE order session.
   - Implements ISession.
   - BOE (Binary Order Entry): simplified version with NewOrder, CancelOrder, ReplaceOrder structs.
   - struct BoeNewOrder { uint8_t msg_type=0x38; char cl_ord_id[20]; char side; uint32_t qty; uint32_t price; };
   - struct BoeCancelOrder { uint8_t msg_type=0x39; char orig_cl_ord_id[20]; };
   - Simulate send via onSend_ callback. simulateInbound for acks.

7. connectivity/cboe/pitch_parser.hpp + pitch_parser.cpp — CBOE PITCH market data.
   - Similar to itch_parser but for CBOE PITCH 2.x format.
   - struct PitchAdd { char msg_type='A'; uint64_t timestamp; uint64_t order_id; char side; uint32_t qty; char symbol[6]; uint32_t price; };
   - struct PitchExecuted { char msg_type='E'; uint64_t timestamp; uint64_t order_id; uint32_t executed_qty; uint64_t match_id; };
   - struct PitchDelete { char msg_type='D'; uint64_t timestamp; uint64_t order_id; };
   - parse(const uint8_t*, std::size_t) with typed callbacks.

8. connectivity/session_manager.hpp + session_manager.cpp — Manages multiple sessions.
   - Holds map<std::string, ISession*> sessions_ (venue_name → session).
   - registerSession(std::string name, ISession* s): add to map.
   - getSession(const std::string& name) → ISession*.
   - connectAll() / disconnectAll(): iterate and call connect()/disconnect().
   - heartbeat(): call each session's isConnected(); reconnect if false.
   - allConnected() const noexcept → bool.
```

- [ ] **Verify all connectivity/ files written with `// AGENT: done`**

---

### Task 8: Agent A8 — telemetry/

**Files:**
- Modify: `telemetry/metrics.hpp` + `telemetry/metrics.cpp`
- Modify: `telemetry/latency_probe.hpp`
- Modify: `telemetry/health_reporter.hpp` + `telemetry/health_reporter.cpp`

- [ ] **Dispatch agent with this exact prompt:**

```
You are implementing the telemetry/ module of a C++17 trading system emulator.
Base directory: C:\Users\paulo\Desktop\Repositories\dev_emulate

Read ALL files in:
  telemetry/    (all stubs)
  infra/time/   (tsc_clock.hpp)

RULES: C++17, no exceptions, [[nodiscard]], snake_case, #pragma once, no raw new/delete.
No seeded bugs — write everything fully correct.
End every file with: // AGENT: done

IMPLEMENT:

1. telemetry/latency_probe.hpp — Nanosecond latency measurement (header-only).
   ```cpp
   #pragma once
   #include <array>
   #include <algorithm>
   #include <cstdint>
   #include <cstddef>

   template<std::size_t MaxSamples = 100000>
   class LatencyProbe {
   public:
       void record(uint64_t latency_ns) noexcept {
           if (count_ < MaxSamples) samples_[count_++] = latency_ns;
       }
       void reset() noexcept { count_ = 0; }
       std::size_t count() const noexcept { return count_; }

       [[nodiscard]] uint64_t percentile(double p) noexcept {
           if (count_ == 0) return 0;
           std::sort(samples_.begin(), samples_.begin() + count_);
           std::size_t idx = static_cast<std::size_t>(p / 100.0 * (count_ - 1));
           return samples_[idx];
       }
       [[nodiscard]] uint64_t p50()  noexcept { return percentile(50.0); }
       [[nodiscard]] uint64_t p95()  noexcept { return percentile(95.0); }
       [[nodiscard]] uint64_t p99()  noexcept { return percentile(99.0); }
       [[nodiscard]] uint64_t p999() noexcept { return percentile(99.9); }
       [[nodiscard]] uint64_t min()  noexcept { if (!count_) return 0; return *std::min_element(samples_.begin(), samples_.begin()+count_); }
       [[nodiscard]] uint64_t max()  noexcept { if (!count_) return 0; return *std::max_element(samples_.begin(), samples_.begin()+count_); }

   private:
       std::array<uint64_t, MaxSamples> samples_{};
       std::size_t count_ = 0;
   };
   ```

2. telemetry/metrics.hpp + metrics.cpp — Named counters and gauges.
   metrics.hpp:
   ```cpp
   #pragma once
   #include <string>
   #include <unordered_map>
   #include <atomic>
   #include <vector>

   class Metrics {
   public:
       static Metrics& instance() noexcept;

       void increment(const std::string& name, uint64_t delta=1) noexcept;
       void gauge(const std::string& name, double value) noexcept;
       void reset() noexcept;

       [[nodiscard]] uint64_t counter(const std::string& name) const noexcept;
       [[nodiscard]] double   gaugeValue(const std::string& name) const noexcept;

       // Returns all counter names (for reporting)
       [[nodiscard]] std::vector<std::string> counterNames() const;

   private:
       std::unordered_map<std::string, std::atomic<uint64_t>> counters_;
       std::unordered_map<std::string, double>                gauges_;
       mutable std::mutex mu_;
   };
   ```
   metrics.cpp: implement singleton, thread-safe increment/gauge/reset.

3. telemetry/health_reporter.hpp + health_reporter.cpp — Periodic status dump.
   health_reporter.hpp:
   ```cpp
   #pragma once
   #include <functional>
   #include <thread>
   #include <atomic>
   #include <chrono>
   #include "metrics.hpp"

   class HealthReporter {
   public:
       explicit HealthReporter(std::chrono::milliseconds interval = std::chrono::seconds(5));
       ~HealthReporter();
       void start();
       void stop() noexcept;
       void setReportCallback(std::function<void(const std::string&)> cb) { cb_ = std::move(cb); }
   private:
       std::chrono::milliseconds interval_;
       std::thread               worker_;
       std::atomic<bool>         running_{false};
       std::function<void(const std::string&)> cb_;
       void loop();
       std::string buildReport() const;
   };
   ```
   health_reporter.cpp: loop() sleeps interval_, calls buildReport(), fires cb_.
   buildReport(): formats all Metrics counters as "name: value\n" lines.
```

- [ ] **Verify LatencyProbe, Metrics, HealthReporter all written with `// AGENT: done`**

---

### Task 9: Agent A9 — tests/ + bench/

**Files:**
- Create: `tests/CMakeLists.txt`
- Create: `tests/oms/test_state_machine.cpp` (includes intentionally failing test)
- Create: `tests/oms/test_execution_report.cpp`
- Create: `tests/market_data/test_book_builder.cpp`
- Create: `tests/market_data/test_conflator.cpp`
- Create: `tests/risk/test_pnl_calculator.cpp`
- Create: `tests/risk/test_position_tracker.cpp`
- Create: `tests/risk/test_risk_pipeline.cpp`
- Create: `tests/protocol/test_fix_codec.cpp`
- Create: `tests/infra/test_spsc_queue.cpp`
- Create: `tests/integration/test_oms_risk_loop.cpp`
- Create: `bench/book_builder_bench.cpp`
- Create: `bench/order_map_bench.cpp`
- Create: `bench/spsc_queue_bench.cpp`

- [ ] **Dispatch agent with this exact prompt:**

```
You are writing tests and benchmarks for a C++17 trading system emulator.
Base directory: C:\Users\paulo\Desktop\Repositories\dev_emulate

Read ALL files in:
  interfaces/   (all .hpp)
  oms/          (state_machine.hpp, order_map.hpp, execution_report.hpp, orders/market_order.hpp, pending_queue.hpp)
  market_data/  (book.hpp, book_builder.hpp, conflator.hpp, normalizer.hpp, md_message.hpp)
  risk/         (position_tracker.hpp, pnl_calculator.hpp, risk_pipeline.hpp, checks/)
  protocol/     (fix_codec.hpp, itch_messages.hpp, ouch_messages.hpp, wire_utils.hpp)
  infra/threading/ (spsc_queue.hpp)
  strategy/     (event_loop.hpp)

RULES: C++17, GTest (assume it's available as #include <gtest/gtest.h>).
End every file with: // AGENT: done
SEED ONE FAILING TEST as instructed below.

WRITE:

1. tests/CMakeLists.txt:
   ```cmake
   add_executable(trading_tests
       oms/test_state_machine.cpp
       oms/test_execution_report.cpp
       market_data/test_book_builder.cpp
       market_data/test_conflator.cpp
       risk/test_pnl_calculator.cpp
       risk/test_position_tracker.cpp
       risk/test_risk_pipeline.cpp
       protocol/test_fix_codec.cpp
       infra/test_spsc_queue.cpp
       integration/test_oms_risk_loop.cpp
   )
   target_link_libraries(trading_tests PRIVATE trading_core GTest::GTest GTest::Main)
   add_test(NAME trading_tests COMMAND trading_tests)
   ```

2. tests/oms/test_state_machine.cpp — Tests for StateMachine::validate().
   WRITE ALL valid transitions as passing tests.
   SEED ONE FAILING TEST:
   ```cpp
   // This test is intentionally failing — DEV-001
   // INTERN: DEV-001 — This transition should be legal. Fix state_machine.cpp to make it pass.
   TEST(StateMachine, PendingAckCanBeCancelReplaced) {
       EXPECT_TRUE(StateMachine::validate(OrderState::PendingAck, OrderState::PendingCancel));
   }
   ```
   Also write tests for all toString() values.

3. tests/oms/test_execution_report.cpp — Tests for ExecutionReportHandler.
   - Test: ExecType::Fill transitions order to Filled.
   - Test: ExecType::Cancelled transitions order to Cancelled.
   - Test: ExecType::Rejected transitions order to Rejected.
   - Test: invalid ExecType on wrong state does NOT crash (noexcept guarantee).
   Use a concrete MarketOrder as the test subject.

4. tests/market_data/test_book_builder.cpp — Tests for BookBuilder.
   - Test: onAdd inserts into correct side (bid vs ask).
   - Test: onAdd maintains sorted order (bids descending, asks ascending).
   - Test: onCancel reduces qty; removes level when qty reaches 0.
   - Test: onDelete removes order entirely.
   - Test: onReplace moves order to new price level.
   - Test: toMDMessage() returns correct symbol and best bid price.
   Use itch::AddOrder, itch::OrderCancel etc. to drive the builder.

5. tests/market_data/test_conflator.cpp — Tests for Conflator.
   - Test: shouldPass() returns true for first message.
   - Test: shouldPass() rate-limits at configured rate.
   - Test: different symbols have independent buckets.

6. tests/risk/test_pnl_calculator.cpp — Tests for PnlCalculator.
   - Test: buy then sell same qty → realized PnL = (sell-buy) * qty.
   - Test: onBook updates unrealized PnL correctly.
   - Test (IMPORTANT): large position overflow detection:
   ```cpp
   TEST(PnlCalculator, LargePositionDoesNotOverflow) {
       PnlCalculator calc;
       // 50,000 shares at $500 = $25M notional — int32 holds ~$2M max (scaled by 1e4)
       calc.onFill(1, 50000, 500.0, false);  // sell
       // If int32 overflows, totalPnl() will be wrong
       EXPECT_NEAR(calc.totalPnl(), 25000000.0, 1.0);
   }
   // INTERN: DEV-004 — This test should pass. If it fails, you found the bug.
   ```

7. tests/risk/test_position_tracker.cpp — Tests for PositionTracker.
   - Test: long fill increases net position.
   - Test: short fill decreases net position.
   - Test: round trip (buy then sell same qty) → net position = 0.
   - Test: notionalExposure = abs(net_qty) * mark_price.

8. tests/risk/test_risk_pipeline.cpp — Tests for RiskPipeline + checks.
   - Test: PositionCheck passes when under limit.
   - Test: PositionCheck rejects when over limit.
   - Test: KillSwitchCheck returns HardStop when armed.
   - Test: pipeline short-circuits on first reject.
   - Test: lastFailure() returns name of failing check.

9. tests/protocol/test_fix_codec.cpp — Tests for FIX codec.
   - Test: encode then decode round-trips all fields.
   - Test: newOrderSingle contains expected tags (MsgType=D, Side, OrderQty, Price).
   - Test: executionReport contains OrdStatus and LeavesQty.
   - Test: decode throws on bad checksum.

10. tests/infra/test_spsc_queue.cpp — Tests for SpscQueue.
    - Test: push to full returns false.
    - Test: pop from empty returns false.
    - Test: push N items, pop N items in FIFO order.
    - Test: interleaved push/pop preserves order.
    - Test (threaded): producer pushes 100k items, consumer pops 100k — no data races (use thread sanitizer compatible design).

11. tests/integration/test_oms_risk_loop.cpp — Integration test: OMS → Risk → EventLoop.
    - Build a minimal wired system: MarketOrder + StateMachine + RiskPipeline (PositionCheck) + a mock ISession.
    - Test: order passes risk → execute() called on session.
    - Test: order fails risk → execute() NOT called.
    - Test: fill event updates PositionTracker.
    - MockSession: records calls to send/cancel, returns isConnected=true.

12. bench/book_builder_bench.cpp — Benchmark BookBuilder throughput.
    ```cpp
    // Simple timing benchmark — not Google Benchmark, just std::chrono.
    // Feeds 1,000,000 itch::AddOrder messages and measures time.
    // Prints: "BookBuilder: Xns per message, Y msgs/sec"
    ```

13. bench/order_map_bench.cpp — Benchmark OrderMap insert+lookup.
    - Insert 1M orders, lookup all 1M. Print ns/op.

14. bench/spsc_queue_bench.cpp — Benchmark SpscQueue throughput.
    - Single-threaded: push+pop 10M items. Print ns/op.
    - Two-thread: producer pushes 10M, consumer pops 10M. Print throughput.
```

- [ ] **Verify failing test `PendingAckCanBeCancelReplaced` exists in test_state_machine.cpp**
- [ ] **Verify `LargePositionDoesNotOverflow` test exists in test_pnl_calculator.cpp**

---

## Phase 2 — Audit

### Task 10: Compile audit

**Files:** All modified files

- [ ] **Attempt to build the project:**
```bash
cd "C:/Users/paulo/Desktop/Repositories/dev_emulate"
cmake -B build -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Debug 2>&1 | tail -20
cmake --build build 2>&1 | grep -E "error:|warning:" | head -40
```
Expected: compiles with warnings, no errors.

- [ ] **Verify all 7 holes/seeds exist:**
```bash
grep -r "INTERN: DEV-001" oms/state_machine.cpp
grep -r "INTERN: DEV-004" risk/pnl_calculator.cpp
grep -r "INTERN: DEV-005" risk/checks/rate_limit_check.hpp
grep -r "INTERN: DEV-006" market_data/book_builder.cpp
grep -r "INTERN: DEV-003" strategy/algos/vwap_algo.hpp
grep -r "INTERN: DEV-007" strategy/event_loop.hpp
```

- [ ] **Count lines:**
```bash
find . -name "*.cpp" -o -name "*.hpp" | grep -v build | xargs wc -l | tail -1
```
Expected: 100,000–160,000 total.

- [ ] **Run tests (should show 1 expected failure — DEV-001 test):**
```bash
cd build && ctest --output-on-failure 2>&1 | tail -20
```

- [ ] **Commit:**
```bash
git add -A
git commit -m "feat: agent-generated codebase (~156k lines) with 7 intern ticket seeds"
```

---

## Phase 3 — Documentation

### Task 11: Write 6 bug MD files

**Files:**
- Create: `docs/bugs/bug-001-oms-pending-new.md`
- Create: `docs/bugs/bug-002-pnl-int32-overflow.md`
- Create: `docs/bugs/bug-003-book-std-map-perf.md`
- Create: `docs/bugs/bug-004-vwap-stub.md`
- Create: `docs/bugs/bug-005-rate-limiter-stub.md`
- Create: `docs/bugs/bug-006-spsc-not-wired.md`

- [ ] **Write `docs/bugs/bug-001-oms-pending-new.md`:**
```markdown
---
ticket: DEV-001
file: oms/state_machine.cpp
symptom: Cancel-replace request on a PENDING_NEW order is silently rejected.
         The failing test is: tests/oms/test_state_machine.cpp::PendingAckCanBeCancelReplaced
---

## Hint Tier 1 (vague)
Something about the order lifecycle is incomplete. A valid real-world scenario is not handled.

## Hint Tier 2 (narrows the file)
Look at StateMachine::validate() in oms/state_machine.cpp.
Consider what transitions are legal when an order has been sent but not yet acknowledged.

## Hint Tier 3 (near-exact)
The transition PendingAck → PendingCancel is missing from the validate() switch.
Add it — it's legal because a cancel-replace can arrive before the exchange acks the original.

## Answer (spoiler)
In StateMachine::validate(), add:
  case OrderState::PendingAck:
      return to == OrderState::Acked
          || to == OrderState::Rejected
          || to == OrderState::PendingCancel   // ← ADD THIS
          || to == OrderState::Cancelled;      // ← ADD THIS
```

- [ ] **Write `docs/bugs/bug-002-pnl-int32-overflow.md`:**
```markdown
---
ticket: DEV-004
file: risk/pnl_calculator.cpp
symptom: PnL tracker shows wrong values on large positions. Test LargePositionDoesNotOverflow fails.
         Observable: totalPnl() returns a value far from expected on notional > ~$200k.
---

## Hint Tier 1
A calculation produces a wrong number on large inputs. It's not a logic error — it's a type error.

## Hint Tier 2
Look at PnlCalculator::onFill() in risk/pnl_calculator.cpp.
Focus on how the PnL delta is computed before being added to realized_pnl_.

## Hint Tier 3
`int32_t scaled = static_cast<int32_t>(qty * price * 1e4)` overflows when notional > ~$214k.
int32 max ≈ 2.1 billion. At $500/share × 50,000 shares × 10,000 scale = 25,000,000,000 — overflow.

## Answer (spoiler)
Change: int32_t scaled = static_cast<int32_t>(qty * price * 1e4);
To:     int64_t scaled = static_cast<int64_t>(qty * price * 1e4);
Write the post-mortem to docs/intern-log/day-4-postmortem.md.
```

- [ ] **Write `docs/bugs/bug-003-book-std-map-perf.md`:**
```markdown
---
ticket: DEV-006
file: market_data/book_builder.cpp
symptom: p99 latency spikes under high message rate. Telemetry shows spikes >10μs on book updates.
---

## Hint Tier 1
The system is slow under load, not incorrect. Look at data structures used in the hot path.

## Hint Tier 2
BookBuilder processes every ITCH message. It maintains an internal order lookup.
Think about the complexity of that lookup when order count is large.

## Hint Tier 3
The order lookup uses `std::map<uint64_t, OrderEntry>` — O(log n) per lookup.
With 100k+ live orders, each ITCH message costs a tree traversal. Replace with std::unordered_map.

## Answer (spoiler)
In book_builder.cpp, change:
  std::map<uint64_t, OrderEntry> orders_;
To:
  std::unordered_map<uint64_t, OrderEntry> orders_;
Then run bench/book_builder_bench to verify improvement. Document in docs/intern-log/day-6.md.
```

- [ ] **Write `docs/bugs/bug-004-vwap-stub.md`:**
```markdown
---
ticket: DEV-003 (preceded by DEV-002 design review)
file: strategy/algos/vwap_algo.hpp
symptom: VwapAlgo compiles but does nothing. onBook and onSignal are empty stubs.
---

## Hint Tier 1
This is a feature implementation, not a bug fix. Read the design doc you wrote on Day 2 first.

## Hint Tier 2
TWAP (strategy/algos/twap_algo.hpp) divides total_qty equally across slices.
VWAP should weight each slice proportional to observed volume in that time bucket.

## Hint Tier 3
State you need:
  - Volume observed per bucket: std::array<uint64_t, num_buckets_> bucket_volume_{}
  - Current bucket index: uint32_t current_bucket_ = 0
  - Total volume across all buckets (for weight calculation)
onBook: add msg.qty to bucket_volume_[current_bucket_].
onSignal: compute weight = bucket_volume_[current_bucket_] / total_volume.
          Send slice_qty = static_cast<uint32_t>(remaining_qty * weight).
          Advance current_bucket_.

## Answer (spoiler)
See DEV-002 design doc at docs/design/vwap-algo.md (written on Day 2).
Full implementation should be ~80-120 lines including edge cases (zero volume bucket → uniform slice).
```

- [ ] **Write `docs/bugs/bug-005-rate-limiter-stub.md`:**
```markdown
---
ticket: DEV-005
file: risk/checks/rate_limit_check.hpp, risk/pre_trade_checks.cpp
symptom: No order rate limiting in the risk pipeline. High-frequency bursts pass unchecked.
---

## Hint Tier 1
The risk pipeline is a Chain of Responsibility. Adding a check means adding one file and one line.

## Hint Tier 2
Look at risk/checks/kill_switch_check.hpp and position_check.hpp for the pattern.
Your check needs state that persists across calls (unlike KillSwitchCheck which is stateless).

## Hint Tier 3
Token bucket algorithm:
  tokens_ starts at max_rate_per_sec.
  On each check(): replenish tokens based on elapsed time since last_refill_ns_.
    tokens_ = min(max_rate_, tokens_ + elapsed_sec * max_rate_).
  Consume 1 token. If tokens_ < 1: return Reject.

## Answer (spoiler)
1. Implement RateLimitCheck in risk/checks/rate_limit_check.hpp using token bucket.
2. In risk/pre_trade_checks.cpp constructor, add:
     rate_check_ = std::make_unique<RateLimitCheck>(max_rate_per_sec);
     pipeline_.addCheck(rate_check_.get());
   (between PositionCheck and KillSwitchCheck)
3. Write unit test in tests/risk/test_risk_pipeline.cpp.
```

- [ ] **Write `docs/bugs/bug-006-spsc-not-wired.md`:**
```markdown
---
ticket: DEV-007
file: strategy/event_loop.hpp, infra/threading/spsc_queue.hpp
symptom: EventLoop processes market data synchronously on the feed thread.
         No queue between feed thread and strategy thread — they are coupled.
---

## Hint Tier 1
The system works but isn't production-safe. Two threads are sharing work unsafely.

## Hint Tier 2
Look at infra/threading/spsc_queue.hpp — it exists and is tested.
Look at strategy/event_loop.hpp — it calls algo_.onBook() directly from the feed thread.

## Hint Tier 3
Add SpscQueue<MDMessage, 4096> queue_ to EventLoop.
onBook() (called by feed thread): push to queue_.
New method process() (called by strategy thread): pop from queue_, call algo_.onBook() for each.
Wire a strategy thread in main.cpp that calls loop.process() in a spin loop.

## Answer (spoiler)
In event_loop.hpp:
  #include "../infra/threading/spsc_queue.hpp"
  SpscQueue<MDMessage, 4096> queue_;

  void onBook(const MDMessage& msg) noexcept override {
      queue_.push(msg);   // feed thread
  }
  void process() noexcept {         // strategy thread
      MDMessage msg;
      while (queue_.pop(msg)) algo_.onBook(msg);
  }
In main.cpp: launch std::thread([&]{ while(running) loop.process(); });
```

- [ ] **Commit bug files:**
```bash
cd "C:/Users/paulo/Desktop/Repositories/dev_emulate"
git add docs/bugs/
git commit -m "docs: add 6 bug hint files with 3-tier hints and answers"
```

---

### Task 12: Generate 7 day PDFs

**Files:**
- Create: `tools/gen_pdfs.py`
- Output: `docs/days/day-N/DEV-00N-*.pdf` (7 PDFs)

- [ ] **Create `tools/gen_pdfs.py`:**

```python
#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""
Generate Belvedere-style task PDFs for each intern day.
Run from dev_emulate root: python tools/gen_pdfs.py
"""
import os
from reportlab.lib.pagesizes import letter
from reportlab.lib.styles import getSampleStyleSheet, ParagraphStyle
from reportlab.lib.units import inch
from reportlab.platypus import SimpleDocTemplate, Paragraph, Spacer, Table, TableStyle, HRFlowable
from reportlab.lib import colors
from reportlab.lib.enums import TA_CENTER, TA_LEFT

BASE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

DAYS = [
    {
        "day": 1,
        "ticket": "DEV-001",
        "filename": "DEV-001-oms-cancel-replace.pdf",
        "title": "OMS Cancel-Replace on PENDING_NEW Orders",
        "type": "Bug Fix",
        "grading": [
            "Correctness: state machine handles all legal transitions including cancel-replace on pending orders",
            "Test coverage: failing test passes; no regression in existing tests",
            "Code quality: minimal diff, no unnecessary changes outside state_machine.cpp",
            "Design: brief comment explaining why the transition is legal",
        ],
        "description": (
            "The order management system receives a cancel-replace request for an order "
            "that has been sent to the exchange but not yet acknowledged (PENDING_NEW state). "
            "The current state machine rejects this transition, causing the cancel-replace "
            "to silently fail. In production, this would leave the firm with an unhedged position "
            "during the exchange acknowledgment window — a real risk event.\n\n"
            "Your task is to identify the missing transition, add it to the state machine, "
            "and make the pre-existing failing test pass."
        ),
        "specs": [
            ("File to fix", "oms/state_machine.cpp — StateMachine::validate()"),
            ("Failing test", "tests/oms/test_state_machine.cpp::PendingAckCanBeCancelReplaced"),
            ("Reference", "oms/state_machine.hpp — legal transition list in comments"),
            ("State enum", "interfaces/i_order.hpp — OrderState"),
        ],
        "acceptance": [
            "StateMachine::validate(PendingAck, PendingCancel) returns true",
            "StateMachine::validate(PendingAck, Cancelled) returns true",
            "All previously passing state machine tests still pass",
            "One-line comment added explaining the real-world scenario",
        ],
    },
    {
        "day": 2,
        "ticket": "DEV-002",
        "filename": "DEV-002-vwap-design.pdf",
        "title": "Design Document: VWAP Execution Algorithm",
        "type": "Design Review",
        "grading": [
            "Completeness: all required sections present (problem, constraints, approach, alternatives, open questions)",
            "Correctness: VWAP formula and slice timing logic are mathematically sound",
            "Alternatives: at least one alternative approach considered with honest trade-offs",
            "Open questions: at least two real open questions that would need answering in production",
        ],
        "description": (
            "The trading desk wants a VWAP (Volume-Weighted Average Price) execution algorithm "
            "to replace manual trading of large parent orders. TWAP already exists "
            "(strategy/algos/twap_algo.hpp) and divides the order equally across time slices. "
            "VWAP should weight each slice proportionally to observed market volume, "
            "matching the natural flow of the market.\n\n"
            "Before writing any code, you must write a design document. "
            "The tech lead will review it and may push back. Only after approval "
            "do you proceed to implementation (DEV-003)."
        ),
        "specs": [
            ("Output file", "docs/design/vwap-algo.md"),
            ("Reference impl", "strategy/algos/twap_algo.hpp — TWAP for comparison"),
            ("Interface", "interfaces/i_execution_algo.hpp — must be implemented"),
            ("Stub", "strategy/algos/vwap_algo.hpp — constructor signature specified"),
        ],
        "acceptance": [
            "docs/design/vwap-algo.md contains: Problem Statement, Constraints, Approach, Alternatives Considered, Open Questions",
            "VWAP weighting formula is explicitly stated (not hand-waved)",
            "Edge case addressed: what happens when observed volume in a bucket is zero?",
            "At least one alternative approach (e.g., participation rate algo) described with trade-offs",
            "Tech lead approves before DEV-003 begins",
        ],
    },
    {
        "day": 3,
        "ticket": "DEV-003",
        "filename": "DEV-003-vwap-impl.pdf",
        "title": "Implement VWAP Execution Algorithm",
        "type": "Feature Implementation",
        "grading": [
            "Correctness: VWAP formula matches approved design doc",
            "Edge cases: zero-volume bucket handled (fallback to uniform slice)",
            "Test coverage: unit tests cover normal flow, zero volume, session-down, end-of-order",
            "Code quality: follows existing style from twap_algo.hpp",
        ],
        "description": (
            "Implement the VWAP algorithm based on the design document approved in DEV-002. "
            "The stub in strategy/algos/vwap_algo.hpp has the required constructor signature "
            "and the IExecutionAlgo interface to satisfy. TWAP in strategy/algos/twap_algo.hpp "
            "is your reference for style and structure.\n\n"
            "VWAP divides the parent order across N time buckets, weighting each bucket's "
            "child order size proportionally to the volume observed in that bucket. "
            "onSignal() fires at the end of each bucket (driven by the timer wheel)."
        ),
        "specs": [
            ("File to implement", "strategy/algos/vwap_algo.hpp (and optionally vwap_algo.cpp)"),
            ("Constructor", "VwapAlgo(ISession&, uint32_t total_qty, uint32_t num_buckets, uint64_t bucket_duration_ns)"),
            ("onBook", "Accumulate market volume per bucket from TradeMessage.qty"),
            ("onSignal", "Fire at bucket boundary — compute weighted slice, send child order"),
            ("onFill", "Track filled qty via ExecutionAlgoBase::onFill()"),
        ],
        "acceptance": [
            "VwapAlgo compiles and implements IExecutionAlgo fully",
            "Zero-volume bucket falls back to uniform slice (total_qty / num_buckets)",
            "Unit test: 3 buckets with volumes [100, 200, 300] → slices proportional to [1/6, 2/6, 3/6] of total",
            "Unit test: session-down during execution → onSessionDown() halts slicing",
            "No changes to TWAP, EventLoop, or any interface file",
        ],
    },
    {
        "day": 4,
        "ticket": "DEV-004",
        "filename": "DEV-004-pnl-oncall.pdf",
        "title": "ONCALL: PnL Calculator Silent Overflow",
        "type": "Oncall / Debugging",
        "grading": [
            "Diagnosis: root cause correctly identified from symptoms alone (not from hints)",
            "Fix: minimal change that resolves overflow without changing behavior for normal inputs",
            "Regression test: LargePositionDoesNotOverflow test passes after fix",
            "Post-mortem: all required sections present (root cause, impact, fix, prevention)",
        ],
        "description": (
            "PAGE RECEIVED — 09:14:32\n"
            "Source: HealthReporter / PnL drift alert\n"
            "Alert: 'AAPL position shows PnL of -$48,302 but expected +$24,997,000. "
            "No deploy in last 24 hours. Position size: 50,000 shares long at avg $500.'\n\n"
            "You are oncall. No hints are provided beyond what the telemetry shows. "
            "Diagnose the issue, fix it, write a post-mortem, and make the pre-existing "
            "failing test pass. The post-mortem is as important as the fix."
        ),
        "specs": [
            ("Telemetry", "telemetry/metrics — check realized_pnl counter"),
            ("Suspect file", "risk/pnl_calculator.cpp — onFill() implementation"),
            ("Failing test", "tests/risk/test_pnl_calculator.cpp::LargePositionDoesNotOverflow"),
            ("Post-mortem", "Write to docs/intern-log/day-4-postmortem.md"),
        ],
        "acceptance": [
            "Root cause identified: int32_t overflow in scaled PnL accumulator",
            "Fix: change int32_t to int64_t in onFill() accumulator",
            "LargePositionDoesNotOverflow test passes",
            "Post-mortem has: Timeline, Root Cause, Impact, Fix, Prevention",
            "Prevention includes: 'add static_assert or overflow check for scaled accumulator'",
        ],
    },
    {
        "day": 5,
        "ticket": "DEV-005",
        "filename": "DEV-005-rate-limiter.pdf",
        "title": "Add Token-Bucket Rate Limiter to Risk Pipeline",
        "type": "Feature Implementation",
        "grading": [
            "Correctness: token bucket replenishes at correct rate, burst handled properly",
            "Integration: RateLimitCheck registered in pre_trade_checks.cpp between PositionCheck and KillSwitchCheck",
            "Test coverage: tests cover pass, reject, and replenish-then-pass scenarios",
            "Code quality: follows IRiskCheck pattern exactly — no changes to RiskPipeline",
        ],
        "description": (
            "The risk team has flagged that there is no order-rate guard in the pre-trade "
            "risk pipeline. A misbehaving algo could flood the exchange with thousands of "
            "orders per second, triggering exchange-level throttle kicks and potential fines. "
            "Your task is to implement a token-bucket rate limiter as an IRiskCheck "
            "and register it in the standard pre-trade pipeline.\n\n"
            "The stub in risk/checks/rate_limit_check.hpp has the class declaration. "
            "The pattern to follow is risk/checks/position_check.hpp."
        ),
        "specs": [
            ("Stub to implement", "risk/checks/rate_limit_check.hpp"),
            ("Register in", "risk/pre_trade_checks.cpp — between PositionCheck and KillSwitchCheck"),
            ("Algorithm", "Token bucket: capacity = max_rate_per_sec, refill rate = max_rate_per_sec tokens/sec"),
            ("Clock", "Use std::chrono::steady_clock for time delta between calls"),
        ],
        "acceptance": [
            "RateLimitCheck implements IRiskCheck correctly (noexcept, returns RiskResult)",
            "Token bucket: tokens replenish proportionally to elapsed time",
            "Bucket capped at max_rate_per_sec (no burst accumulation beyond capacity)",
            "Registered in PreTradeChecks between PositionCheck and KillSwitchCheck",
            "Unit test: 100 orders in 1ms at limit=50/sec → first 50 pass, next 50 rejected",
            "Unit test: wait 1 second → bucket refills → orders pass again",
        ],
    },
    {
        "day": 6,
        "ticket": "DEV-006",
        "filename": "DEV-006-book-perf.pdf",
        "title": "Book Builder p99 Latency Spike Investigation",
        "type": "Performance Investigation",
        "grading": [
            "Diagnosis: root cause identified via benchmark, not just guessing",
            "Fix: std::map replaced with std::unordered_map in the correct location",
            "Measurement: before/after benchmark numbers documented",
            "Correctness: all book_builder tests still pass after the change",
        ],
        "description": (
            "Telemetry (telemetry/latency_probe.hpp) is showing p99 book update latency "
            "spiking to 15-20 microseconds during high-throughput periods (>100k msgs/sec). "
            "p50 is fine at ~200ns, but p99 is unacceptable for a collocated system targeting "
            "sub-microsecond strategy response times.\n\n"
            "Your task is to run the existing benchmark (bench/book_builder_bench.cpp), "
            "identify the bottleneck in market_data/book_builder.cpp, fix it, "
            "and re-run the benchmark to confirm improvement."
        ),
        "specs": [
            ("Benchmark", "bench/book_builder_bench.cpp — run before and after fix"),
            ("Suspect file", "market_data/book_builder.cpp — internal order tracking data structure"),
            ("Hot path", "onAdd / onCancel / onDelete — called on every ITCH message"),
            ("Fix location", "The order_ref → OrderEntry lookup map in book_builder.cpp"),
        ],
        "acceptance": [
            "Root cause identified: std::map<uint64_t, OrderEntry> causes O(log n) per ITCH message",
            "Fix: replace with std::unordered_map<uint64_t, OrderEntry>",
            "All tests/market_data/test_book_builder.cpp tests still pass",
            "Benchmark shows measurable improvement (document ns/msg before and after)",
            "Day 6 log entry in docs/intern-log/day-6.md includes benchmark numbers",
        ],
    },
    {
        "day": 7,
        "ticket": "DEV-007",
        "filename": "DEV-007-spsc-eventloop.pdf",
        "title": "Wire SPSC Queue into EventLoop + Week Demo",
        "type": "Integration + Demo",
        "grading": [
            "Correctness: SpscQueue decouples feed thread from strategy thread",
            "Thread safety: no data races (push from feed thread, pop from strategy thread)",
            "Benchmark: throughput measured before (synchronous) and after (queued)",
            "Demo: coherent narrative covering all 7 tickets",
        ],
        "description": (
            "The EventLoop currently calls algo_.onBook() synchronously from the feed thread "
            "— meaning the strategy thread and feed thread are the same thread. "
            "Under load, a slow strategy computation blocks the feed, causing dropped messages.\n\n"
            "Wire in the SpscQueue from infra/threading/spsc_queue.hpp to decouple them: "
            "the feed thread pushes MDMessage objects into the queue, and a dedicated "
            "strategy thread drains the queue and calls onBook(). "
            "After the implementation, prepare a 10-minute demo of your week's work."
        ),
        "specs": [
            ("Queue", "infra/threading/spsc_queue.hpp — SpscQueue<MDMessage, 4096>"),
            ("Modify", "strategy/event_loop.hpp — add queue_, modify onBook(), add process()"),
            ("Wire in", "main.cpp — launch strategy thread calling loop.process()"),
            ("Benchmark", "Compare throughput: synchronous vs queued via bench/spsc_queue_bench.cpp"),
        ],
        "acceptance": [
            "EventLoop::onBook() pushes to SpscQueue (feed thread — non-blocking)",
            "EventLoop::process() drains SpscQueue and calls algo_.onBook() (strategy thread)",
            "main.cpp launches a std::thread running process() in a spin loop",
            "bench/spsc_queue_bench shows throughput improvement",
            "Demo script written to docs/intern-log/day-7-demo.md (10 bullet points, one per ticket + architecture overview)",
        ],
    },
]


def build_pdf(day_data: dict, output_path: str) -> None:
    doc = SimpleDocTemplate(
        output_path,
        pagesize=letter,
        leftMargin=1*inch,
        rightMargin=1*inch,
        topMargin=1*inch,
        bottomMargin=1*inch,
    )
    styles = getSampleStyleSheet()

    title_style = ParagraphStyle(
        'CustomTitle',
        parent=styles['Title'],
        fontSize=18,
        spaceAfter=4,
        textColor=colors.HexColor('#1a1a2e'),
    )
    subtitle_style = ParagraphStyle(
        'Subtitle',
        parent=styles['Normal'],
        fontSize=11,
        textColor=colors.HexColor('#444444'),
        spaceAfter=2,
        alignment=TA_CENTER,
    )
    h2_style = ParagraphStyle(
        'H2', parent=styles['Heading2'],
        fontSize=12,
        textColor=colors.HexColor('#1a1a2e'),
        spaceBefore=14,
        spaceAfter=4,
    )
    body_style = ParagraphStyle(
        'Body', parent=styles['Normal'],
        fontSize=10,
        leading=15,
        spaceAfter=6,
    )
    mono_style = ParagraphStyle(
        'Mono', parent=styles['Code'],
        fontSize=9,
        leading=13,
        leftIndent=18,
        spaceAfter=4,
    )
    bullet_style = ParagraphStyle(
        'Bullet', parent=styles['Normal'],
        fontSize=10,
        leading=15,
        leftIndent=18,
        bulletIndent=6,
        spaceAfter=3,
    )

    story = []

    # Header
    story.append(Paragraph("dev_emulate — Trading Systems Internship", subtitle_style))
    story.append(Paragraph(f"Day {day_data['day']} &nbsp;|&nbsp; {day_data['ticket']} &nbsp;|&nbsp; {day_data['type']}", subtitle_style))
    story.append(Spacer(1, 8))
    story.append(Paragraph(day_data['title'], title_style))
    story.append(HRFlowable(width="100%", thickness=1.5, color=colors.HexColor('#1a1a2e')))
    story.append(Spacer(1, 10))

    # Instructions
    story.append(Paragraph("Instructions", h2_style))
    story.append(Paragraph(
        "Complete this ticket independently. You may reference the codebase, "
        "comments, and bug hint files in docs/bugs/. Do not read the Answer section "
        "of the hint file until you have made a genuine attempt. "
        "When done, present your changes to the tech lead for code review.",
        body_style,
    ))

    # Grading criteria
    story.append(Paragraph("Grading Criteria (in priority order)", h2_style))
    for i, criterion in enumerate(day_data['grading'], 1):
        story.append(Paragraph(f"{i}. {criterion}", bullet_style))

    # Project description
    story.append(Paragraph("Project Description", h2_style))
    for para in day_data['description'].split('\n\n'):
        story.append(Paragraph(para.replace('\n', ' '), body_style))

    # Technical specs table
    if day_data.get('specs'):
        story.append(Paragraph("Technical Reference", h2_style))
        table_data = [["Item", "Detail"]]
        for label, detail in day_data['specs']:
            table_data.append([label, detail])
        t = Table(table_data, colWidths=[1.6*inch, 4.9*inch])
        t.setStyle(TableStyle([
            ('BACKGROUND',   (0, 0), (-1, 0),  colors.HexColor('#1a1a2e')),
            ('TEXTCOLOR',    (0, 0), (-1, 0),  colors.white),
            ('FONTNAME',     (0, 0), (-1, 0),  'Helvetica-Bold'),
            ('FONTSIZE',     (0, 0), (-1, 0),  10),
            ('FONTSIZE',     (0, 1), (-1, -1), 9),
            ('FONTNAME',     (0, 1), (-1, -1), 'Courier'),
            ('ROWBACKGROUNDS', (0, 1), (-1, -1), [colors.HexColor('#f5f5f5'), colors.white]),
            ('GRID',         (0, 0), (-1, -1), 0.5, colors.HexColor('#cccccc')),
            ('VALIGN',       (0, 0), (-1, -1), 'TOP'),
            ('TOPPADDING',   (0, 0), (-1, -1), 5),
            ('BOTTOMPADDING',(0, 0), (-1, -1), 5),
            ('LEFTPADDING',  (0, 0), (-1, -1), 8),
        ]))
        story.append(t)

    # Acceptance criteria
    story.append(Paragraph("Acceptance Criteria", h2_style))
    for i, criterion in enumerate(day_data['acceptance'], 1):
        story.append(Paragraph(f"{i}. {criterion}", bullet_style))

    # Deliverables
    story.append(Paragraph("Deliverables", h2_style))
    story.append(Paragraph("Return the following when presenting to the tech lead:", body_style))
    story.append(Paragraph("1. The modified source file(s) with the change", bullet_style))
    story.append(Paragraph("2. Passing test output (ctest or individual test run)", bullet_style))
    story.append(Paragraph("3. A brief explanation of your diagnosis / approach (spoken or written)", bullet_style))
    if day_data['day'] == 4:
        story.append(Paragraph("4. Post-mortem document at docs/intern-log/day-4-postmortem.md", bullet_style))
    if day_data['day'] == 7:
        story.append(Paragraph("4. Demo script at docs/intern-log/day-7-demo.md", bullet_style))

    doc.build(story)
    print(f"  Generated: {output_path}")


def main():
    for day in DAYS:
        out_dir = os.path.join(BASE, "docs", "days", f"day-{day['day']}")
        os.makedirs(out_dir, exist_ok=True)
        out_path = os.path.join(out_dir, day['filename'])
        build_pdf(day, out_path)
    print("All PDFs generated.")


if __name__ == "__main__":
    main()
```

- [ ] **Run PDF generator:**
```bash
cd "C:/Users/paulo/Desktop/Repositories/dev_emulate"
python tools/gen_pdfs.py
```
Expected output: 7 lines "Generated: ..." then "All PDFs generated."

- [ ] **Verify 7 PDFs exist:**
```bash
find docs/days -name "*.pdf" | sort
```
Expected: 7 PDF files, one per day folder.

- [ ] **Commit PDFs and generator:**
```bash
git add tools/gen_pdfs.py docs/days/ docs/bugs/
git commit -m "docs: generate 7 day PDFs (Belvedere-style) and 6 bug hint files"
```

---

### Task 13: Write ONBOARDING.md

**Files:**
- Create: `ONBOARDING.md` (repo root)

- [ ] **Write `ONBOARDING.md`:**
```markdown
# dev_emulate — Intern Onboarding

Welcome. This is a simulated trading systems internship.
The codebase is a C++17 order routing + market data system modeled after production HFT infrastructure.

## Your First Hour
1. Read `main.cpp` — it's the wiring file. Understand the architecture.
2. Read `interfaces/` — these are the contracts everything talks through.
3. Build the project:
   cmake -B build -G "MinGW Makefiles" && cmake --build build
4. Run the tests: cd build && ctest
   You will see 1 failing test. That's your Day 1 ticket.

## Your 7 Days
Each day has a PDF in docs/days/day-N/. Open it, read it, then go find the code.
If you're stuck, docs/bugs/ has hint files with 3-tier hints before the answer.

| Day | Ticket  | Type              |
|-----|---------|-------------------|
| 1   | DEV-001 | Bug fix           |
| 2   | DEV-002 | Design review     |
| 3   | DEV-003 | Feature           |
| 4   | DEV-004 | Oncall / debug    |
| 5   | DEV-005 | Feature           |
| 6   | DEV-006 | Perf investigation|
| 7   | DEV-007 | Integration + demo|

## Daily Rituals
- Morning: tech lead gives you a standup prompt
- Evening: write 3 lines to docs/intern-log/day-N.md
- Day 7: 10-minute demo of your week

## Architecture Quick Map
```
Feed → Normalizer → Dispatcher → [PositionTracker, PnlCalculator, EventLoop]
                                         ↓
                                    RiskPipeline → ISession → Exchange
                                         ↓
                                   IExecutionAlgo (TWAP, VWAP, ...)
```

## Where Things Live
- Market data processing: market_data/
- Order lifecycle: oms/ + interfaces/i_order.hpp
- Risk checks: risk/checks/ (Chain of Responsibility)
- Algos: strategy/algos/
- Venue sessions: connectivity/
- Lock-free queues, allocators, clocks: infra/
- Protocol parsers: protocol/
```

- [ ] **Commit:**
```bash
git add ONBOARDING.md
git commit -m "docs: add intern onboarding guide"
```

---

## Final State Checklist

- [ ] ~156,000 lines of C++17 across 9 modules
- [ ] 7 INTERN: seeds exist at exact locations
- [ ] 1 intentionally failing GTest (DEV-001)
- [ ] 6 bug MD files with 3-tier hints + answers
- [ ] 7 Belvedere-style day PDFs
- [ ] ONBOARDING.md at repo root
- [ ] All committed to git
