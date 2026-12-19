#pragma once

namespace HudRefreshLimiter {
    enum class Status {
        Off,
        Waiting,
        Active,
        Unsupported,
    };

    // Game thread, once per frame. The HUD updates `updatesPerSecond` times a
    // second, or every frame for zero. In a match the interface's animations
    // advance at the HUD's rate too. Replay playback is never limited.
    void Update(float updatesPerSecond, bool inMatch);
    Status CurrentStatus();
} // namespace HudRefreshLimiter
