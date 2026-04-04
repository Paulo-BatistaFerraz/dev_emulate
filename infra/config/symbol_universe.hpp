#pragma once
// =============================================================================
// symbol_universe.hpp — Symbol ID ↔ Ticker Mapping (Header-Only)
// =============================================================================
//
// OVERVIEW
// --------
// SymbolUniverse is the canonical registry of all tradable instruments in the
// system. It provides:
//   - Bidirectional lookup: ticker string → SymbolInfo, numeric ID → SymbolInfo
//   - Compile-time-safe access via typed methods (no void* or string comparisons
//     on the hot path)
//   - Loading from a JSON config section via loadFromConfig()
//   - Static symbol registration via add() for testing / manual setup
//
// WHY NUMERIC IDs ON THE HOT PATH?
// ---------------------------------
// MDMessage stores the symbol as a uint32_t (4 bytes), not a string (8–24 bytes).
// This is a deliberate design choice:
//
//   - Comparison: uint32_t == uint32_t is 1 clock cycle.
//                 std::string == std::string is 1–8 cycles + potential cache miss.
//
//   - Hash map lookup (uint32_t): 1 multiplication + 1 comparison.
//     Hash map lookup (std::string): N character reads + hash computation.
//
//   - Cache: uint32_t fits in a register. std::string holds a pointer.
//
//   - In the order book, the symbol ID is the primary key for every Level 2
//     update. Processing 1 million book updates per second means 1 million
//     symbol lookups. At 1 ns each vs 10 ns each, that's the difference between
//     consuming 0.1% and 1% of the core's time on symbol routing alone.
//
// The trade-off: human-readable logs must convert the ID back to a ticker.
// That conversion happens offline (log replay) where latency doesn't matter.
//
// SYMBOL INFO STRUCTURE
// ---------------------
// SymbolInfo carries the fields needed for trading decisions:
//   id          — numeric identifier used in MDMessage
//   ticker      — e.g., "AAPL", "ES", "BTC-USD" (max 15 chars + null)
//   tick_size   — minimum price increment (0.01 for equities, 0.25 for ES)
//   lot_size    — minimum order quantity (1 for equities, 1 for futures)
//   venue_mask  — bitmask of venues where this symbol trades
//               — bit 0 = NASDAQ, bit 1 = NYSE, bit 2 = CME, etc.
//   multiplier  — contract multiplier for futures/options (50 for ES = $50/point)
//
// VENUE MASK
// ----------
// A bitmask allows a symbol to trade on multiple venues simultaneously:
//   VENUE_NASDAQ = 0x01
//   VENUE_NYSE   = 0x02
//   VENUE_CME    = 0x04
//   VENUE_CBOE   = 0x08
//
//   AAPL on NASDAQ+NYSE: venue_mask = 0x03
//   ES futures on CME:   venue_mask = 0x04
//
// The Dispatcher uses venue_mask to route feeds:
//   if (sym.venue_mask & VENUE_NASDAQ) subscribe_nasdaq(sym.id);
//
// CAPACITY
// --------
// The default MaxSymbols = 4096 handles typical institutional universes:
//   - S&P 500 members + options chains: ~2000 symbols
//   - Top 200 futures contracts: ~200 symbols
//   - Crypto spot + perps: ~500 symbols
//   Total: ~2700, fits in 4096
//
// The storage is a fixed-size array (no heap). All 4096 SymbolInfo structs
// are contiguous in memory, which means scanning the universe for batch
// operations (e.g., subscribe all NASDAQ symbols) is cache-friendly.
//
// ID ASSIGNMENT
// -------------
// IDs are assigned sequentially: the first add() call assigns ID 0, the second
// assigns ID 1, etc. This guarantees IDs are dense (no gaps), which allows
// using the ID as an array index in the order book engine:
//   book_[symbol_id].apply(msg);  // O(1) book access, no hash map needed
//
// If IDs come from an external source (e.g., exchange's numerical identifiers),
// use addWithId() to specify the ID explicitly.
//
// THREAD SAFETY
// -------------
// NOT thread-safe for writes. All add() calls must happen during initialisation
// (single-threaded) before the trading engine starts. After init, the universe
// is read-only and tickerOf()/idOf() are safe to call from any thread without
// synchronisation.
//
// CONFIG FILE FORMAT
// ------------------
// SymbolUniverse::loadFromConfig() reads from a ConfigLoader using keys with
// the prefix "symbol.N." where N is 0-based index:
//
//   "symbol.0.ticker":     "ES",
//   "symbol.0.tick_size":  0.25,
//   "symbol.0.lot_size":   1,
//   "symbol.0.venue_mask": 4,
//   "symbol.0.multiplier": 50.0,
//
//   "symbol.1.ticker":     "NQ",
//   "symbol.1.tick_size":  0.25,
//   "symbol.1.lot_size":   1,
//   "symbol.1.venue_mask": 4,
//   "symbol.1.multiplier": 20.0,
//
// USAGE
// -----
//   // Startup:
//   ConfigLoader cfg("config/system.json");
//   SymbolUniverse universe;
//   universe.loadFromConfig(cfg);
//
//   // On market data message:
//   const SymbolInfo* sym = universe.find(msg.symbol);
//   if (!sym) { /* unknown symbol — drop */ return; }
//   double notional = msg.qty * msg.price * sym->multiplier;
//
//   // In log replay:
//   std::printf("Symbol: %s\n", universe.tickerOf(msg.symbol));

