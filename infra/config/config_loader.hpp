#pragma once
#include <string>
#include <string_view>
#include <unordered_map>
// TOML-based config with hot reload on SIGHUP.
class ConfigLoader {
public:
    explicit ConfigLoader(const char* path);
    void reload();
    bool has(std::string_view key) const noexcept;
    std::string get(std::string_view key, std::string default_val = "") const noexcept;
    double      getDouble(std::string_view key, double def = 0.0) const noexcept;
    int         getInt(std::string_view key, int def = 0) const noexcept;
private:
    std::unordered_map<std::string, std::string> values_;
};
