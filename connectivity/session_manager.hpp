#pragma once
#include "../interfaces/i_session.hpp"
#include <memory>

// Reconnect logic, heartbeats, sequence recovery.
// Wraps a concrete ISession. On disconnect, attempts reconnect with backoff.
// Implements ISession — the rest of the system sees SessionManager as the session.
// This is Decorator over Proxy: it adds reconnect behavior without changing the interface.

class SessionManager : public ISession {
public:
    explicit SessionManager(std::unique_ptr<ISession> session,
                            uint32_t max_retries     = 5,
                            uint32_t retry_delay_ms  = 500)
        : session_(std::move(session))
        , max_retries_(max_retries)
        , retry_delay_ms_(retry_delay_ms) {}

    void send(const IOrder& order)              override;
    void cancel(ClOrdId id)                     override;
    void cancelReplace(ClOrdId id,
                       double new_price,
                       uint32_t new_qty)        override;

    bool isConnected() const noexcept           override;
    void connect()                              override;
    void disconnect()                           override;

    void sendHeartbeat() noexcept;
    uint32_t reconnectAttempts() const noexcept { return reconnect_count_; }

private:
    void reconnect();

    std::unique_ptr<ISession> session_;
    uint32_t max_retries_;
    uint32_t retry_delay_ms_;
    uint32_t reconnect_count_ = 0;
};
