#pragma once

#include "src/PerformanceState.h"

// Moves the game's timed garbage collection, which pauses a frame for about
// 30 ms, away from the fighting in a match.
namespace GarbageCollection {
    enum class Status {
        Off,
        Waiting,
        Active,
        Unsupported,
    };

    // Game thread, once per frame. Collection only changes in a match.
    void Update(PerformanceProduct::MemoryCleanup cleanup, bool inMatch, bool foreground);
    Status CurrentStatus();
} // namespace GarbageCollection
