#include <algorithm>

#include "ext/json.hpp"
#include "Features/FlipPresentation.h"
#include "Features/InstantAltTab.h"
#include "Features/Proton.h"
#include "src/PerformanceState.h"
#include "src/Settings/Settings.h"

namespace {
    using Json = nlohmann::json;

    template<typename T>
    void ReadValue(const Json& object, const char* key, T& value) {
        try {
            if (object.contains(key)) value = object.at(key).get<T>();
        } catch (...) {
        }
    }

    void ClampFrameRateLimit(float& value) {
        if (value <= 0.0f) {
            value = 0.0f;
            return;
        }
        value = std::clamp(value, PerformanceProduct::MinFrameRateLimit, PerformanceProduct::MaxFrameRateLimit);
    }

    // Without a settings file Load never runs, and swap-chain creation hooks
    // must be in place before the game creates its swap chain.
    void Reset() {
        Proton::Configure(true);
        PerformanceProduct::state = {};
        InstantAltTab::Prepare();
        if (Proton::Active()) {
            PerformanceProduct::state.menuFrameRateLimit = 0.0f;
            if (const unsigned limit = Proton::Settings().frameLimit) {
                PerformanceProduct::state.targetFps = std::clamp(static_cast<int>(limit), 30, 500);
            }
        } else {
            FlipPresentation::Request(PerformanceProduct::state.boost.flipPresentation);
        }
    }

