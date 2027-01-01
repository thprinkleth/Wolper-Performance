#pragma once

// The refresh rate of the monitor the game window is on.
namespace DisplayRate {
    // Game thread. Wine display queries can round-trip to the compositor.
    void Refresh(bool proton);
    // Presentation thread. Recheck after a display change.
    void Invalidate();
    // Refreshes a second, or zero until a monitor has been read. Any thread.
    unsigned Hertz();
} // namespace DisplayRate
