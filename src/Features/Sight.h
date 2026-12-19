#pragma once

// Whether something was drawn lately, from the last render times the engine
// stamps on actors and components in world seconds when it draws them.
// Anything behind the camera or hidden behind walls keeps an old time.
namespace Sight {
    // How often limited things update while out of sight.
    constexpr float kUpdatesPerSecond = 30.f;

    // Game thread, once per frame.
    void Refresh();
    // Uses the owner's time for a component the engine never drew, and
    // counts something neither was ever drawn as seen, since a new effect
    // has nothing to draw until it updates. Any thread.
    bool Seen(float lastRenderTime, float ownerLastRenderTime);
} // namespace Sight
