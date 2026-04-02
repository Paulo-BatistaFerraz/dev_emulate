#pragma once
#include "../interfaces/i_order.hpp"

// Legal state transitions for an order lifecycle.
// Call validate() before any state change.
// Returns false if the transition is illegal — caller should reject and log.
//
// Legal transitions:
//   New          → PendingAck  (on send)
//   PendingAck   → Acked       (on exchange accept)
//   PendingAck   → Rejected    (on exchange reject)
//   Acked        → PartialFill (on partial execution)
//   Acked        → Filled      (on full execution)
//   Acked        → PendingCancel (on cancel request)
//   PartialFill  → Filled      (on remaining execution)
//   PartialFill  → PendingCancel
//   PendingCancel → Cancelled  (on exchange confirm)
//   PendingCancel → Filled     (race: filled before cancel reached exchange)

class StateMachine {
public:
    static bool validate(OrderState from, OrderState to) noexcept;
    static const char* toString(OrderState state) noexcept;
};
