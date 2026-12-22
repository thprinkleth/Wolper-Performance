#pragma once

// A memory clean-up first finds every object still in use, which holds the
// game thread for most of the clean-up. This does that search in place of
// the engine's, with the same result in less time.
namespace CleanupWalk {
    enum class Status {
        Off,
        Active,
        Unsupported,
    };

    // Game thread, once per frame.
    void Update(bool enabled);
    Status CurrentStatus();
} // namespace CleanupWalk