    void Load(const Json& root) {
        if (!root.contains("features") || !root.at("features").is_object()) {
            return;
        }
        const Json& features = root.at("features");
        const bool wasProtonActive = Proton::Active();
        ReadValue(features, "performanceProtonOptimizations", PerformanceProduct::state.protonOptimizations);
        ReadValue(features, "performanceAltTabAudio", PerformanceProduct::state.altTabAudio);
        ReadValue(features, "performanceProtonPinThreads", PerformanceProduct::state.protonPinThreads);
        Proton::Configure(PerformanceProduct::state.protonOptimizations);
        if (wasProtonActive && !Proton::Active()) {
            const PerformanceProduct::State defaults;
            PerformanceProduct::state.menuFrameRateLimit = defaults.menuFrameRateLimit;
            PerformanceProduct::state.targetFps = defaults.targetFps;
        }
        ReadValue(features, "performanceEnabled", PerformanceProduct::state.enabled);
        int position = static_cast<int>(PerformanceProduct::state.position);
        ReadValue(features, "performancePosition", position);
        PerformanceProduct::state.position = static_cast<PerformanceProduct::Position>(std::clamp(position, 0, 8));
        ReadValue(features, "performanceCustomX", PerformanceProduct::state.customSpot.x);
        ReadValue(features, "performanceCustomY", PerformanceProduct::state.customSpot.y);
        int layout = static_cast<int>(PerformanceProduct::state.layout);
        ReadValue(features, "performanceLayout", layout);
        PerformanceProduct::state.layout = static_cast<PerformanceProduct::Layout>(std::clamp(layout, 0, 1));
        ReadValue(features, "performanceOpacity", PerformanceProduct::state.opacity);
        ReadValue(features, "performanceTargetFps", PerformanceProduct::state.targetFps);
        ReadValue(features, "performanceUpdateIntervalMs", PerformanceProduct::state.updateIntervalMs);
        ReadValue(features, "performanceShowFps", PerformanceProduct::state.showFps);
        ReadValue(features, "performanceShowRollingTenSecondAverageFps", PerformanceProduct::state.showRollingTenSecondAverageFps);
        ReadValue(features, "performanceShowFrameTime", PerformanceProduct::state.showFrameTime);
        ReadValue(features, "performanceShowGpuTime", PerformanceProduct::state.showGpuTime);
        ReadValue(features, "performanceShowGameTime", PerformanceProduct::state.showGameTime);
        ReadValue(features, "performanceShowAverageFps", PerformanceProduct::state.showAverageFps);
        ReadValue(features, "performanceShowHighestFps", PerformanceProduct::state.showHighestFps);
        ReadValue(features, "performanceShowOnePercentLow", PerformanceProduct::state.showOnePercentLow);
        ReadValue(features, "performanceShowPointOnePercentLow", PerformanceProduct::state.showPointOnePercentLow);
        ReadValue(features, "performanceShowWorstFrame", PerformanceProduct::state.showWorstFrame);
        ReadValue(features, "performanceShowGraph", PerformanceProduct::state.showGraph);
        ReadValue(features, "performanceShowHitches", PerformanceProduct::state.showHitches);
        ReadValue(features, "performanceShowStability", PerformanceProduct::state.showStability);
        ReadValue(features, "performanceShowPing", PerformanceProduct::state.showPing);
        ReadValue(features, "performanceShowPingStats", PerformanceProduct::state.showPingStats);
        ReadValue(features, "performanceShowMatchTime", PerformanceProduct::state.showMatchTime);
        ReadValue(features, "performanceShowCpu", PerformanceProduct::state.showCpu);
        ReadValue(features, "performanceShowMemory", PerformanceProduct::state.showMemory);
        ReadValue(features, "performanceShowVram", PerformanceProduct::state.showVram);
        ReadValue(features, "performanceShowGpu", PerformanceProduct::state.showGpu);
        ReadValue(features, "performanceShowDisplay", PerformanceProduct::state.showDisplay);
        ReadValue(features, "performanceSetupDone", PerformanceProduct::state.setupDone);
        int historyMetric = static_cast<int>(PerformanceProduct::state.historyMetric);
        ReadValue(features, "performanceHistoryMetric", historyMetric);
        PerformanceProduct::state.historyMetric = static_cast<PerformanceProduct::HistoryMetric>(std::clamp(historyMetric, 0, 5));
        int historyRange = static_cast<int>(PerformanceProduct::state.historyRange);
        ReadValue(features, "performanceHistoryRange", historyRange);
        PerformanceProduct::state.historyRange = static_cast<PerformanceProduct::HistoryRange>(std::clamp(historyRange, 0, 2));
        auto& boost = PerformanceProduct::state.boost;
        ReadValue(features, "performanceDedicatedCore", boost.dedicatedCore);
        // Rates saved as 240, 120, and 60 a second, from before they followed
        // the monitor, keep their step.
        int hudRefresh = static_cast<int>(boost.hudRefresh);
        ReadValue(features, "performanceHudRefresh", hudRefresh);
        boost.hudRefresh = static_cast<PerformanceProduct::UpdateRate>(std::clamp(hudRefresh, 0, 3));
        ReadValue(features, "performanceHudAtScreenRate", boost.hudAtScreenRate);
        ReadValue(features, "performanceReuseUnchangedHud", boost.reuseUnchangedHud);
        ReadValue(features, "performanceReuseHudPicture", boost.reuseHudPicture);
        ReadValue(features, "performanceDedicatedCpu", boost.dedicatedCpu);
        boost.dedicatedCpu = (std::max)(boost.dedicatedCpu, -1);
        ReadValue(features, "performanceDedicatedRenderCore", boost.dedicatedRenderCore);
        ReadValue(features, "performanceDedicatedRenderCpu", boost.dedicatedRenderCpu);
        boost.dedicatedRenderCpu = (std::max)(boost.dedicatedRenderCpu, -1);
        ReadValue(features, "performanceCacheCores", boost.cacheCores);
        ReadValue(features, "performanceClearReservedCores", boost.clearReservedCores);
        ReadValue(features, "performanceAvoidInterruptCores", boost.avoidInterruptCores);
        int asyncTick = static_cast<int>(boost.asyncTick);
        ReadValue(features, "performanceAsyncTick", asyncTick);
        boost.asyncTick = static_cast<PerformanceProduct::EngineSwitch>(std::clamp(asyncTick, 0, 2));
        int threadLag = static_cast<int>(boost.threadLag);
        ReadValue(features, "performanceThreadLag", threadLag);
        boost.threadLag = static_cast<PerformanceProduct::EngineSwitch>(std::clamp(threadLag, 0, 2));
        int fastEvents = static_cast<int>(boost.fastEvents);
        ReadValue(features, "performanceFastEvents", fastEvents);
        boost.fastEvents = static_cast<PerformanceProduct::FastEvents>(std::clamp(fastEvents, 0, 2));
        ReadValue(features, "performanceFastEventsAwakeMicroseconds", boost.fastEventsAwakeMicroseconds);
        boost.fastEventsAwakeMicroseconds = std::clamp(boost.fastEventsAwakeMicroseconds, 40, 4000);
        int animationRate = static_cast<int>(boost.animationRate);
        ReadValue(features, "performanceAnimationRate", animationRate);
        boost.animationRate = static_cast<PerformanceProduct::UpdateRate>(std::clamp(animationRate, 0, 3));
        int lightingRate = static_cast<int>(boost.lightingRate);
        ReadValue(features, "performanceLightingRate", lightingRate);
        boost.lightingRate = static_cast<PerformanceProduct::UpdateRate>(std::clamp(lightingRate, 0, 3));
        int memoryCleanup = static_cast<int>(boost.memoryCleanup);
        ReadValue(features, "performanceMemoryCleanup", memoryCleanup);
        // Smart replaced clean-up after the match.
        if (memoryCleanup == static_cast<int>(PerformanceProduct::MemoryCleanup::AfterMatch)) memoryCleanup = static_cast<int>(PerformanceProduct::MemoryCleanup::Smart);
        boost.memoryCleanup = static_cast<PerformanceProduct::MemoryCleanup>(std::clamp(memoryCleanup, 0, 3));
        ReadValue(features, "performanceFasterCleanup", boost.fasterCleanup);
        ReadValue(features, "performanceFasterDecals", boost.fasterDecals);
        int gamePriority = static_cast<int>(boost.gamePriority);
        ReadValue(features, "performanceGamePriority", gamePriority);
        boost.gamePriority = static_cast<PerformanceProduct::GamePriority>(std::clamp(gamePriority, 0, 2));
        ReadValue(features, "performanceFullSpeedInBackground", boost.fullSpeedInBackground);
        ReadValue(features, "performanceGameScheduling", boost.gameScheduling);
        ReadValue(features, "performanceHoldProcessor", boost.holdProcessor);
        ReadValue(features, "performanceBackgroundUsageChecks", boost.backgroundUsageChecks);
        ReadValue(features, "performanceFewerPopupChecks", boost.fewerPopupChecks);
        ReadValue(features, "performanceFewerMouseMessages", boost.fewerMouseMessages);
        ReadValue(features, "performanceMouseReader", boost.mouseReader);
        ReadValue(features, "performanceFewerBackgroundUpdates", boost.fewerBackgroundUpdates);
        ReadValue(features, "performanceFewerHelperJobs", boost.fewerHelperJobs);
        ReadValue(features, "performanceScriptCallCache", boost.scriptCallCache);
        ReadValue(features, "performanceScriptVariables", boost.scriptVariables);
        ReadValue(features, "performanceFasterControllerPolling", boost.fasterControllerPolling);
        ReadValue(features, "performanceFewerServerLookups", boost.fewerServerLookups);
        ReadValue(features, "performanceFasterGpuSync", boost.fasterGpuSync);
        ReadValue(features, "performanceD3d11StateCache", boost.d3d11StateCache);
        ReadValue(features, "performanceSpinLocks", boost.spinLocks);
        ReadValue(features, "performanceRenderHandOff", boost.renderHandOff);
        ReadValue(features, "performanceOutOfSight", boost.outOfSight);
        ReadValue(features, "performanceOwnHiddenBody", boost.ownHiddenBody);
        ReadValue(features, "performanceReuseBounds", boost.reuseBounds);
        ReadValue(features, "performanceAmbientMapEffects", boost.ambientMapEffects);
        ReadValue(features, "performanceStripVisualClutter", boost.stripVisualClutter);
        ReadValue(features, "performanceSkipDepthPrePass", boost.skipDepthPrePass);
        ReadValue(features, "performanceFastAllocator", boost.fastAllocator);
        ReadValue(features, "performanceKeepTexturesLoaded", boost.keepTexturesLoaded);
        ReadValue(features, "performanceFlipPresentation", boost.flipPresentation);
        ReadValue(features, "performanceLowLatency", boost.lowLatency);

        int boostProfile = -1;
        ReadValue(features, "performanceBoostProfile", boostProfile);
        // Settings from before profiles keep their options under Custom, and
        // settings without any boost option keep the new install's profile.
        if (boostProfile < 0 && features.contains("performanceDedicatedCore")) boostProfile = static_cast<int>(boost == PerformanceProduct::BoostSettings{} ? PerformanceProduct::BoostProfile::Off : PerformanceProduct::BoostProfile::Custom);
        if (boostProfile >= 0) PerformanceProduct::state.boostProfile = PerformanceProduct::SavedBoostProfile(boostProfile, PerformanceProduct::BoostProfile::Recommended);
        // A profile always runs with its current definition.
        if (PerformanceProduct::state.boostProfile != PerformanceProduct::BoostProfile::Custom) {
            boost = PerformanceProduct::BoostPreset(PerformanceProduct::state.boostProfile);
        } else {
            Proton::Adapt(boost, PerformanceProduct::state.boostProfile);
        }
        InstantAltTab::Prepare();
        // Request(false) still replaces CreateSwapChain on Windows.
        if (!Proton::Active()) FlipPresentation::Request(boost.flipPresentation);
        ReadValue(features, "performanceMenuFrameRateLimit", PerformanceProduct::state.menuFrameRateLimit);
        ReadValue(features, "performanceMatchFrameRateLimit", PerformanceProduct::state.matchFrameRateLimit);
        ReadValue(features, "performanceBackgroundFrameRateLimit", PerformanceProduct::state.backgroundFrameRateLimit);
        ClampFrameRateLimit(PerformanceProduct::state.menuFrameRateLimit);
        ClampFrameRateLimit(PerformanceProduct::state.matchFrameRateLimit);
        ClampFrameRateLimit(PerformanceProduct::state.backgroundFrameRateLimit);

        PerformanceProduct::state.opacity = std::clamp(PerformanceProduct::state.opacity, 0.35f, 1.0f);
        PerformanceProduct::state.targetFps = std::clamp(PerformanceProduct::state.targetFps, 30, 500);
        PerformanceProduct::state.updateIntervalMs = std::clamp(PerformanceProduct::state.updateIntervalMs, 50, 2000);
        PerformanceProduct::state.position = static_cast<PerformanceProduct::Position>(std::clamp(static_cast<int>(PerformanceProduct::state.position), 0, 8));
        PerformanceProduct::state.customSpot.x = std::clamp(PerformanceProduct::state.customSpot.x, 0.0f, 1.0f);
        PerformanceProduct::state.customSpot.y = std::clamp(PerformanceProduct::state.customSpot.y, 0.0f, 1.0f);
        PerformanceProduct::state.layout = static_cast<PerformanceProduct::Layout>(std::clamp(static_cast<int>(PerformanceProduct::state.layout), 0, 1));
    }

