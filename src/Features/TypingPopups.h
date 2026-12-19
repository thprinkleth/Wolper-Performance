#pragma once

// Limits how often the game's message loop hides typing (IME) pop-ups, which
// it otherwise does for every window message, mouse movements included.
namespace TypingPopups {
    enum class Status {
        Off,
        Active,
        Unsupported,
    };

    // Game thread, once per frame, outside the message loop.
    void Update(bool enabled);
    Status CurrentStatus();
} // namespace TypingPopups
