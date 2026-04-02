#pragma once
#include <cstdint>
#include <string_view>
struct SymbolInfo {
    uint32_t id;
    char     ticker[8];
    double   tick_size;
    uint32_t lot_size;
    uint32_t venue_mask;
};
class SymbolUniverse {
public:
    explicit SymbolUniverse(const char* config_path);
    const SymbolInfo* find(std::string_view ticker) const noexcept;
    const SymbolInfo* find(uint32_t id)             const noexcept;
    std::size_t size() const noexcept;
};