    void Save(Json&, Json& features, Json&) {
        features.erase("performanceShowCompanionBenchmark");
        features.erase("performanceLogCompanionBenchmark");
        features.erase("performanceMatchStartGraceSeconds");
        features.erase("performanceCharacterRate");
        features.erase("performanceMovementRate");
        features.erase("performancePrepareShaders");
        features.erase("performanceSmallMeshCulling");
        features.erase("performanceInstantAltTab");
        features.erase("performancePositionSmoothing");
        features["performanceEnabled"] = PerformanceProduct::state.enabled;
        features["performancePosition"] = static_cast<int>(PerformanceProduct::state.position);
        features["performanceCustomX"] = PerformanceProduct::state.customSpot.x;
        features["performanceCustomY"] = PerformanceProduct::state.customSpot.y;
        features["performanceLayout"] = static_cast<int>(PerformanceProduct::state.layout);
        features["performanceOpacity"] = PerformanceProduct::state.opacity;
        features["performanceTargetFps"] = PerformanceProduct::state.targetFps;
        features["performanceUpdateIntervalMs"] = PerformanceProduct::state.updateIntervalMs;
        features["performanceShowFps"] = PerformanceProduct::state.showFps;
        features["performanceShowRollingTenSecondAverageFps"] = PerformanceProduct::state.showRollingTenSecondAverageFps;
        features["performanceShowFrameTime"] = PerformanceProduct::state.showFrameTime;
        features["performanceShowGpuTime"] = PerformanceProduct::state.showGpuTime;
        features["performanceShowGameTime"] = PerformanceProduct::state.showGameTime;
        features["performanceShowAverageFps"] = PerformanceProduct::state.showAverageFps;
        features["performanceShowHighestFps"] = PerformanceProduct::state.showHighestFps;
        features["performanceShowOnePercentLow"] = PerformanceProduct::state.showOnePercentLow;
        features["performanceShowPointOnePercentLow"] = PerformanceProduct::state.showPointOnePercentLow;
        features["performanceShowWorstFrame"] = PerformanceProduct::state.showWorstFrame;
        features["performanceShowGraph"] = PerformanceProduct::state.showGraph;
        features["performanceShowHitches"] = PerformanceProduct::state.showHitches;
        features["performanceShowStability"] = PerformanceProduct::state.showStability;
        features["performanceShowPing"] = PerformanceProduct::state.showPing;
        features["performanceShowPingStats"] = PerformanceProduct::state.showPingStats;
        features["performanceShowMatchTime"] = PerformanceProduct::state.showMatchTime;
        features["performanceShowCpu"] = PerformanceProduct::state.showCpu;
        features["performanceShowMemory"] = PerformanceProduct::state.showMemory;
        features["performanceShowVram"] = PerformanceProduct::state.showVram;
        features["performanceShowGpu"] = PerformanceProduct::state.showGpu;
        features["performanceShowDisplay"] = PerformanceProduct::state.showDisplay;
        features["performanceSetupDone"] = PerformanceProduct::state.setupDone;
        features["performanceHistoryMetric"] = static_cast<int>(PerformanceProduct::state.historyMetric);
        features["performanceHistoryRange"] = static_cast<int>(PerformanceProduct::state.historyRange);
        features["performanceProtonOptimizations"] = PerformanceProduct::state.protonOptimizations;
        features["performanceAltTabAudio"] = PerformanceProduct::state.altTabAudio;
        features["performanceProtonPinThreads"] = PerformanceProduct::state.protonPinThreads;
        features["performanceBoostProfile"] = static_cast<int>(PerformanceProduct::state.boostProfile);
        const auto& boost = PerformanceProduct::state.boost;
        features["performanceDedicatedCore"] = boost.dedicatedCore;
        features["performanceHudRefresh"] = static_cast<int>(boost.hudRefresh);
        features["performanceHudAtScreenRate"] = boost.hudAtScreenRate;
        features["performanceReuseUnchangedHud"] = boost.reuseUnchangedHud;
        features["performanceReuseHudPicture"] = boost.reuseHudPicture;
        features["performanceDedicatedCpu"] = boost.dedicatedCpu;
        features["performanceDedicatedRenderCore"] = boost.dedicatedRenderCore;
        features["performanceDedicatedRenderCpu"] = boost.dedicatedRenderCpu;
        features["performanceCacheCores"] = boost.cacheCores;
        features["performanceClearReservedCores"] = boost.clearReservedCores;
        features["performanceAvoidInterruptCores"] = boost.avoidInterruptCores;
        features["performanceAsyncTick"] = static_cast<int>(boost.asyncTick);
        features["performanceThreadLag"] = static_cast<int>(boost.threadLag);
        features["performanceFastEvents"] = static_cast<int>(boost.fastEvents);
        features["performanceFastEventsAwakeMicroseconds"] = boost.fastEventsAwakeMicroseconds;
        features["performanceAnimationRate"] = static_cast<int>(boost.animationRate);
        features["performanceLightingRate"] = static_cast<int>(boost.lightingRate);
        features["performanceMemoryCleanup"] = static_cast<int>(boost.memoryCleanup);
        features["performanceFasterCleanup"] = boost.fasterCleanup;
        features["performanceFasterDecals"] = boost.fasterDecals;
        features["performanceGamePriority"] = static_cast<int>(boost.gamePriority);
        features["performanceFullSpeedInBackground"] = boost.fullSpeedInBackground;
        features["performanceGameScheduling"] = boost.gameScheduling;
        features["performanceHoldProcessor"] = boost.holdProcessor;
        features["performanceBackgroundUsageChecks"] = boost.backgroundUsageChecks;
        features["performanceFewerPopupChecks"] = boost.fewerPopupChecks;
        features["performanceFewerMouseMessages"] = boost.fewerMouseMessages;
        features["performanceMouseReader"] = boost.mouseReader;
        features["performanceFewerBackgroundUpdates"] = boost.fewerBackgroundUpdates;
        features["performanceFewerHelperJobs"] = boost.fewerHelperJobs;
        features["performanceScriptCallCache"] = boost.scriptCallCache;
        features["performanceScriptVariables"] = boost.scriptVariables;
        features["performanceFasterControllerPolling"] = boost.fasterControllerPolling;
        features["performanceFewerServerLookups"] = boost.fewerServerLookups;
        features["performanceFasterGpuSync"] = boost.fasterGpuSync;
        features["performanceD3d11StateCache"] = boost.d3d11StateCache;
        features["performanceSpinLocks"] = boost.spinLocks;
        features["performanceRenderHandOff"] = boost.renderHandOff;
        features["performanceOutOfSight"] = boost.outOfSight;
        features["performanceOwnHiddenBody"] = boost.ownHiddenBody;
        features["performanceReuseBounds"] = boost.reuseBounds;
        features["performanceAmbientMapEffects"] = boost.ambientMapEffects;
        features["performanceStripVisualClutter"] = boost.stripVisualClutter;
        features["performanceSkipDepthPrePass"] = boost.skipDepthPrePass;
        features["performanceFastAllocator"] = boost.fastAllocator;
        features["performanceKeepTexturesLoaded"] = boost.keepTexturesLoaded;
        features["performanceFlipPresentation"] = boost.flipPresentation;
        features["performanceLowLatency"] = boost.lowLatency;
        features["performanceMenuFrameRateLimit"] = PerformanceProduct::state.menuFrameRateLimit;
        features["performanceMatchFrameRateLimit"] = PerformanceProduct::state.matchFrameRateLimit;
        features["performanceBackgroundFrameRateLimit"] = PerformanceProduct::state.backgroundFrameRateLimit;
    }
} // namespace

namespace PerformanceProduct {
    void RegisterSettings() {
        Settings::RegisterProduct({Reset, Load, Save});
    }
} // namespace PerformanceProduct
