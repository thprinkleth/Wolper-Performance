#pragma once

#include <cstdint>

#include "src/Runtime/ProductExtension.h"

// Keeps the last drawing of the game's interface in a texture and puts that
// on screen instead of drawing the interface again while no new snapshot of
// it was taken. With Skip unchanged frames the game takes one only when
// something on it changed. Direct3D 11 only.
namespace HudCache {
    enum class Status {
        Off,
        Waiting,
        Active,
        Unsupported,
    };

    // Game thread, once per frame.
    void Update(bool enabled, bool inMatch);
    // Presenting thread, once per Present.
    void OnPresent(const ProductPresentFrame& frame);
    // Presenting thread, before SwapChain::ResizeBuffers.
    void OnResize();
    Status CurrentStatus();
    // Share of interface passes since the cache started that reused the
    // picture, in percent.
    int ReusedPercent();
} // namespace HudCache
