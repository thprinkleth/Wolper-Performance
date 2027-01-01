#pragma once

#include <cstdint>

// Drops announcer lines that got old in the queue while another window was in
// front, and stops a playing line before the next one starts. Without the
// hook, only the queue's wait timer is kept on real time.
// Called after the local controller has been refreshed on the game thread.
namespace AltTabAudio {
    void Update(std::uint64_t sequence, bool foreground, bool inMatch, bool enabled);
} // namespace AltTabAudio
