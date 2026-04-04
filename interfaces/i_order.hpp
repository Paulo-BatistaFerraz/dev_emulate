#pragma once
#include <cstdint>
#include "../infra/logging/binary_logger.hpp"

// Forward declaration
struct ISession;

enum class OrderState : uint8_t {
    New,
    PendingAck,
    Acked,
    PartialFill,
    Filled,
    PendingCancel,
    Cancelled,
    Rejected
};

using ClOrdId = uint64_t;
using Symbol  = uint32_t;

// Command contract.
// An order knows how to execute itself, cancel itself, and log itself.
// The OMS holds IOrder* — it never switches on type.
//
// Implementors: MarketOrder, LimitOrder, IcebergOrder
//
// Rule: execute/cancel route through ISession (the Proxy).
//       The order never touches the wire directly.

struct IOrder {
    virtual void      execute(ISession& session) = 0;
    virtual void      cancel(ISession& session)  = 0;
    virtual void      serialize(BinaryLogger<>& log) const = 0;

    virtual ClOrdId   id()     const noexcept = 0;
    virtual Symbol    symbol() const noexcept = 0;
    virtual OrderState state() const noexcept = 0;

    virtual ~IOrder() = default;
};
