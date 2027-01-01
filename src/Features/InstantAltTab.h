#pragma once

struct ProductPresentFrame;

// Keeps the game's Fullscreen out of exclusive mode: the swap chain stays
// windowed and the game window becomes a borderless window covering its
// monitor. On Windows, flip presentation still hands that window the screen
// directly while alt-tab no longer minimizes the game or switches the display
// mode. Under Proton/DXVK, avoiding DXGI exclusive fullscreen prevents
// winewayland.drv focus-loss / minimize transitions from leaving the screen
// black after alt-tab.
//
// On Windows only a flip swap chain whose size matches the monitor stays
// windowed; under Proton any monitor-sized swap chain stays windowed. Other
// sizes need a display mode change and still go exclusive. Direct3D 9 has no
// DXGI swap chain and keeps the game's own fullscreen.
namespace InstantAltTab {
    // Hooks IDXGIFactory::CreateSwapChain before the game creates its swap
    // chain so launching with Fullscreen already enabled stays out of
    // exclusive mode too. Safe to call more than once.
    void Prepare();
    // Render thread, once per Present. Hooks the swap chain's fullscreen calls
    // on the first Direct3D 11 frame.
    void OnPresent(const ProductPresentFrame& frame);
    // Game thread, once per frame: fits the window to its monitor after the
    // game asked for fullscreen.
    void Update();
} // namespace InstantAltTab
