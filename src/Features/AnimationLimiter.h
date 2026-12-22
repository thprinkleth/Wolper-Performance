#pragma once

// Lets characters and objects that do not belong to the local player, and the
// local player's own body while the game hides it, animate less often than
// the game draws frames.
namespace AnimationLimiter {
    enum class Status {
        Off,
        Waiting,
        Active,
        Unsupported,
    };

    // Game thread, once per frame. In a match, meshes animate
    // `updatesPerSecond` times a second, or every frame for zero; outOfSight
    // slows meshes nobody can see further. The local player's hidden body
    // animates `hiddenBodyUpdatesPerSecond` times a second, or every frame
    // for zero. reuseBounds keeps the bounds of a mesh that was not animated
    // since they were last worked out, moving them along with the mesh.
    void Update(float updatesPerSecond, bool outOfSight, float hiddenBodyUpdatesPerSecond, bool reuseBounds, bool inMatch);
    Status CurrentStatus();
} // namespace AnimationLimiter
