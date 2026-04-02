#pragma once
#include <cstdint>

// MoldUDP64 sequencing + gap detection.
// MoldUDP64 is NASDAQ's UDP framing protocol: each datagram contains a
// session name, sequence number, and N variable-length messages.
// Detects gaps, requests retransmit via TCP RequestServer connection.

class MoldUdpReceiver {
public:
    struct Config {
        const char* mcast_group;   // e.g. "233.54.12.111"
        uint16_t    mcast_port;    // e.g. 26477
        const char* request_host;  // retransmit server
        uint16_t    request_port;
        const char* interface_ip;  // NIC to bind to
    };

    explicit MoldUdpReceiver(const Config& cfg);

    // Blocking: reads one datagram, extracts messages, calls callback per msg
    // Returns number of messages processed, -1 on error
    using MsgCallback = void(*)(const char* msg, uint16_t len, void* ctx);
    int recv(MsgCallback cb, void* ctx) noexcept;

    void requestRetransmit(uint64_t seq_start, uint16_t count) noexcept;

    uint64_t nextExpectedSeq() const noexcept { return next_seq_; }

private:
    Config   cfg_;
    int      mcast_fd_   = -1;
    int      request_fd_ = -1;
    uint64_t next_seq_   = 1;
    char     session_[10]{};
};
