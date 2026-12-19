#pragma once

#include <vector>

// Keeps the user's other programs off the reserved cores, or off every core
// with extra cache. Like the game's own, a program's CPU Sets are a
// scheduling default: threads that chose
// their CPUs themselves stay where they are. Programs of other users and
// protected ones cannot be moved.
namespace CoreClearing {
    // Game thread. `allowed` holds the CPU set ids other programs may still
    // use; empty gives every moved program its CPUs back. A worker applies it
    // and keeps moving programs that start later.
    void Apply(std::vector<unsigned long> allowed);
    // Running programs kept off the game's cores; negative until the first
    // pass has finished.
    int MovedPrograms();
    // False when the host cannot query or set other processes' CPU sets
    // (for example, under Wine/Proton on Linux).
    bool Supported();
} // namespace CoreClearing
