#include "PerformanceProductExtension.h"

#include <algorithm>
#include <cmath>

#include "Features/AltTabAudio.h"
#include "Features/AnimationLimiter.h"
#include "Features/BackgroundUpdates.h"
#include "Features/CleanupWalk.h"
#include "Features/ControllerPolling.h"
#include "Features/D3D11StateCache.h"
#include "Features/DecalWalk.h"
#include "Features/DedicatedCore.h"
#include "Features/DisplayRate.h"
#include "Features/EffectsLimiter.h"
#include "Features/EngineOptions.h"
#include "Features/FrameLimiter.h"
#include "Features/GameAllocator.h"
#include "Features/GarbageCollection.h"
#include "Features/GpuSync.h"
#include "Features/GpuTimer.h"
#include "Features/HelperJobs.h"
#include "Features/HudCache.h"
#include "Features/HudCapture.h"
#include "Features/HudRefreshLimiter.h"
#include "Features/InstantAltTab.h"
#include "Features/LightingLimiter.h"
#include "Features/LocalActors.h"
#include "Features/MatchHistory.h"
#include "Features/MouseMessages.h"
#include "Features/MouseReader.h"
#include "Features/MoveReplication.h"
#include "Features/PendingCleanup.h"
#include "Features/PerformanceMonitor.h"
#include "Features/PerformanceOverlay.h"
#include "Features/ProcessorHold.h"
#include "Features/Proton.h"
#include "Features/ProtonAffinity.h"
#include "Features/SceneOptimizer.h"
#include "Features/ScriptCallCache.h"
#include "Features/ScriptVariables.h"
#include "Features/ServerLookups.h"
#include "Features/Sight.h"
#include "Features/SlowFrameWatch.h"
#include "Features/SpinLocks.h"
#include "Features/SystemCheck.h"
#include "Features/TypingPopups.h"
#include "Features/UsageChecks.h"
#include "Features/WindowsScheduling.h"
#include "src/Game/GameContext.h"
#include "src/Runtime/BuildConfig.h"
#include "src/Runtime/ProductExtension.h"
#include "src/Runtime/ProductRuntimeContext.h"
#include "src/Settings/Settings.h"
#include "src/PerformanceState.h"
#include "src/PerformanceUi.h"

namespace {
    using PerformanceProduct::UpdatesPerSecond;

    // While another window is in front, the lower of the background limit and
    // the one that applies anyway.
    unsigned FrameRateLimit(const PerformanceProduct::State& state, const bool inGame, const bool foreground) {
        const float own = inGame ? state.matchFrameRateLimit : state.menuFrameRateLimit;
        const float background = foreground ? 0.0f : state.backgroundFrameRateLimit;
        const float limit = own > 0.0f && background > 0.0f ? (std::min)(own, background) : (std::max)(own, background);
        return static_cast<unsigned>(std::lround(limit));
    }

