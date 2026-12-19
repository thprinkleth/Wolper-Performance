#pragma once

#include "src/Runtime/ProductExtension.h"

// Keeps the game's Fullscreen out of exclusive mode: the swap chain stays
// windowed and the game window becomes a borderless window covering its
// monitor. With flip presentation Windows still hands that window the screen
// directly, so frames reach it as in exclusive fullscreen, while alt-tab no
// longer minimizes the game or switches the display mode.
//
// Only a flip swap chain whose size matches the monitor stays windowed; other
// sizes need a display mode change and still go exclusive. Direct3D 9 has no
// DXGI swap chain and keeps the game's own fullscreen.
namespace InstantAltTab {
    // Render thread, once per Present. Hooks the swap chain's fullscreen calls
    // on the first Direct3D 11 frame.
    void OnPresent(const ProductPresentFrame& frame);
    // Game thread, once per frame: fits the window to its monitor after the
    // game asked for fullscreen.
    void Update();
} // namespace InstantAltTab
