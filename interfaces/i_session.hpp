#pragma once
#include "i_order.hpp"

// Proxy contract.
// The rest of the system talks to ISession — never to a concrete venue.
// NasdaqSession, NyseSession, CboeSession all implement this.
// Swapping venues = swap the ISession* at startup. Nothing else changes.
//
// Implementors: NasdaqOuchSession, NyseFIXSession, CboeBoeSession
//
// Rule: send() must be safe to call from the hot path.
//       Internal serialization and socket I/O are the implementor's problem.

struct ISession {
    virtual void send(const IOrder& order)  = 0;
    virtual void cancel(ClOrdId id)         = 0;
    virtual void cancelReplace(ClOrdId id,
                               double new_price,
                               uint32_t new_qty)    = 0;

    virtual bool isConnected() const noexcept = 0;
    virtual void connect()    = 0;
    virtual void disconnect() = 0;

    virtual ~ISession() = default;
};
