#pragma once

// Serves the game's aligned allocations (UE3 FMallocAnsi) and C runtime heap
// allocations (Scaleform, Wwise, PhysX, STL) from mimalloc instead of the
// Windows heap.
namespace GameAllocator {
    enum class Status {
        Off,
        Active,
        Unsupported,
    };

    // Game thread, once per frame.
    void Update(bool enabled);
    Status CurrentStatus();
} // namespace GameAllocator
