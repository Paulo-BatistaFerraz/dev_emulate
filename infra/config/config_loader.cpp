// =============================================================================
// config_loader.cpp — Implementation of ConfigLoader
// =============================================================================
//
// This file implements the JSON parser described in config_loader.hpp.
// The parser is a hand-written state machine — no external library required.
//
// PARSER STATE MACHINE
// --------------------
// The parser processes the input character-by-character, moving through
// the following states:
//
//   OUTSIDE_OBJ   — haven't seen the opening '{' yet
//   EXPECT_KEY    — inside the object, expecting a '"' to start a key
//   IN_KEY        — reading key characters
//   AFTER_KEY     — saw closing '"', expecting ':'
//   EXPECT_VALUE  — saw ':', expecting the value (string, number, bool, null)
//   IN_STRING_VAL — reading a string value (inside quotes)
//   IN_OTHER_VAL  — reading a non-string value (number, bool, null)
//   DONE          — saw the closing '}', parsing complete
//
// The parser handles:
//   - Whitespace (spaces, tabs, newlines, carriage returns) between tokens
//   - Escaped characters inside strings: \" \\ \/ \n \t \r \b \f \uXXXX
//   - Commas between key-value pairs (ignored as separators)
//   - Both styles: "key": "value" and "key": 42
//
// The parser does NOT handle:
//   - Nested objects or arrays (they generate a parse error)
//   - Unicode beyond basic ASCII (\\uXXXX sequences are passed through as-is)
//   - Multiple top-level objects

#include "config_loader.hpp"

#include <fstream>
#include <sstream>
#include <stdexcept>
#include <algorithm>
#include <cctype>
#include <cstdlib>   // std::strtol, std::strtod

// =============================================================================
// File loading helper
// =============================================================================
static std::string readFile(const std::string& path) {
    std::ifstream f(path);
    if (!f.is_open()) {
        throw ConfigError("ConfigLoader: cannot open config file: " + path);
    }
    std::ostringstream ss;
    ss << f.rdbuf();
    if (f.fail() && !f.eof()) {
        throw ConfigError("ConfigLoader: error reading config file: " + path);
    }
    return ss.str();
}

// =============================================================================
// ConfigLoader constructor
// =============================================================================
ConfigLoader::ConfigLoader(const std::string& path)
    : path_(path)
{
    const std::string content = readFile(path_);
    parseJson(content);
}

// =============================================================================
// reload()
// =============================================================================
void ConfigLoader::reload() {
    values_.clear();
    const std::string content = readFile(path_);
    parseJson(content);
}

