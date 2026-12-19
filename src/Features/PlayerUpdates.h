#pragma once

// Measures the position updates the server sends for other players while
// they move: how many a second, how evenly, and how far each one puts a
// player from where the game had them.
namespace PlayerUpdates {
    struct Stats {
        // False until enough updates came in, and after seconds without.
        bool known = false;
        // Every moving player together, and the one with the fewest.
        float perSecond = 0.0f;
        float lowestPerSecond = 0.0f;
        // The usual change from one gap between updates to the next. Updates
        // are seen once a frame, so it never reads below the frame time's
        // share.
        float jitterMs = 0.0f;
        // From where the game had a player to where an update put them, in
        // game units.
        float correction = 0.0f;
        float largestCorrection = 0.0f;
    };

    // Game thread, once per frame. Until first enabled in a match nothing is
    // hooked, and while off nothing is measured.
    void Update(bool enabled, bool inMatch);
    // Any thread.
    Stats Latest();
} // namespace PlayerUpdates
