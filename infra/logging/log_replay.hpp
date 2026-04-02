#pragma once
#include <functional>
#include <string_view>
// Deserialize and replay binary log files for simulation.
class LogReplayer {
public:
    using EntryCallback = std::function<void(uint64_t ts_ns, std::string_view tag,
                                             uint64_t id, uint32_t symbol, uint32_t qty)>;
    explicit LogReplayer(const char* path);
    void replay(EntryCallback cb);
};