#include <cstdint>
#include <cstring>
#include <cstddef>
#include <cassert>
#include <string_view>
#include <unordered_map>
#include <string>
#include "config_loader.hpp"

// =============================================================================
// Venue bitmask constants
// =============================================================================
static constexpr uint32_t VENUE_NASDAQ = 0x01u;
static constexpr uint32_t VENUE_NYSE   = 0x02u;
static constexpr uint32_t VENUE_CME    = 0x04u;
static constexpr uint32_t VENUE_CBOE   = 0x08u;
static constexpr uint32_t VENUE_BATS   = 0x10u;
static constexpr uint32_t VENUE_IEX    = 0x20u;
static constexpr uint32_t VENUE_CRYPTO = 0x40u;
static constexpr uint32_t VENUE_ALL    = 0xFFFFFFFFu;

// =============================================================================
// SymbolInfo — metadata for a single tradable instrument
// =============================================================================
struct SymbolInfo {
    uint32_t id;            // numeric ID used in MDMessage (dense, from 0)
    char     ticker[16];    // null-terminated ticker string (e.g., "AAPL")
    double   tick_size;     // minimum price increment
    uint32_t lot_size;      // minimum order quantity
    uint32_t venue_mask;    // bitmask of venues (see VENUE_* constants)
    double   multiplier;    // contract multiplier (1.0 for stocks, 50.0 for ES)

    // Convenience: check if this symbol trades on a given venue.
    [[nodiscard]] bool tradesOn(uint32_t venue_bit) const noexcept {
        return (venue_mask & venue_bit) != 0u;
    }

    // Convenience: get ticker as a string_view (no allocation).
    [[nodiscard]] std::string_view tickerView() const noexcept {
        return std::string_view(ticker);
    }
};

// =============================================================================
// SymbolUniverse
// =============================================================================
template<std::size_t MaxSymbols = 4096>
class SymbolUniverse {
    static_assert(MaxSymbols > 0, "MaxSymbols must be > 0.");

public:
    SymbolUniverse() noexcept : count_(0) {}

    // Non-copyable: the hash maps contain iterators into the symbols_ array.
    SymbolUniverse(const SymbolUniverse&)            = delete;
    SymbolUniverse& operator=(const SymbolUniverse&) = delete;

