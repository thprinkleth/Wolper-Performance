#pragma once

// Lets the lighting of characters and objects that do not belong to the local
// player update less often than the game draws frames.
namespace LightingLimiter {
    enum class Status {
        Off,
        Waiting,
        Active,
        Unsupported,
    };

    // Game thread, once per frame. In a match, lighting updates
    // `updatesPerSecond` times a second, or every frame for zero; outOfSight
    // slows lighting of actors nobody can see further.
    void Update(float updatesPerSecond, bool outOfSight, bool inMatch);
    Status CurrentStatus();
} // namespace LightingLimiter
