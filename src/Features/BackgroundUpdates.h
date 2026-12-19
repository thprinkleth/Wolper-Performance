#pragma once

// Runs per-frame engine work that nobody sees or hears change faster than a
// fixed rate at that rate in a match: texture streaming decisions, the
// navigation library's updates in online matches, the positions of sound
// emitters, the checks for sounds behind walls, and Discord's callbacks.
namespace BackgroundUpdates {
    enum class Status {
        Off,
        Waiting,
        Active,
        // Some of the work could not be found; the rest is limited.
        Partial,
        Unsupported,
    };

    // Game thread, once per frame.
    void Update(bool enabled, bool inMatch);
    Status CurrentStatus();
} // namespace BackgroundUpdates
