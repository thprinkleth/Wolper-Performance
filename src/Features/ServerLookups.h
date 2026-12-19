#pragma once

// Makes the game look up its servers every 10 minutes instead of every
// 30 seconds, and holds lookups back while a match is running. Each lookup
// freezes the game thread for nearly half a second.
namespace ServerLookups {
    enum class Status {
        Off,
        Active,
        Unsupported,
    };

    // Game thread, once per frame.
    void Update(bool enabled, bool inMatch);
    Status CurrentStatus();
} // namespace ServerLookups
