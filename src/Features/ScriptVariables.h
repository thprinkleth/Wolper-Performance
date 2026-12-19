#pragma once

// The script interpreter's variable reads copy plain values themselves
// instead of through the engine's virtual property copy.
namespace ScriptVariables {
    enum class Status {
        Off,
        Active,
        Unsupported,
    };

    // Game thread, once per frame.
    void Update(bool enabled);
    Status CurrentStatus();
} // namespace ScriptVariables
