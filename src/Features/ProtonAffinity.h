#pragma once

namespace ProtonAffinity {
    enum class Status {
        Off,
        Waiting,
        Active,
        Unavailable,
        RestoreFailed
    };

    // The game thread owns both handles. Present only identifies its caller.
    void Update(bool enabled);
    void OnPresent();
    Status CurrentStatus();
} // namespace ProtonAffinity
