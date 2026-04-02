#pragma once
#include <atomic>

// Hard stop. Once armed, no orders leave the system.
// Thread-safe: arm() can be called from any thread (signal handler, risk thread, ops).
// Checked by KillSwitchCheck at the head of every risk pipeline run.
// Reset requires manual operator intervention — intentional.

class KillSwitch {
public:
    void arm() noexcept {
        armed_.store(true, std::memory_order_seq_cst);
    }

    bool isArmed() const noexcept {
        return armed_.load(std::memory_order_acquire);
    }

    // Manual reset — requires explicit operator action, not automatic
    void reset() noexcept {
        armed_.store(false, std::memory_order_seq_cst);
    }

private:
    std::atomic<bool> armed_{false};
};

// Global instance — checked on every order send
inline KillSwitch g_kill_switch;
