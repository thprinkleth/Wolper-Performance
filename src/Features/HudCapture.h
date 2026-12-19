#pragma once

// Has the game hand the HUD and other menus to the graphics thread only when
// something on them changed, and at most a set number of times a second.
namespace HudCapture {
    enum class Status {
        Off,
        Active,
        Unsupported,
    };

    // Game thread, once per frame, outside the UI render pass.
    // `snapshotsPerSecond` limits the hand-overs; zero leaves them unlimited.
    void Update(bool enabled, float snapshotsPerSecond);
    Status CurrentStatus();
    Status SnapshotRateStatus();
} // namespace HudCapture
