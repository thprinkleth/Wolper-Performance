#pragma once

// The refresh rate of the monitor the game window is on.
namespace DisplayRate {
    // Game thread, once per frame. Reads the monitor about once a second, so
    // a window moved to another monitor follows shortly.
    void Refresh();
    // Refreshes a second, or zero until a monitor has been read. Any thread.
    unsigned Hertz();
} // namespace DisplayRate
