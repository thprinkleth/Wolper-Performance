#pragma once

#include <windows.h>

// While the mouse aims, a thread of the mod reads the mouse as raw input in
// DirectInput's place and hands the game the same reports when it asks its
// DirectInput device for them. DirectInput's reading leaves Windows sending
// the game pointer messages; this one turns them off, so the game's message
// loop has nothing to fetch for a moving mouse. Buttons and the wheel are
// posted to the game's window from the reader.
namespace MouseReader {
    enum class Status {
        Off,
        // On, with a pointer on screen or the game not in front.
        Waiting,
        Active,
        Unsupported,
    };

    // Game thread, once per frame. `aiming`: no pointer is on screen and the
    // mouse turns the view.
    void Update(bool enabled, HWND gameWindow, bool aiming);
    Status CurrentStatus();
} // namespace MouseReader
