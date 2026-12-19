#pragma once

// Lets the engine hand its helper threads a few bigger jobs instead of one job
// per character or effect.
namespace HelperJobs {
    enum class Status {
        Off,
        Active,
        Unsupported,
    };

    // Game thread, once per frame.
    void Update(bool enabled);
    Status CurrentStatus();
} // namespace HelperJobs
