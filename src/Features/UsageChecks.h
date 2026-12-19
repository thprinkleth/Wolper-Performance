#pragma once

// Moves the game's own CPU usage checks, which stall a frame for several
// milliseconds every 20 seconds, to a background thread.
namespace UsageChecks {
    enum class Status {
        Off,
        Active,
        Unsupported,
    };

    // Game thread, once per frame.
    void Update(bool enabled);
    Status CurrentStatus();
} // namespace UsageChecks