    // -------------------------------------------------------------------------
    // add() — register a new symbol with auto-assigned ID
    // -------------------------------------------------------------------------
    // Returns the assigned ID on success.
    // Returns UINT32_MAX if the universe is full or if the ticker already exists.
    [[nodiscard]] uint32_t add(std::string_view ticker,
                                double   tick_size  = 0.01,
                                uint32_t lot_size   = 1,
                                uint32_t venue_mask = VENUE_ALL,
                                double   multiplier = 1.0) noexcept {
        if (count_ >= MaxSymbols) return UINT32_MAX;
        if (ticker.empty() || ticker.size() >= 16) return UINT32_MAX;
        if (hasTicker(ticker)) return UINT32_MAX;  // duplicate ticker

        const uint32_t id = static_cast<uint32_t>(count_);

        SymbolInfo& s = symbols_[count_];
        s.id         = id;
        s.tick_size  = tick_size;
        s.lot_size   = lot_size;
        s.venue_mask = venue_mask;
        s.multiplier = multiplier;

        // Safe copy of ticker string (null-terminate explicitly).
        std::memset(s.ticker, 0, sizeof(s.ticker));
        std::memcpy(s.ticker, ticker.data(), ticker.size());

        // Build reverse lookup indices.
        id_to_index_[id]                    = count_;
        ticker_to_index_[std::string(ticker)] = count_;

        ++count_;
        return id;
    }

    // -------------------------------------------------------------------------
    // addWithId() — register with an explicit (externally assigned) ID
    // -------------------------------------------------------------------------
    // The ID must be < MaxSymbols and not already in use.
    // Returns true on success, false on collision or range error.
    [[nodiscard]] bool addWithId(uint32_t id,
                                  std::string_view ticker,
                                  double   tick_size  = 0.01,
                                  uint32_t lot_size   = 1,
                                  uint32_t venue_mask = VENUE_ALL,
                                  double   multiplier = 1.0) noexcept {
        if (id >= MaxSymbols)   return false;
        if (count_ >= MaxSymbols) return false;
        if (ticker.empty() || ticker.size() >= 16) return false;
        if (hasTicker(ticker))    return false;
        if (id_to_index_.count(id)) return false;

        const std::size_t idx = count_;

        SymbolInfo& s = symbols_[idx];
        s.id         = id;
        s.tick_size  = tick_size;
        s.lot_size   = lot_size;
        s.venue_mask = venue_mask;
        s.multiplier = multiplier;

        std::memset(s.ticker, 0, sizeof(s.ticker));
        std::memcpy(s.ticker, ticker.data(), ticker.size());

        id_to_index_[id]                    = idx;
        ticker_to_index_[std::string(ticker)] = idx;

        ++count_;
        return true;
    }

    // -------------------------------------------------------------------------
    // find() by numeric ID
    // -------------------------------------------------------------------------
    // Returns a pointer to the SymbolInfo if found, nullptr otherwise.
    // O(1) hash map lookup. Hot path safe.
    [[nodiscard]] const SymbolInfo* find(uint32_t id) const noexcept {
        const auto it = id_to_index_.find(id);
        if (it == id_to_index_.end()) return nullptr;
        return &symbols_[it->second];
    }

    // -------------------------------------------------------------------------
    // find() by ticker string
    // -------------------------------------------------------------------------
    // O(1) hash map lookup. Used at startup / config time only — prefer
    // numeric ID lookup on the hot path.
    [[nodiscard]] const SymbolInfo* find(std::string_view ticker) const noexcept {
        const auto it = ticker_to_index_.find(std::string(ticker));
        if (it == ticker_to_index_.end()) return nullptr;
        return &symbols_[it->second];
    }

    // -------------------------------------------------------------------------
    // tickerOf() — get the ticker string for a given ID
    // -------------------------------------------------------------------------
    // Returns "" if the ID is not registered.
    [[nodiscard]] std::string_view tickerOf(uint32_t id) const noexcept {
        const SymbolInfo* s = find(id);
        return s ? s->tickerView() : std::string_view{};
    }

    // -------------------------------------------------------------------------
    // idOf() — get the numeric ID for a given ticker
    // -------------------------------------------------------------------------
    // Returns UINT32_MAX if the ticker is not registered.
    [[nodiscard]] uint32_t idOf(std::string_view ticker) const noexcept {
        const SymbolInfo* s = find(ticker);
        return s ? s->id : UINT32_MAX;
    }

    // -------------------------------------------------------------------------
    // has() — existence checks
    // -------------------------------------------------------------------------
    [[nodiscard]] bool has(uint32_t id) const noexcept {
        return id_to_index_.count(id) > 0;
    }

