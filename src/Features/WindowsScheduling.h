#pragma once

#include "src/PerformanceState.h"

// How Windows schedules the game: thread priority, Multimedia Class Scheduler
// Service ("Games" task) on the game and render threads, and whether power
// throttling may slow the process down.
namespace WindowsScheduling {
    // Game thread, once per frame. Applies settings that changed.
    void Update(PerformanceProduct::GamePriority priority, bool fullSpeedInBackground, bool gameScheduling);
    // Presentation thread, once per Present. Registers or reverts MMCSS on
    // the render thread when `gameScheduling` changes.
    void OnPresent();
    // Whether Windows rejected the power throttling opt-out.
    bool FullSpeedFailed();
    // Whether MMCSS ("Games") is currently active on the game thread.
    bool GameSchedulingActive();
    // Whether Windows rejected MMCSS registration.
    bool GameSchedulingFailed();
} // namespace WindowsScheduling
