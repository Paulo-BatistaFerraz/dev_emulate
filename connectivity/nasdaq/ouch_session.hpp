#pragma once
#include "../../interfaces/i_session.hpp"
#include "../../protocol/ouch_messages.hpp"

// Concrete Proxy: NASDAQ OUCH 4.2 order entry session.
// Implements ISession — the rest of the system never sees this class directly.
// Serializes IOrder → OUCH wire format and writes to TCP socket.

class NasdaqOuchSession final : public ISession {
public:
    struct Config {
        const char* host;
        uint16_t    port;
        char        username[6];
        char        password[10];
        char        session_id[10];
        uint64_t    seq_num_start = 1;
    };

    explicit NasdaqOuchSession(const Config& cfg);

    void send(const IOrder& order)          override;
    void cancel(ClOrdId id)                 override;
    void cancelReplace(ClOrdId id,
                       double new_price,
                       uint32_t new_qty)    override;

    bool isConnected() const noexcept       override { return connected_; }
    void connect()                          override;
    void disconnect()                       override;

private:
    void sendRaw(const void* buf, std::size_t len);

    Config   cfg_;
    int      fd_        = -1;
    bool     connected_ = false;
    uint64_t seq_num_   = 1;
};