    [[nodiscard]] bool hasTicker(std::string_view ticker) const noexcept {
        return ticker_to_index_.count(std::string(ticker)) > 0;
    }

    // -------------------------------------------------------------------------
    // size() — number of registered symbols
    // -------------------------------------------------------------------------
    [[nodiscard]] std::size_t size() const noexcept {
        return count_;
    }

    [[nodiscard]] bool empty() const noexcept {
        return count_ == 0;
    }

    // -------------------------------------------------------------------------
    // at() — access the Nth symbol in insertion order
    // -------------------------------------------------------------------------
    // Useful for iterating all symbols at startup (subscribe all, etc.).
    // Asserts in debug builds if idx >= count_.
    [[nodiscard]] const SymbolInfo& at(std::size_t idx) const noexcept {
        assert(idx < count_ && "SymbolUniverse::at() index out of range.");
        return symbols_[idx];
    }

    // -------------------------------------------------------------------------
    // loadFromConfig() — populate universe from a ConfigLoader
    // -------------------------------------------------------------------------
    // Reads keys of the form "symbol.N.field" where N is 0-based index.
    // Stops when no "symbol.N.ticker" key is found for index N.
    //
    // Returns the number of symbols loaded.
    std::size_t loadFromConfig(const ConfigLoader& cfg) {
        const std::size_t prev_count = count_;

        for (std::size_t n = 0; n < MaxSymbols; ++n) {
            const std::string prefix = "symbol." + std::to_string(n) + ".";

            const std::string ticker_key = prefix + "ticker";
            if (!cfg.has(ticker_key)) break;  // no more symbols

            const std::string ticker    = cfg.get(ticker_key);
            const double  tick_size     = cfg.getDoubleOr(prefix + "tick_size",  0.01);
            const int     lot_size_i    = cfg.getIntOr   (prefix + "lot_size",   1);
            const int     venue_mask_i  = cfg.getIntOr   (prefix + "venue_mask", static_cast<int>(VENUE_ALL));
            const double  multiplier    = cfg.getDoubleOr(prefix + "multiplier", 1.0);

            const uint32_t lot_size    = static_cast<uint32_t>(lot_size_i  >= 0 ? lot_size_i  : 1);
            const uint32_t venue_mask  = static_cast<uint32_t>(venue_mask_i >= 0 ? venue_mask_i : VENUE_ALL);

            // If an explicit ID is provided, use addWithId; otherwise auto-assign.
            if (cfg.has(prefix + "id")) {
                const uint32_t explicit_id = static_cast<uint32_t>(cfg.getInt(prefix + "id"));
                addWithId(explicit_id, ticker, tick_size, lot_size, venue_mask, multiplier);
            } else {
                add(ticker, tick_size, lot_size, venue_mask, multiplier);
            }
        }

        return count_ - prev_count;
    }

    // -------------------------------------------------------------------------
    // clear() — remove all symbols (primarily for testing)
    // -------------------------------------------------------------------------
    void clear() noexcept {
        count_ = 0;
        id_to_index_.clear();
        ticker_to_index_.clear();
    }

private:
    // ─────────────────────────────────────────────────────────────────────────
    // Storage
    // ─────────────────────────────────────────────────────────────────────────

    // Flat array of SymbolInfo structs — contiguous for cache-friendly iteration.
    // sizeof(SymbolInfo) = 16(ticker) + 8(id,lot,venue,pad) + 8(tick) + 8(mult)
    //                    = ~48 bytes. 4096 symbols = 196 KB — fits in L2.
    SymbolInfo symbols_[MaxSymbols];

    // Count of registered symbols (also the next auto-assign ID).
    std::size_t count_;

    // Reverse lookup maps. These live on the heap (std::unordered_map) but
    // are only used at startup (loadFromConfig) and in log replay — never on
    // the hot MDMessage path, which uses numeric IDs exclusively.
    std::unordered_map<uint32_t, std::size_t>    id_to_index_;
    std::unordered_map<std::string, std::size_t> ticker_to_index_;
};

// Convenience alias for the default (4096-symbol) universe.
using DefaultSymbolUniverse = SymbolUniverse<4096>;

// AGENT: done
