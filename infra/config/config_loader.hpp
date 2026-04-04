#pragma once
// =============================================================================
// config_loader.hpp — Flat JSON Configuration Reader
// =============================================================================
//
// OVERVIEW
// --------
// ConfigLoader reads a flat JSON file of the form:
//   {
//     "feed_host": "224.0.0.1",
//     "feed_port": 9001,
//     "strategy_core": 3,
//     "risk_max_position": 100000,
//     "enable_logging": true,
//     "tick_size": 0.01
//   }
//
// It stores all values as strings internally and converts on demand via
// getInt(), getDouble(), getBool(). This keeps the parsing logic simple and
// avoids a JSON library dependency (no nlohmann, no rapidjson).
//
// WHY FLAT JSON?
// --------------
// The trading system configuration is inherently flat: one key per parameter.
// Nested JSON adds parsing complexity without real benefit for this use case.
// Flat JSON can be parsed with a simple state machine in ~50 lines.
//
// If nested config is ever needed (e.g., per-symbol risk limits), the correct
// approach is to add a second config file (symbol_universe.hpp handles symbols)
// rather than complicating this parser.
//
// WHY NOT USE A CONFIG LIBRARY?
// ------------------------------
// In HFT infrastructure, minimising dependencies is a hard rule:
//   - Every dependency is a potential build system conflict
//   - Every header-only library adds to compilation time
//   - External libraries may allocate memory, throw exceptions, or log
//     to stdout in unexpected ways
//
// A 200-line JSON parser that we fully control and understand is safer and
// faster to build than pulling in a 50,000-line library.
//
// CONFIGURATION RELOAD
// --------------------
// The original stub mentioned TOML hot reload on SIGHUP. This implementation
// provides manual reload() but does not install a signal handler. The caller
// is responsible for triggering reload() (e.g., from a monitoring thread that
// watches inotify events, or on a scheduled basis).
//
// Thread Safety: NOT thread-safe. Do not call reload() while other threads
// are calling get*() methods. In practice, config is read at startup and
// reload() is called only during low-activity windows.
//
// ERROR HANDLING
// --------------
// The original stub used noexcept. This implementation throws ConfigError
// on hard errors (file not found, parse failure) because config loading is
// startup-only — if the config file is malformed, the process should abort,
// not silently use defaults that may cause unsafe trading behaviour.
//
// For missing keys: throw on get(), return default on getOr().
// The caller decides whether a missing key is fatal.
//
// SUPPORTED JSON TYPES
// --------------------
// String: "key": "value"   — stored as-is (without quotes)
// Number: "key": 42        — stored as the decimal string "42"
// Float:  "key": 3.14      — stored as "3.14"
// Bool:   "key": true      — stored as "true" or "false"
// Null:   "key": null      — stored as "" (empty string)
// Arrays and nested objects are NOT supported.
//
// EXAMPLE CONFIG FILE (config/system.json)
// ----------------------------------------
//   {
//     "feed_host":          "239.0.0.1",
//     "feed_port":          9001,
//     "feed_core":          2,
//     "strategy_core":      3,
//     "oms_core":           4,
//     "log_core":           5,
//     "ring_buffer_size":   4096,
//     "max_position":       500000,
//     "tick_size":          0.01,
//     "enable_binary_log":  true,
//     "log_path":           "/var/log/trading/feed.bin"
//   }

#include <string>
#include <string_view>
#include <unordered_map>
#include <stdexcept>

// =============================================================================
// ConfigError — thrown on config load/parse/access failures
// =============================================================================
// Derives from std::runtime_error so it can be caught generically or
// specifically. Error messages include the key name and reason for easy
// diagnosis at startup.
struct ConfigError : std::runtime_error {
    explicit ConfigError(const std::string& message)
        : std::runtime_error(message) {}
};

// =============================================================================
// ConfigLoader
// =============================================================================
class ConfigLoader {
public:
    // -------------------------------------------------------------------------
    // Construction — load and parse the JSON file immediately
    // -------------------------------------------------------------------------
    // Throws ConfigError if:
    //   - The file cannot be opened
    //   - The file contains syntax errors (invalid JSON structure)
    //
    // The path can be absolute or relative to the working directory.
    explicit ConfigLoader(const std::string& path);

    // -------------------------------------------------------------------------
    // reload() — re-parse the same file
    // -------------------------------------------------------------------------
    // Clears all existing values and re-loads from the same path.
    // Call this after detecting a config file change.
    // Throws ConfigError if the file is no longer accessible or has errors.
    void reload();

    // -------------------------------------------------------------------------
    // get() — retrieve a value as a string
    // -------------------------------------------------------------------------
    // Throws ConfigError if the key does not exist.
    [[nodiscard]] std::string get(const std::string& key) const;

    // -------------------------------------------------------------------------
    // getInt() — parse and return the value as int
    // -------------------------------------------------------------------------
    // Throws ConfigError if key is missing or value is not a valid integer.
    [[nodiscard]] int getInt(const std::string& key) const;

    // -------------------------------------------------------------------------
    // getDouble() — parse and return the value as double
    // -------------------------------------------------------------------------
    // Throws ConfigError if key is missing or value is not a valid number.
    [[nodiscard]] double getDouble(const std::string& key) const;

    // -------------------------------------------------------------------------
    // getBool() — parse and return the value as bool
    // -------------------------------------------------------------------------
    // "true", "1", "yes", "on"  → true
    // "false", "0", "no", "off" → false
    // Any other value → ConfigError
    [[nodiscard]] bool getBool(const std::string& key) const;

    // -------------------------------------------------------------------------
    // has() — test whether a key exists in the config
    // -------------------------------------------------------------------------
    [[nodiscard]] bool has(const std::string& key) const noexcept;

    // -------------------------------------------------------------------------
    // getOr() — retrieve a value or return a default if key is absent
    // -------------------------------------------------------------------------
    // Does NOT throw. If the key exists but cannot be converted to the target
    // type (for getIntOr/getDoubleOr), returns the default.
    [[nodiscard]] std::string getOr(const std::string& key,
                                    const std::string& def) const noexcept;

    [[nodiscard]] int    getIntOr   (const std::string& key, int    def) const noexcept;
    [[nodiscard]] double getDoubleOr(const std::string& key, double def) const noexcept;
    [[nodiscard]] bool   getBoolOr  (const std::string& key, bool   def) const noexcept;

    // -------------------------------------------------------------------------
    // size() — number of key-value pairs loaded
    // -------------------------------------------------------------------------
    [[nodiscard]] std::size_t size() const noexcept;

private:
    // ─────────────────────────────────────────────────────────────────────────
    // parseJson() — state-machine JSON parser
    // ─────────────────────────────────────────────────────────────────────────
    // Parses the content string and populates values_. Throws ConfigError on
    // any syntax issue. Handles string escaping (\", \\, \n, \t, \r, \/).
    void parseJson(const std::string& content);

    // Path stored for reload() support.
    std::string path_;

    // All parsed key-value pairs, stored as strings.
    std::unordered_map<std::string, std::string> values_;
};

// AGENT: done
