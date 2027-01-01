set(WOLPER_PERFORMANCE_SOURCES
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/AltTabAudio.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/AnimationLimiter.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/BackgroundUpdates.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/CleanupWalk.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/ControllerPolling.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/CoreClearing.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/CorePicker.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/CpuMonitor.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/D3D11StateCache.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/DecalWalk.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/DedicatedCore.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/DisplayRate.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/EffectsLimiter.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/EngineOptions.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/FastClock.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/FlipPresentation.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/FrameLimiter.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/GameAllocator.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/GarbageCollection.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/GpuSync.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/GpuTimer.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/HelperJobs.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/HudCache.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/HudCapture.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/HudRefreshLimiter.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/InstantAltTab.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/LightingLimiter.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/LocalActors.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/MatchHistory.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/MouseMessages.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/MouseReader.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/MoveReplication.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/PendingCleanup.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/PerformanceMonitor.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/PerformanceOverlay.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/ProcessorHold.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/Proton.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/ProtonAffinity.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/SceneOptimizer.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/ScriptCallCache.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/ScriptVariables.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/ServerLookups.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/Sight.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/SlowFrameWatch.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/SpinLocks.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/SystemCheck.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/TypingPopups.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/UsageChecks.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/Features/WindowsScheduling.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/PerformanceHistoryUi.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/PerformanceState.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/PerformanceProductExtension.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/PerformanceSettings.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/PerformanceUi.cpp")
set(WOLPER_PERFORMANCE_COMPOSITION_SOURCE
    "${WOLPER_RUNTIME_ROOT}/products/performance/src/PerformanceProductComposition.cpp")

wolper_add_product(
    TARGET WolperPerformance OUTPUT WolperPerformance
    SETTINGS_FILE "performance.json" MENU_ID "WolperPerformanceMenu"
    VERSION 5.4.1-postrelease
    PRODUCT_BIT 3 TAB 5
    PACKAGE WOLPER-PERFORMANCE.tempest ALL_IN_ONE PUBLIC
    COMPOSITION_SOURCE "${WOLPER_PERFORMANCE_COMPOSITION_SOURCE}"
    EXTRA_SOURCES ${WOLPER_PERFORMANCE_SOURCES}
    EXTRA_INCLUDE_DIRECTORIES
        "${WOLPER_RUNTIME_ROOT}/products/performance"
    EXTRA_LIBRARIES WolperMimalloc d3dcompiler powrprof)
