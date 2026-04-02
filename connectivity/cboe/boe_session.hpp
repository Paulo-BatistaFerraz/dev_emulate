#pragma once
#include "../../interfaces/i_session.hpp"
// CBOE BOE 2.x order entry session -- stub
class CboeBoeSession final : public ISession {
public:
    void send(const IOrder& o)                     override;
    void cancel(ClOrdId id)                        override;
    void cancelReplace(ClOrdId, double, uint32_t)  override;
    bool isConnected() const noexcept              override { return false; }
    void connect()                                 override;
    void disconnect()                              override;
};
