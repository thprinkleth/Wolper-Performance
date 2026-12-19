#pragma once

// Creates the game's swap chain with the flip presentation model
// (DXGI_SWAP_EFFECT_FLIP_DISCARD) and tearing allowed, instead of the blit
// model the game's -nodx11flip launch option selects, so InstantAltTab can
// keep fullscreen in a window without a frame of desktop composition.
namespace FlipPresentation {
    // Hooks swap chain creation on the first call, and sets whether a swap
    // chain created from now on gets a frame queue of one. The game creates
    // its swap chain once, at startup, so this is called as soon as the
    // settings are known.
    void Request(bool singleFrameQueue);
} // namespace FlipPresentation
