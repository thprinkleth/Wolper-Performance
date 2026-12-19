#pragma once

namespace SDK {
    class AActor;
} // namespace SDK

// The local player's pawn, controller, and camera target, which the rate
// limiters always update every frame.
namespace LocalActors {
    // Game thread, once per frame.
    void Refresh();
    // Whether the actor is one of them, or is owned by, fired by, or standing
    // on one of them. Any thread.
    bool Owns(const SDK::AActor* actor);
} // namespace LocalActors
