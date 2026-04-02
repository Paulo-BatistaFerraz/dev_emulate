#pragma once
#include <cstdint>
// PTP hardware timestamp from SO_TIMESTAMPING socket option.
uint64_t getHardwareTimestampNs(int sockfd) noexcept;
