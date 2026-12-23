#pragma once

// Stops a crash of the engine's: objects waiting for their clean-up are added
// to a list under a lock, but the list was taken away without it. Always on.
namespace PendingCleanup {
    // Game thread, once per frame.
    void Update();
} // namespace PendingCleanup
