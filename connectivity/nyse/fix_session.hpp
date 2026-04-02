#pragma once
#include "../../interfaces/i_session.hpp"
// NYSE FIX 4.2 order entry session -- stub
// TODO: implement FIX tag-value encoding, session state machine
class NyseFIXSession final : public ISession {
public:
    void send(const IOrder& o)                     override;
    void cancel(ClOrdId id)                        override;
    void cancelReplace(ClOrdId, double, uint32_t)  override;
    bool isConnected() const noexcept              override { return false; }
    void connect()                                 override;
    void disconnect()                              override;
};
