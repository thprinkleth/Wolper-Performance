#pragma once

#include <windows.h>

// While the mouse aims, the game's message loop takes the pointer's position
// from Windows 20 times a second instead of 250. Aim comes from DirectInput,
// which still gets every mouse report.
namespace MouseMessages {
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
} // namespace MouseMessages