    void OnFrameUpdate(const ProductFrameUpdate* frame) {
        if (!frame) return;
        ProductRuntimeContext::Update update;
        if (!ProductRuntimeContext::BeginUpdate(*frame, &update)) {
            return;
        }
        const bool panelMoved = ConsumePerformancePanelMoveEnded();
        if (ProductRuntimeContext::ConsumeMenuClosed() || panelMoved) SaveSettings();
        PerformanceMonitor::CaptureGameTelemetry(update.foreground);
        MatchHistory::SavePending();
        const auto& state = PerformanceProduct::state;
        const auto& boost = state.boost;
        const bool proton = Proton::Active();
        if (proton) {
            DedicatedCore::NoteGameThread();
            ProtonAffinity::Update(state.protonPinThreads && state.boostProfile != PerformanceProduct::BoostProfile::Off && update.matchStarted && update.foreground);
        } else {
            DedicatedCore::Update({
                .enabled = boost.dedicatedCore,
                .gameCpu = boost.dedicatedCpu,
                .renderCore = boost.dedicatedRenderCore,
                .renderCpu = boost.dedicatedRenderCpu,
                .cacheCores = boost.cacheCores,
                .avoidInterrupts = boost.avoidInterruptCores,
                .clearOtherPrograms = boost.clearReservedCores,
            });
        }
        DisplayRate::Refresh(proton);
        const unsigned monitorHertz = DisplayRate::Hertz();
        HudRefreshLimiter::Update(UpdatesPerSecond(boost.hudRefresh, monitorHertz), update.matchStarted);
        HudCapture::Update(boost.reuseUnchangedHud, boost.hudAtScreenRate && update.matchStarted ? static_cast<float>(monitorHertz) : 0.f);
        HudCache::Update(boost.reuseUnchangedHud && boost.reuseHudPicture, update.matchStarted);
        LocalActors::Refresh();
        Sight::Refresh();
        AnimationLimiter::Update(UpdatesPerSecond(boost.animationRate, monitorHertz), boost.outOfSight, boost.ownHiddenBody ? PerformanceProduct::HiddenBodyUpdatesPerSecond(monitorHertz) : 0.f, boost.reuseBounds, update.matchStarted);
        MoveReplication::Update();
        LightingLimiter::Update(UpdatesPerSecond(boost.lightingRate, monitorHertz), boost.outOfSight, update.matchStarted);
        EffectsLimiter::Update(boost.outOfSight, boost.ambientMapEffects, update.matchStarted);
        SceneOptimizer::Update({
            .stripVisualClutter = boost.stripVisualClutter,
            .skipDepthPrePass = boost.skipDepthPrePass,
            .disableLogitechLed = boost.fewerBackgroundUpdates,
            .keepTexturesLoaded = boost.keepTexturesLoaded,
            .threadLag = boost.threadLag,
        });
        PendingCleanup::Update();
        GarbageCollection::Update(boost.memoryCleanup, update.matchStarted, update.foreground);
        CleanupWalk::Update(boost.fasterCleanup);
        DecalWalk::Update(boost.fasterDecals);
        GameAllocator::Update(boost.fastAllocator);
        EngineOptions::Update(boost.asyncTick, boost.fastEvents, boost.fastEventsAwakeMicroseconds, boost.renderHandOff);
        WindowsScheduling::Update(boost.gamePriority, !proton && boost.fullSpeedInBackground, !proton && boost.gameScheduling);
        ProcessorHold::Update(boost.holdProcessor);
        InstantAltTab::Update();
        AltTabAudio::Update(frame->sequence, update.foreground, update.matchStarted, state.altTabAudio);
        UsageChecks::Update(boost.backgroundUsageChecks);
        TypingPopups::Update(boost.fewerPopupChecks);
        const bool mouseAims = (boost.fewerMouseMessages || boost.mouseReader) && update.foreground && !update.menuOpen && GameContext::MouseAims();
        MouseMessages::Update(boost.fewerMouseMessages, frame->hostWindow, mouseAims);
        MouseReader::Update(boost.mouseReader, frame->hostWindow, mouseAims);
        BackgroundUpdates::Update(boost.fewerBackgroundUpdates, update.matchStarted);
        HelperJobs::Update(boost.fewerHelperJobs);
        ScriptCallCache::Update(boost.scriptCallCache);
        ScriptVariables::Update(boost.scriptVariables);
        ControllerPolling::Update(boost.fasterControllerPolling);
        ServerLookups::Update(boost.fewerServerLookups, update.matchStarted);
        GpuSync::Update(boost.fasterGpuSync, boost.lowLatency);
        SpinLocks::Update(boost.spinLocks);
        FrameLimiter::Update(FrameRateLimit(state, update.inGame, update.foreground), boost.lowLatency, state.enabled && state.showGameTime && update.inGame, update.foreground);
        // Frames held back by the background limit are long on purpose.
        const bool fullSpeed = update.foreground || state.backgroundFrameRateLimit <= 0.0f;
        if (!proton) SlowFrameWatch::Update(fullSpeed && PerformanceMonitor::CountsMatchFrames());
    }

    void OnPresent(const ProductPresentFrame* frame) {
        if (!frame) return;
        const bool proton = Proton::Active();
        if (proton) {
            DedicatedCore::NoteRenderThread();
            ProtonAffinity::OnPresent();
        } else {
            DedicatedCore::OnPresent();
            WindowsScheduling::OnPresent();
        }
        const auto& state = PerformanceProduct::state;
        D3D11StateCache::OnPresent(*frame, state.boost.d3d11StateCache);
        InstantAltTab::OnPresent(*frame);
        HudCache::OnPresent(*frame);
        const bool measureGpu = state.boost.lowLatency || (state.enabled && state.showGpuTime && GameContext::isInGame.load(std::memory_order_acquire));
        GpuTimer::OnPresent(*frame, measureGpu);
        FrameLimiter::OnPresent();
        PerformanceMonitor::OnPresent(*frame);
        if (!proton) SystemCheck::OnPresent(*frame);
    }

    void OnResize() {
        DisplayRate::Invalidate();
        D3D11StateCache::OnResize();
        HudCache::OnResize();
        GpuTimer::OnResize();
        PerformanceMonitor::OnResize();
    }

    bool ShouldRenderOverlay() {
        return ShouldRenderPerformanceOverlay();
    }

    bool ShouldCaptureInput() {
        return IsPerformancePanelMoving();
    }

    // Escape ends the move, so the game does not open its own menu behind it.
    bool HandleWndProc(const UINT message, const WPARAM wParam, LPARAM) {
        return wParam == VK_ESCAPE && (message == WM_KEYDOWN || message == WM_CHAR) && IsPerformancePanelMoving();
    }

    const ProductExtensionApi kApi{
        .structSize = sizeof(ProductExtensionApi),
        .apiVersion = ProductExtension::ApiVersion,
        .productFlag = BuildConfig::ProductFlag,
        .tabId = BuildConfig::ProductTab,
        .tabLabel = "Performance",
        .drawRailGlyph = PerformanceUi::DrawGlyph,
        .isReady = ProductRuntimeContext::IsReady,
        .onFrameUpdate = OnFrameUpdate,
        .onPresent = OnPresent,
        .onResize = OnResize,
        .handleWndProc = HandleWndProc,
        .shouldRenderOverlay = ShouldRenderOverlay,
        .shouldCaptureInput = ShouldCaptureInput,
        .renderOverlay = PerformanceUi::RenderOverlay,
        .renderTab = PerformanceUi::RenderTab,
    };
} // namespace

namespace PerformanceProduct {
    void RegisterExtension() {
        RegisterSettings();
        ProductExtension::RegisterBuiltIn(&kApi);
    }
} // namespace PerformanceProduct
