#pragma once

// Upgrades Paladins.exe's zero/low-spin critical sections to spin briefly in
// user mode (4000 iterations) before falling into a kernel wait, reducing
// short-lock context-switch stalls across the game, render, and worker threads.
//
// Zero IAT slots are modified while off, and turning it off restores the
// original KERNEL32.dll pointers immediately.
namespace SpinLocks {
    enum class Status {
        Off,
        Active,
        Unsupported,
    };

    // Game thread, once per frame.
    void Update(bool enabled);
    Status CurrentStatus();
} // namespace SpinLocks
