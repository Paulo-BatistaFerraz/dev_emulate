#pragma once
// ============================================================================
// connectivity/session_manager.hpp
// ============================================================================
// Multi-session registry and lifecycle manager.
//
// Design:
//   SessionManager owns a named collection of ISession* pointers (raw,
//   non-owning — the sessions themselves are owned by the application).
//   It provides:
//     - registerSession() / getSession() — registry CRUD
//     - connectAll() / disconnectAll()   — bulk lifecycle management
//     - heartbeat()                      — reconnect any disconnected sessions
//     - allConnected()                   — health check predicate
//
//   This is NOT the same as the decorator SessionManager in the stub
//   (which wraps a single ISession).  This is a registry / coordinator.
//
//   Usage example:
//     SessionManager mgr;
//     mgr.registerSession("nasdaq", &nasdaq_session);
//     mgr.registerSession("nyse",   &nyse_session);
//     mgr.registerSession("cboe",   &cboe_session);
//     mgr.connectAll();
//     // ... trading loop ...
//     mgr.heartbeat();  // called periodically by a timer thread
//     mgr.disconnectAll();
//
//   Thread safety: NOT thread-safe.  All calls must be from the same thread,
//   or externally synchronized.
//
// The old decorator-style SessionManager (wrapping a single session with
// reconnect backoff) is preserved via the reconnect logic in heartbeat().
// ============================================================================

#include "../interfaces/i_session.hpp"
#include <string>
#include <unordered_map>
#include <vector>
#include <cstddef>
#include <cstdint>

// ============================================================================
// SessionManager — named registry + bulk lifecycle management for ISession*
// ============================================================================
class SessionManager {
public:
    // =========================================================================
    // Registry operations
    // =========================================================================

    // registerSession() — add a session under the given name.
    // If a session with the same name already exists, it is replaced.
    // The pointer is not owned — the caller retains lifetime responsibility.
    // Precondition: session != nullptr.
    void registerSession(std::string name, ISession* session);

    // getSession() — look up a session by name.
    // Returns nullptr if no session is registered under name.
    [[nodiscard]] ISession* getSession(const std::string& name) const noexcept;

    // removeSession() — deregister a session by name.
    // Does NOT call disconnect on the removed session.
    // Returns true if a session was found and removed.
    bool removeSession(const std::string& name) noexcept;

    // =========================================================================
    // Bulk lifecycle
    // =========================================================================

    // connectAll() — call connect() on every registered session.
    // Sessions that are already connected are skipped (connect() is idempotent).
    void connectAll() noexcept;

    // disconnectAll() — call disconnect() on every registered session.
    void disconnectAll() noexcept;

    // heartbeat() — check all sessions; reconnect any that are disconnected.
    // Called periodically by a timer / polling thread.
    // Logs a warning for each disconnected session found.
    // Attempts to reconnect by calling connect() again.
    // In production: implement exponential backoff via retry counters.
    void heartbeat() noexcept;

    // =========================================================================
    // Health query
    // =========================================================================

    // allConnected() — returns true only if every registered session reports
    //                  isConnected() == true.
    [[nodiscard]] bool allConnected() const noexcept;

    // connectedCount() — number of sessions currently reporting isConnected().
    [[nodiscard]] std::size_t connectedCount() const noexcept;

    // count() — total number of registered sessions.
    [[nodiscard]] std::size_t count() const noexcept { return sessions_.size(); }

    // names() — sorted list of registered session names (for diagnostics).
    [[nodiscard]] std::vector<std::string> names() const noexcept;

private:
    // =========================================================================
    // State
    // =========================================================================
    // Unordered map: name → ISession* (non-owning raw pointer).
    // Insertion order is not preserved; use names() for sorted enumeration.
    std::unordered_map<std::string, ISession*> sessions_;

    // Reconnect attempt counters per session (for exponential backoff logging).
    std::unordered_map<std::string, uint32_t> reconnect_counts_;
};

// AGENT: done