// =============================================================================
// parseJson() — state-machine parser
// =============================================================================
void ConfigLoader::parseJson(const std::string& content) {
    // ─────────────────────────────────────────────────────────────────────────
    // State enumeration
    // ─────────────────────────────────────────────────────────────────────────
    enum class State {
        OUTSIDE_OBJ,     // before '{'
        EXPECT_KEY,      // after '{' or ',', expecting '"'
        IN_KEY,          // inside quoted key
        AFTER_KEY,       // after key closing '"', expecting ':'
        EXPECT_VALUE,    // after ':', expecting value
        IN_STRING_VAL,   // inside quoted string value
        IN_OTHER_VAL,    // reading number / bool / null
        DONE             // after '}'
    };

    State       state      = State::OUTSIDE_OBJ;
    std::string cur_key;
    std::string cur_val;
    bool        in_escape  = false;  // true when last char was '\'

    const std::size_t len = content.size();

    for (std::size_t i = 0; i < len; ++i) {
        const char ch = content[i];

        // Skip whitespace in most states.
        const bool is_ws = (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r');

        switch (state) {

        // ─────────────────────────────────────────────
        case State::OUTSIDE_OBJ:
            if (ch == '{') {
                state = State::EXPECT_KEY;
            } else if (!is_ws) {
                throw ConfigError(
                    "ConfigLoader: expected '{' at start of config file: " + path_);
            }
            break;

        // ─────────────────────────────────────────────
        case State::EXPECT_KEY:
            if (ch == '"') {
                cur_key.clear();
                state = State::IN_KEY;
            } else if (ch == '}') {
                state = State::DONE;
            } else if (ch == ',') {
                // trailing/leading comma — ignore
            } else if (!is_ws) {
                throw ConfigError(
                    "ConfigLoader: expected '\"' for key name, got '" +
                    std::string(1, ch) + "' in " + path_);
            }
            break;

        // ─────────────────────────────────────────────
        case State::IN_KEY:
            if (in_escape) {
                // Handle common JSON escape sequences in key names.
                switch (ch) {
                    case '"':  cur_key += '"';  break;
                    case '\\': cur_key += '\\'; break;
                    case '/':  cur_key += '/';  break;
                    case 'n':  cur_key += '\n'; break;
                    case 't':  cur_key += '\t'; break;
                    case 'r':  cur_key += '\r'; break;
                    default:   cur_key += ch;   break;
                }
                in_escape = false;
            } else if (ch == '\\') {
                in_escape = true;
            } else if (ch == '"') {
                // End of key.
                state = State::AFTER_KEY;
            } else {
                cur_key += ch;
            }
            break;

        // ─────────────────────────────────────────────
        case State::AFTER_KEY:
            if (ch == ':') {
                state = State::EXPECT_VALUE;
            } else if (!is_ws) {
                throw ConfigError(
                    "ConfigLoader: expected ':' after key '" + cur_key +
                    "' in " + path_);
            }
            break;

        // ─────────────────────────────────────────────
        case State::EXPECT_VALUE:
            if (ch == '"') {
                cur_val.clear();
                state = State::IN_STRING_VAL;
            } else if (!is_ws) {
                // Non-string value: number, bool, null.
                cur_val.clear();
                cur_val += ch;
                state = State::IN_OTHER_VAL;
            }
            break;

        // ─────────────────────────────────────────────
        case State::IN_STRING_VAL:
            if (in_escape) {
                switch (ch) {
                    case '"':  cur_val += '"';  break;
                    case '\\': cur_val += '\\'; break;
                    case '/':  cur_val += '/';  break;
                    case 'n':  cur_val += '\n'; break;
                    case 't':  cur_val += '\t'; break;
                    case 'r':  cur_val += '\r'; break;
                    case 'b':  cur_val += '\b'; break;
                    case 'f':  cur_val += '\f'; break;
                    case 'u': {
                        // \uXXXX — consume 4 hex digits and pass through.
                        // For ASCII range (\u0000–\u007F), convert to char.
                        if (i + 4 < len) {
                            const std::string hex = content.substr(i + 1, 4);
                            i += 4;
                            const unsigned long codepoint = std::strtoul(hex.c_str(), nullptr, 16);
                            if (codepoint < 128u) {
                                cur_val += static_cast<char>(codepoint);
                            } else {
                                // Non-ASCII unicode: store the raw \\uXXXX
                                cur_val += "\\u";
                                cur_val += hex;
                            }
                        }
                        break;
                    }
                    default:
                        cur_val += '\\';
                        cur_val += ch;
                        break;
                }
                in_escape = false;
            } else if (ch == '\\') {
                in_escape = true;
            } else if (ch == '"') {
                // End of string value — store the key-value pair.
                values_[cur_key] = cur_val;
                state = State::EXPECT_KEY;
            } else {
                cur_val += ch;
            }
            break;

        // ─────────────────────────────────────────────
        case State::IN_OTHER_VAL:
            // Non-string values end at ',', '}', or whitespace.
            if (ch == ',' || ch == '}' || is_ws) {
                // Trim trailing whitespace from cur_val (shouldn't exist, but safe).
                while (!cur_val.empty() && cur_val.back() == ' ')
                    cur_val.pop_back();

                if (!cur_val.empty()) {
                    values_[cur_key] = cur_val;
                }

                if (ch == '}') {
                    state = State::DONE;
                } else {
                    state = State::EXPECT_KEY;
                }
            } else {
                cur_val += ch;
            }
            break;

        // ─────────────────────────────────────────────
        case State::DONE:
            // Ignore everything after the closing '}'.
            break;
        }
    }

    // If we hit the end of input without seeing '}', warn but don't throw —
    // some config files (especially written by hand) may omit the final brace.
    // The values we parsed up to this point are still valid.
    if (state != State::DONE && state != State::EXPECT_KEY) {
        // Only throw for clearly broken states.
        if (state == State::IN_KEY || state == State::IN_STRING_VAL) {
            throw ConfigError(
                "ConfigLoader: unexpected end of file in " + path_ +
                " — unterminated string.");
        }
        // Otherwise silently accept partial parse (e.g., OUTSIDE_OBJ = empty file).
    }
}

// =============================================================================
// get() / getInt() / getDouble() / getBool()
// =============================================================================

std::string ConfigLoader::get(const std::string& key) const {
    const auto it = values_.find(key);
    if (it == values_.end()) {
        throw ConfigError(
            "ConfigLoader: key not found: '" + key + "' in " + path_);
    }
    return it->second;
}

int ConfigLoader::getInt(const std::string& key) const {
    const std::string val = get(key);
    char* end = nullptr;
    const long result = std::strtol(val.c_str(), &end, 10);
    if (end == val.c_str() || *end != '\0') {
        throw ConfigError(
            "ConfigLoader: key '" + key + "' value '" + val +
            "' is not a valid integer in " + path_);
    }
    return static_cast<int>(result);
}

double ConfigLoader::getDouble(const std::string& key) const {
    const std::string val = get(key);
    char* end = nullptr;
    const double result = std::strtod(val.c_str(), &end);
    if (end == val.c_str() || *end != '\0') {
        throw ConfigError(
            "ConfigLoader: key '" + key + "' value '" + val +
            "' is not a valid number in " + path_);
    }
    return result;
}

bool ConfigLoader::getBool(const std::string& key) const {
    const std::string val = get(key);

    // Canonical true values.
    if (val == "true" || val == "1" || val == "yes" || val == "on")
        return true;

    // Canonical false values.
    if (val == "false" || val == "0" || val == "no" || val == "off")
        return false;

    throw ConfigError(
        "ConfigLoader: key '" + key + "' value '" + val +
        "' is not a valid boolean (expected true/false/1/0/yes/no/on/off) in "
        + path_);
}

bool ConfigLoader::has(const std::string& key) const noexcept {
    return values_.find(key) != values_.end();
}

// =============================================================================
// getOr() variants — no-throw fallback accessors
// =============================================================================

std::string ConfigLoader::getOr(const std::string& key,
                                 const std::string& def) const noexcept {
    const auto it = values_.find(key);
    return (it != values_.end()) ? it->second : def;
}

int ConfigLoader::getIntOr(const std::string& key, int def) const noexcept {
    if (!has(key)) return def;
    try { return getInt(key); } catch (...) { return def; }
}

double ConfigLoader::getDoubleOr(const std::string& key, double def) const noexcept {
    if (!has(key)) return def;
    try { return getDouble(key); } catch (...) { return def; }
}

bool ConfigLoader::getBoolOr(const std::string& key, bool def) const noexcept {
    if (!has(key)) return def;
    try { return getBool(key); } catch (...) { return def; }
}

// =============================================================================
// size()
// =============================================================================
std::size_t ConfigLoader::size() const noexcept {
    return values_.size();
}

// AGENT: done
