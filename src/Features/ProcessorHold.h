#pragma once

// Keeps the game and render threads from handing their processor to other
// programs. The game releases a lock with Sleep(0) twice a frame, PeekMessage
// yields after a hundred calls that found nothing, and graphics drivers poll
// with Sleep(0) inside Present; when any other thread waits for that
// processor, Windows runs it for a whole time slice, a frame of 20 ms or more.
// On these two threads such a call returns at once instead.
namespace ProcessorHold {
    enum class Status {
        Off,
        Active,
        Unsupported,
    };

    // Game thread, once per frame. No hooks are installed while off.
    void Update(bool enabled);
    Status CurrentStatus();
} // namespace ProcessorHold
