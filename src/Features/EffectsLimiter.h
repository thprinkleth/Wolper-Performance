#pragma once

// Paces particle systems out of sight (30 Hz) and optionally ambient map
// emitters (AEmitter, 15 Hz) without touching visible champion or ability
// effects.
namespace EffectsLimiter {
    enum class Status {
        Off,
        Waiting,
        Active,
        Unsupported,
    };

    // Game thread, once per frame.
    void Update(bool outOfSight, bool ambientMapEffects, bool inMatch);
    Status CurrentStatus();
} // namespace EffectsLimiter
