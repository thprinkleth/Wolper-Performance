#pragma once

#include "src/PerformanceState.h"

// Tunes live engine rendering and [SystemSettings] globals that Paladins reads
// every frame on the render and game threads:
// 1. Stripping camera effects and extra lighting still left on at Low
//    settings (DepthOfField, blurs, bloom, ragdolls, foliage sway, shadows,
//    dynamic lights). Nothing that can hide a player is touched.
// 2. Skipping the Early-Z depth-only pre-pass (GEarlyZPassMode = 0) so opaque
//    meshes are submitted once in the base pass instead of twice.
// 3. Keeping textures loaded: no texture memory budget, and textures drawn
//    in the last five minutes stay at full detail (OnlyStreamInTextures).
// 4. OneFrameThreadLag: the game thread starts the next frame while the render
//    thread still draws the last one.
// The game's own values are put back when a part is turned off and while the
// game saves its settings, so none of these reach the player's settings file.
namespace SceneOptimizer {
    enum class Status {
        Off,
        Active,
        Unsupported,
    };

    enum class TextureStatus {
        Off,
        Active,
        // The graphics card has less than 4 GB of its own memory.
        TooLittleMemory,
        Unsupported,
    };

    struct Options {
        bool stripVisualClutter = false;
        bool skipDepthPrePass = false;
        bool disableLogitechLed = false;
        bool keepTexturesLoaded = false;
        PerformanceProduct::EngineSwitch threadLag = PerformanceProduct::EngineSwitch::GameDefault;
    };

    // Game thread, once per frame.
    void Update(const Options& options);

    // UI thread. Asks the next Update to find the game's settings so the menu
    // can show the thread lag switch.
    void RequestLookup();
    bool HasThreadLag();
    // Whether OneFrameThreadLag is on when the setting is GameDefault.
    bool ThreadLagByDefault();

    Status ClutterStatus();
    Status DepthPrePassStatus();
    TextureStatus TextureMemoryStatus();
} // namespace SceneOptimizer
