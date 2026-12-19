#pragma once

// Keeps the game's DirectInput controllers acquired between frames instead of
// letting the game release and acquire each one again every frame.
namespace ControllerPolling {
    enum class Status {
        Off,
        Active,
        Unsupported,
    };

    // Game thread, once per frame.
    void Update(bool enabled);
    Status CurrentStatus();
    // Controllers kept acquired right now.
    int KeptControllers();
} // namespace ControllerPolling
