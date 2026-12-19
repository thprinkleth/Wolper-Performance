#pragma once

// Remembers which script function a name leads to on a class or state, so the
// game's script calls and events skip its search through every parent class.
namespace ScriptCallCache {
    enum class Status {
        Off,
        Active,
        Unsupported,
    };

    struct Usage {
        float lookupsPerFrame;
        // Share of the lookups answered from the cache, from zero to one.
        float hitShare;
    };

    // Game thread, once per frame.
    void Update(bool enabled);
    Status CurrentStatus();
    // Over the last second.
    Usage CurrentUsage();
} // namespace ScriptCallCache
