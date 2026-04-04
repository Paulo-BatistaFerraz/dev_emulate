// ============================================================================
// connectivity/session_manager.cpp
// ============================================================================
// Implementation of SessionManager — multi-session registry and lifecycle
// coordinator for ISession* pointers.
//
// Design notes:
//   - All sessions are stored by raw non-owning pointer.  The application owns
//     the concrete session objects (OuchSession, FixSession, BoeSession).
//   - heartbeat() is designed to be called from a periodic timer (e.g., every
//     30 seconds).  It checks each session's isConnected() and attempts
//     reconnection if needed.
//   - reconnect_counts_ tracks how many times each session has been
//     automatically reconnected since startup — useful for alerting.
//   - No exceptions: all public methods are noexcept except those that involve
//     potential allocation (registerSession, removeSession — may throw OOM from
//     unordered_map; marked with explicit comments).
// ============================================================================

#include "session_manager.hpp"
#include <cstdio>
#include <algorithm>
#include <cassert>

// ============================================================================
// registerSession() — add or replace a session in the registry
// ============================================================================
// Precondition: session != nullptr (asserted in debug, silently ignored in release).
// If a session with the given name already exists, it is replaced without
// calling disconnect on the old one.
// ============================================================================
void SessionManager::registerSession(std::string name, ISession* session)
{
    assert(session != nullptr && "registerSession: session pointer must not be null");
    if (session == nullptr) return;

    // Update or insert.  If the name was already registered, the old pointer
    // is simply overwritten.  Production: assert(!sessions_.count(name)) to
    // catch accidental double-registration.
    sessions_[name]          = session;
    reconnect_counts_[name]  = 0u;

    std::printf("[SessionManager] registered session '%s'\n", name.c_str());
}

// ============================================================================
// getSession() — look up a session by name
// ============================================================================
// Returns nullptr if no session is registered under name.
// ============================================================================
ISession* SessionManager::getSession(const std::string& name) const noexcept
{
    const auto it = sessions_.find(name);
    if (it == sessions_.end()) return nullptr;
    return it->second;
}

// ============================================================================
// removeSession() — deregister a session by name
// ============================================================================
// Does NOT call disconnect on the removed session — the caller is responsible.
// Returns true if the session was found and removed, false if not found.
// ============================================================================
bool SessionManager::removeSession(const std::string& name) noexcept
{
    const auto it = sessions_.find(name);
    if (it == sessions_.end()) return false;

    sessions_.erase(it);
    reconnect_counts_.erase(name);

    std::printf("[SessionManager] removed session '%s'\n", name.c_str());
    return true;
}

// ============================================================================
// connectAll() — call connect() on every registered session
// ============================================================================
// Sessions already connected are not double-connected (connect() is idempotent
// in all concrete implementations).
// ============================================================================
void SessionManager::connectAll() noexcept
{
    if (sessions_.empty()) {
        std::printf("[SessionManager] connectAll() called with no registered sessions\n");
        return;
    }

    std::printf("[SessionManager] connectAll() — connecting %zu session(s)\n",
                sessions_.size());

    for (auto& [name, session] : sessions_) {
        if (session->isConnected()) {
            std::printf("[SessionManager]   '%s' already connected — skipping\n",
                        name.c_str());
            continue;
        }
        std::printf("[SessionManager]   connecting '%s'...\n", name.c_str());
        session->connect();
        if (session->isConnected()) {
            // Reset reconnect counter on successful connect.
            reconnect_counts_[name] = 0u;
            std::printf("[SessionManager]   '%s' connected OK\n", name.c_str());
        } else {
            std::printf("[SessionManager]   '%s' connect FAILED\n", name.c_str());
        }
    }
}

// ============================================================================
// disconnectAll() — call disconnect() on every registered session
// ============================================================================
// Order of disconnection is unspecified (unordered_map iteration).
// In production: disconnect in reverse dependency order if sessions depend
// on each other (e.g., market data before order entry).
// ============================================================================
void SessionManager::disconnectAll() noexcept
{
    std::printf("[SessionManager] disconnectAll() — disconnecting %zu session(s)\n",
                sessions_.size());

    for (auto& [name, session] : sessions_) {
        if (!session->isConnected()) {
            std::printf("[SessionManager]   '%s' not connected — skipping\n",
                        name.c_str());
            continue;
        }
        std::printf("[SessionManager]   disconnecting '%s'...\n", name.c_str());
        session->disconnect();
        std::printf("[SessionManager]   '%s' disconnected\n", name.c_str());
    }
}

// ============================================================================
// heartbeat() — check all sessions and reconnect any that have dropped
// ============================================================================
// Designed to be called periodically (e.g., every 30 seconds from a timer).
//
// Algorithm:
//   For each registered session:
//     1. If connected: no action.
//     2. If disconnected:
//        a. Increment reconnect_count for this session.
//        b. Log a warning with the reconnect count.
//        c. Call connect().
//        d. If still disconnected: log failure.
//        e. If now connected: log success, reset count.
//
// Production enhancement: implement exponential backoff.
//   reconnect_delay = min(retry_delay_ms * 2^count, max_delay_ms)
// ============================================================================
void SessionManager::heartbeat() noexcept
{
    for (auto& [name, session] : sessions_) {
        if (session->isConnected()) {
            // Healthy — nothing to do.
            continue;
        }

        // Session is down.  Increment counter and attempt reconnect.
        const uint32_t attempt = ++reconnect_counts_[name];

        std::printf("[SessionManager] WARNING: session '%s' disconnected "
                    "(reconnect attempt #%u)\n",
                    name.c_str(), static_cast<unsigned>(attempt));

        // Attempt reconnection.
        session->connect();

        if (session->isConnected()) {
            std::printf("[SessionManager] session '%s' reconnected successfully "
                        "on attempt #%u\n",
                        name.c_str(), static_cast<unsigned>(attempt));
            // Reset counter after successful reconnect.
            reconnect_counts_[name] = 0u;
        } else {
            std::printf("[SessionManager] session '%s' reconnect attempt #%u FAILED"
                        " — will retry on next heartbeat\n",
                        name.c_str(), static_cast<unsigned>(attempt));
            // Production: implement circuit-breaker after max_retries exceeded.
        }
    }
}

// ============================================================================
// allConnected() — returns true iff every session is connected
// ============================================================================
bool SessionManager::allConnected() const noexcept
{
    if (sessions_.empty()) return false;

    for (const auto& [name, session] : sessions_) {
        if (!session->isConnected()) return false;
    }
    return true;
}

// ============================================================================
// connectedCount() — number of sessions currently connected
// ============================================================================
std::size_t SessionManager::connectedCount() const noexcept
{
    std::size_t count = 0u;
    for (const auto& [name, session] : sessions_) {
        if (session->isConnected()) ++count;
    }
    return count;
}

// ============================================================================
// names() — sorted list of all registered session names
// ============================================================================
// Returns a sorted vector of names for deterministic diagnostic output.
// Sorting is O(n log n) in the number of sessions — fine for small n.
// ============================================================================
std::vector<std::string> SessionManager::names() const noexcept
{
    std::vector<std::string> result;
    result.reserve(sessions_.size());
    for (const auto& [name, session] : sessions_) {
        result.push_back(name);
    }
    std::sort(result.begin(), result.end());
    return result;
}

// AGENT: done
