#pragma once

// Keeps the local player's movement updates to the server within what the
// connection and the game's list of waiting moves can carry at very high
// frame rates. Always on.
namespace MoveReplication {
    // Game thread, once per frame.
    void Update();
} // namespace MoveReplication
