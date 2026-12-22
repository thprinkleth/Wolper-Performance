#pragma once

#include "src/PerformanceState.h"

// Engine threading switches. Parallel actor tick and fast events are in no
// boost profile: they did not raise FPS in testing.
namespace EngineOptions {
    // Game thread, once per frame. Finds the engine switches the first time
    // they are needed and applies the settings. `awakeMicroseconds` is how
    // long a spinning thread keeps checking for work before it sleeps.
    // `renderHandOff` stops the game thread signalling the render thread for
    // every command while that thread is awake.
    void Update(PerformanceProduct::EngineSwitch asyncTick, PerformanceProduct::FastEvents fastEvents, int awakeMicroseconds, bool renderHandOff);

    // UI thread. Asks the next Update to find the switches so the menu can
    // show whether they exist.
    void RequestLookup();
    bool LookupDone();
    bool HasAsyncTick();
    // Whether parallel actor tick is on when the setting is GameDefault.
    bool AsyncTickByDefault();
    bool HasFastEvents();
    bool HasRenderHandOff();
    bool RenderHandOffActive();
    // Any thread. The function that stands in for the game's wait on its
    // other threads while fast events are on.
    const void* EventWaitFunction();
} // namespace EngineOptions
