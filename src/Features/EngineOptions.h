#pragma once

#include "src/PerformanceState.h"

// Engine threading switches that no boost profile uses: parallel actor tick
// and fast events did not raise FPS in testing.
namespace EngineOptions {
    // Game thread, once per frame. Finds the engine switches the first time
    // they are needed and applies the settings. `awakeMicroseconds` is how
    // long a spinning thread keeps checking for work before it sleeps.
    void Update(PerformanceProduct::EngineSwitch asyncTick, PerformanceProduct::FastEvents fastEvents, int awakeMicroseconds);

    // UI thread. Asks the next Update to find the switches so the menu can
    // show whether they exist.
    void RequestLookup();
    bool LookupDone();
    bool HasAsyncTick();
    // Whether parallel actor tick is on when the setting is GameDefault.
    bool AsyncTickByDefault();
    bool HasFastEvents();
} // namespace EngineOptions
