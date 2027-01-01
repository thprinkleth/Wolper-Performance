#include "PerformanceUi.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <iterator>
#include <optional>
#include <span>
#include <vector>

#include "ext/imgui/imgui.h"
#include "Features/AnimationLimiter.h"
#include "Features/BackgroundUpdates.h"
#include "Features/ControllerPolling.h"
#include "Features/CoreClearing.h"
#include "Features/CleanupWalk.h"
#include "Features/CorePicker.h"
#include "Features/CpuMonitor.h"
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
#include "Features/HelperJobs.h"
#include "Features/HudCache.h"
#include "Features/HudCapture.h"
#include "Features/HudRefreshLimiter.h"
#include "Features/LightingLimiter.h"
#include "Features/MatchHistory.h"
#include "Features/MouseMessages.h"
#include "Features/MouseReader.h"
#include "Features/PerformanceMonitor.h"
#include "Features/PerformanceOverlay.h"
#include "Features/ProcessorHold.h"
#include "Features/Proton.h"
#include "Features/ProtonAffinity.h"
#include "Features/SceneOptimizer.h"
#include "Features/ScriptCallCache.h"
#include "Features/ScriptVariables.h"
#include "Features/ServerLookups.h"
#include "Features/SpinLocks.h"
#include "Features/SystemCheck.h"
#include "Features/TypingPopups.h"
#include "Features/UsageChecks.h"
#include "Features/WindowsScheduling.h"
#include "src/Overlay/OverlayMenuTheme.h"
#include "src/Overlay/SavedData.h"
#include "src/Overlay/SetupSheet.h"
#include "src/Overlay/UiColor.h"
#include "src/Overlay/UiWidgets.h"
#include "src/PerformanceHistoryUi.h"
#include "src/PerformanceState.h"
#include "src/Runtime/ProductUiSupport.h"

namespace {
    using UiWidgets::SliderRow;
    using UiWidgets::SwitchRow;
    namespace Palette = OverlayMenuTheme::Palette;

    void PerformanceLayoutSelector() {
        constexpr const char* layouts[] = {"One line", "Expanded"};
        int layout = PerformanceProduct::state.layout == PerformanceProduct::Layout::Compact ? 0 : 1;
        if (UiWidgets::SegmentedRow("performanceLayout", "Layout", layouts, IM_ARRAYSIZE(layouts), &layout, "Expanded adds details and a graph.")) {
            PerformanceProduct::state.layout = layout == 0 ? PerformanceProduct::Layout::Compact : PerformanceProduct::Layout::Expanded;
        }
    }

    // Rows that only the expanded panel shows grey out on the one-line panel.
    void ExpandedOnlySwitchRow(const char* label, bool* value, const char* help) {
        const bool compact = PerformanceProduct::state.layout == PerformanceProduct::Layout::Compact;
        if (compact) ImGui::BeginDisabled();
        SwitchRow(label, value, help);
        if (compact) ImGui::EndDisabled();
    }

    struct PositionSpot {
        PerformanceProduct::Position position;
        float x;
        float y;
        const char* name;
    };

    constexpr PositionSpot kPositionSpots[] = {
        {PerformanceProduct::Position::TopLeft, 0.0f, 0.0f, "Top left"},         {PerformanceProduct::Position::TopMiddle, 0.5f, 0.0f, "Top middle"},   {PerformanceProduct::Position::TopRight, 1.0f, 0.0f, "Top right"},         {PerformanceProduct::Position::LeftMiddle, 0.0f, 0.5f, "Left middle"},
        {PerformanceProduct::Position::RightMiddle, 1.0f, 0.5f, "Right middle"}, {PerformanceProduct::Position::BottomLeft, 0.0f, 1.0f, "Bottom left"}, {PerformanceProduct::Position::BottomMiddle, 0.5f, 1.0f, "Bottom middle"}, {PerformanceProduct::Position::BottomRight, 1.0f, 1.0f, "Bottom right"},
    };

    const char* PositionName() {
        for (const PositionSpot& spot : kPositionSpots) {
            if (spot.position == PerformanceProduct::state.position) return spot.name;
        }
        return "Custom";
    }

    // A small screen with the panel's eight preset spots: click one to move
    // the panel there. The panel's current place is filled with the accent,
    // including a spot it was dragged to. Returns true when the panel should
    // be dragged, which needs the menu closed.
    bool PositionPicker() {
        auto& state = PerformanceProduct::state;
        UiWidgets::BeginBlock();
        UiWidgets::SubHeader("Position");
        const float fontSize = ImGui::GetFontSize();
        const ImVec2 screenSize(std::round(fontSize * 13.0f), std::round(fontSize * 13.0f * 9.0f / 16.0f));
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        ImDrawList* draw = ImGui::GetWindowDrawList();
        const ImVec2 screenMaximum(origin.x + screenSize.x, origin.y + screenSize.y);
        draw->AddRectFilled(origin, screenMaximum, ImGui::GetColorU32(Palette::Fill), OverlayMenuTheme::Metrics::ControlRounding + 1.0f);

        constexpr float inset = 7.0f;
        const ImVec2 panel(std::round(screenSize.x * 0.2f), std::round(screenSize.y * 0.16f));
        const auto panelAt = [&](const float x, const float y) { return ImVec2(origin.x + inset + (screenSize.x - inset * 2.0f - panel.x) * x, origin.y + inset + (screenSize.y - inset * 2.0f - panel.y) * y); };
        for (const PositionSpot& spot : kPositionSpots) {
            ImGui::PushID(spot.name);
            const ImVec2 minimum = panelAt(spot.x, spot.y);
            ImGui::SetCursorScreenPos(minimum);
            if (ImGui::InvisibleButton("##spot", panel)) state.position = spot.position;
            const bool hovered = ImGui::IsItemHovered();
            if (hovered) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                UiWidgets::Tooltip(spot.name);
            }
            const bool selected = state.position == spot.position;
            const ImU32 fill = selected ? ImGui::GetColorU32(ImGuiCol_SliderGrab) : ImGui::GetColorU32(hovered ? Palette::BorderStrong : Palette::Raised, hovered ? 1.0f : 0.55f);
            draw->AddRectFilled(minimum, ImVec2(minimum.x + panel.x, minimum.y + panel.y), fill, 3.0f);
            ImGui::PopID();
        }
        if (state.position == PerformanceProduct::Position::Custom) {
            const ImVec2 minimum = panelAt(state.customSpot.x, state.customSpot.y);
            draw->AddRectFilled(minimum, ImVec2(minimum.x + panel.x, minimum.y + panel.y), ImGui::GetColorU32(ImGuiCol_SliderGrab), 3.0f);
        }

        // Beside the screen: where the panel is now, and the way to put it
        // anywhere else.
        const float textX = screenMaximum.x + std::round(fontSize * 1.2f);
        ImGui::SetCursorScreenPos(ImVec2(textX, origin.y + 2.0f));
        ImGui::PushFont(OverlayMenuTheme::StrongFont(), 0.0f);
        ImGui::TextUnformatted(PositionName());
        ImGui::PopFont();
        ImGui::SetCursorScreenPos(ImVec2(textX, ImGui::GetCursorScreenPos().y + 2.0f));
        const bool move = UiWidgets::Button("Drag on screen");
        ImGui::SetCursorScreenPos(ImVec2(origin.x, (std::max)(screenMaximum.y, ImGui::GetCursorScreenPos().y)));
        ImGui::Dummy(ImVec2(screenSize.x, 0.0f));
        UiWidgets::EndBlock();
        if (move) BeginPerformancePanelMove();
        return move;
    }

    // Returns true when the menu should close for a panel move.
    bool RenderPanelView() {
        auto& state = PerformanceProduct::state;
        bool closeMenu = false;
        UiWidgets::BeginColumns("panelColumns", 2, ImGui::GetFontSize() * 24.0f);

        UiWidgets::BeginSection("In game");
        SwitchRow("Show stats in game", &state.enabled);
        const bool inMatch = PerformanceMonitor::GetSnapshot().matchActive;
        if (!state.enabled) ImGui::BeginDisabled();
        if (UiWidgets::ButtonRow("Stats of this match", "Reset stats", "Resets the averages, lows, and peaks.", inMatch)) {
            PerformanceMonitor::RestartMatchStatistics();
        }
        if (!state.enabled) ImGui::EndDisabled();
        UiWidgets::EndSection();

        if (!state.enabled) ImGui::BeginDisabled();
        UiWidgets::BeginSection("Panel");
        PerformanceLayoutSelector();
        closeMenu = PositionPicker();
        SliderRow("performanceOpacity", "Background opacity", &state.opacity, 0.35f, 1.0f, UiWidgets::PercentText);
        float targetFps = static_cast<float>(state.targetFps);
        if (SliderRow("performanceTargetFps", "Target FPS", &targetFps, 30.0f, 360.0f, "%.0f FPS", "Used for stability calculation.")) {
            state.targetFps = static_cast<int>(std::round(targetFps));
        }
        float updateInterval = static_cast<float>(state.updateIntervalMs);
        if (SliderRow("performanceUpdateInterval", "Refresh every", &updateInterval, 50.0f, 1000.0f, "%.0f ms")) {
            state.updateIntervalMs = static_cast<int>(std::round(updateInterval / 10.0f)) * 10;
        }
        UiWidgets::EndSection();
        if (!state.enabled) ImGui::EndDisabled();

        static constexpr SavedData::Kind kSaved[] = {
            {"Match history", "match", "matches", "The frame rates and timelines in History.", "This can't be undone.", MatchHistory::Saved, MatchHistory::DeleteAll},
        };
        SavedData::Section(kSaved);

        // Each column is its own child window, so the disabled scope cannot
        // span the column break.
        UiWidgets::NextColumn();
        if (!state.enabled) ImGui::BeginDisabled();
        UiWidgets::BeginSection("Frames");
        SwitchRow("FPS", &state.showFps);
        SwitchRow("10-second average", &state.showRollingTenSecondAverageFps);
        SwitchRow("Frame time", &state.showFrameTime);
        SwitchRow("GPU time", &state.showGpuTime, "Time the graphics card spends drawing each frame. DirectX 11 only.");
        SwitchRow("Game thread time", &state.showGameTime, "Time the game spends updating each frame on the CPU.");
        SwitchRow("Match average", &state.showAverageFps);
        SwitchRow("Highest FPS", &state.showHighestFps);
        SwitchRow("1% low", &state.showOnePercentLow);
        SwitchRow("0.1% low", &state.showPointOnePercentLow);
        SwitchRow("Worst frame", &state.showWorstFrame);
        SwitchRow("Hitches", &state.showHitches, "Frames slower than 33 ms.");
        SwitchRow("Stability", &state.showStability, "Share of frames at the target or above.");
        ExpandedOnlySwitchRow("Graph", &state.showGraph, "Graph of the last 12 seconds.");
        UiWidgets::EndSection();

        UiWidgets::BeginSection("Match");
        SwitchRow("Ping", &state.showPing);
        ExpandedOnlySwitchRow("Ping details", &state.showPingStats, "Average, jitter, and worst.");
        SwitchRow("Match time", &state.showMatchTime);
        UiWidgets::EndSection();

        UiWidgets::BeginSection("System");
        SwitchRow("CPU usage", &state.showCpu);
        SwitchRow("Memory", &state.showMemory);
        SwitchRow("Video memory", &state.showVram);
        ExpandedOnlySwitchRow("Graphics card", &state.showGpu, nullptr);
        ExpandedOnlySwitchRow("Display", &state.showDisplay, "Resolution and refresh rate.");
        UiWidgets::EndSection();
        if (!state.enabled) ImGui::EndDisabled();

        UiWidgets::EndColumns();
        return closeMenu;
    }

    // Every rate option offers the same steps: every frame, or the monitor's
    // refresh rate, half of it, or a quarter. The numbers behind the steps
    // show in the segments' tooltips and in the status lines.
    float RateUpdates(const PerformanceProduct::UpdateRate rate) {
        return PerformanceProduct::UpdatesPerSecond(rate, DisplayRate::Hertz());
    }

    // "130 times a second" for a rate, written into `text`.
    const char* RateDetail(const PerformanceProduct::UpdateRate rate, char* text, const std::size_t size) {
        std::snprintf(text, size, "%g times a second", RateUpdates(rate));
        return text;
    }

    // Estimates per-option FPS impact from this PC's CPU topology, live or
    // recent match FPS, monitor refresh rate, and CPU/GPU balance. Only read
    // while the Boost tab is open.
    struct HardwareProfile {
        int physicalCores = 6;
        int extraCacheCores = 0;
        bool hybridCpu = false;
    };

    const HardwareProfile& DetectHardware() {
        static const HardwareProfile profile = [] {
            HardwareProfile result;
            const std::vector<CpuMonitor::CpuSet> sets = CpuMonitor::SystemCpuSets();
            int previousCore = -1;
            int cores = 0;
            int firstEfficiency = -1;
            bool hybrid = false;
            for (const CpuMonitor::CpuSet& set : sets) {
                if (set.core != previousCore) {
                    previousCore = set.core;
                    ++cores;
                }
                if (firstEfficiency < 0) {
                    firstEfficiency = set.efficiencyClass;
                } else if (set.efficiencyClass != firstEfficiency) {
                    hybrid = true;
                }
            }
            if (cores > 0) result.physicalCores = cores;
            result.extraCacheCores = CpuMonitor::ExtraCacheCores();
            result.hybridCpu = hybrid;
            return result;
        }();
        return profile;
    }

    // Whether any option leaves a character's animation as it was on some frames.
    bool HoldsAnimation(const PerformanceProduct::BoostSettings& b) {
        return b.animationRate != PerformanceProduct::UpdateRate::EveryFrame || b.outOfSight || b.ownHiddenBody;
    }

    struct BoostEstimate {
        float unboostedFps = 240.0f;
        float cpuWeight = 1.0f;
        float renderWeight = 1.0f;
        float gpuWeight = 0.75f;
        bool gpuBound = false;
        unsigned monitorHz = 60;
        HardwareProfile hardware{};

        float DedicatedCoreShare() const {
            const float coreScale = hardware.physicalCores <= 4 ? 0.5f : 1.0f;
            const float hybridScale = hardware.hybridCpu ? 1.2f : 1.0f;
            return 0.09f * coreScale * hybridScale * cpuWeight;
        }

        float RenderCoreShare() const {
            const float coreScale = hardware.physicalCores <= 4 ? 0.4f : 1.0f;
            return 0.06f * coreScale * renderWeight;
        }

        float CacheCoresShare() const {
            return hardware.extraCacheCores > 0 ? 0.08f * cpuWeight : 0.0f;
        }

        float RateShare(const PerformanceProduct::UpdateRate rate, const float fullShare) const {
            if (rate == PerformanceProduct::UpdateRate::EveryFrame) return 0.0f;
            const float updates = PerformanceProduct::UpdatesPerSecond(rate, monitorHz);
            const float skip = std::clamp(1.0f - updates / unboostedFps, 0.0f, 1.0f);
            return fullShare * skip * cpuWeight;
        }

        // In a match the HUD changes on most frames, so skipping unchanged
        // ones alone saves little.
        float ReuseHudShare() const {
            return 0.01f * cpuWeight;
        }

        float HudScreenRateShare() const {
            return RateShare(PerformanceProduct::UpdateRate::Monitor, 0.055f);
        }

        float ReuseHudPictureShare() const {
            return 0.02f * renderWeight;
        }

        float OutOfSightShare() const {
            return 0.025f * cpuWeight;
        }

        float HiddenBodyShare() const {
            const float skip = std::clamp(1.0f - PerformanceProduct::HiddenBodyUpdatesPerSecond(monitorHz) / unboostedFps, 0.0f, 1.0f);
            return 0.03f * skip * cpuWeight;
        }

        float ReuseBoundsShare() const {
            return 0.010f * cpuWeight;
        }

        float AmbientMapShare() const {
            return 0.012f * cpuWeight;
        }

        float ClutterShare() const {
            return 0.030f * (0.45f * renderWeight + 0.55f * gpuWeight);
        }

        float DepthPrePassShare() const {
            return 0.085f * renderWeight;
        }

        float FastAllocatorShare() const {
            return 0.035f * cpuWeight;
        }

        float PopupChecksShare() const {
            return 0.010f * cpuWeight;
        }

        float BackgroundUpdatesShare() const {
            return 0.045f * cpuWeight;
        }

        float HelperJobsShare() const {
            return 0.075f * cpuWeight;
        }

        float ScriptCallCacheShare() const {
            return 0.015f * cpuWeight;
        }

        float ScriptVariablesShare() const {
            return 0.020f * cpuWeight;
        }

        float GpuSyncShare() const {
            return 0.020f * renderWeight;
        }

        float D3d11StateCacheShare() const {
            return 0.08f * renderWeight;
        }

        float ThreadLagShare() const {
            return 0.09f * (0.5f * cpuWeight + 0.5f * renderWeight);
        }

        float CombinedShare(const PerformanceProduct::BoostSettings& b) const {
            float remaining = 1.0f;
            const auto add = [&](const float share) { remaining *= 1.0f - std::clamp(share, 0.0f, 0.30f); };
            if (b.dedicatedCore) {
                add(DedicatedCoreShare());
                if (b.dedicatedRenderCore) add(RenderCoreShare());
                if (b.cacheCores) add(CacheCoresShare());
            }
            add(RateShare(b.hudRefresh, 0.045f));
            if (b.hudAtScreenRate) add(HudScreenRateShare());
            if (b.reuseUnchangedHud) add(ReuseHudShare());
            if (b.reuseUnchangedHud && b.reuseHudPicture) add(ReuseHudPictureShare());
            add(RateShare(b.animationRate, 0.035f));
            add(RateShare(b.lightingRate, 0.024f));
            if (b.outOfSight) add(OutOfSightShare());
            if (b.ownHiddenBody) add(HiddenBodyShare());
            if (b.reuseBounds && HoldsAnimation(b)) add(ReuseBoundsShare());
            if (b.ambientMapEffects) add(AmbientMapShare());
            if (b.stripVisualClutter) add(ClutterShare());
            if (b.skipDepthPrePass) add(DepthPrePassShare());
            if (b.fastAllocator) add(FastAllocatorShare());
            if (b.fewerPopupChecks) add(PopupChecksShare());
            if (b.fewerBackgroundUpdates) add(BackgroundUpdatesShare());
            if (b.fewerHelperJobs) add(HelperJobsShare());
            if (b.scriptCallCache) add(ScriptCallCacheShare());
            if (b.scriptVariables) add(ScriptVariablesShare());
            if (b.fasterGpuSync) add(GpuSyncShare());
            if (b.d3d11StateCache) add(D3d11StateCacheShare());
            // Savings overlap, so the total eases toward a ceiling instead of
            // stopping at it, and a profile with more options still estimates more.
            constexpr float kCeiling = 0.42f;
            return kCeiling * std::tanh((1.0f - remaining) / kCeiling);
        }

        // A share of frame time saved as the FPS it adds, in percent. Unlike
        // FPS it holds still while the measured frame rate moves.
        int EstimatedPercent(const float share) const {
            const float clamped = std::clamp(share, 0.0f, 0.45f);
            const float gain = 100.0f * clamped / (1.0f - clamped);
            if (gain < 1.0f) return 0;
            if (gain < 20.0f) return static_cast<int>(std::lround(gain));
            return static_cast<int>(std::lround(gain / 5.0f)) * 5;
        }
    };

    BoostEstimate g_estimate;

    void RefreshBoostEstimate() {
        // The estimate is calibrated for the Windows scheduler and driver.
        if (Proton::Active()) return;
        BoostEstimate estimate;
        estimate.hardware = DetectHardware();
        estimate.monitorHz = DisplayRate::Hertz();
        if (estimate.monitorHz == 0) estimate.monitorHz = 60;

        const auto& snapshot = PerformanceMonitor::GetSnapshot();
        if (snapshot.matchActive && snapshot.gpuTimeMs > 0.05 && snapshot.frameTimeMs > 0.1) {
            const float gpuShare = std::clamp(static_cast<float>(snapshot.gpuTimeMs / snapshot.frameTimeMs), 0.15f, 1.0f);
            estimate.gpuBound = gpuShare >= 0.85f;
            if (estimate.gpuBound) {
                estimate.cpuWeight = 0.25f;
                estimate.renderWeight = 0.25f;
                estimate.gpuWeight = 1.25f;
            } else {
                estimate.cpuWeight = 1.0f;
                estimate.renderWeight = 1.0f;
                estimate.gpuWeight = 0.55f + 0.65f * gpuShare;
            }
        }

        // The FPS without any boost: each measurement less what the boost it
        // ran with added, so the estimates hold still while profiles are picked.
        const auto unboosted = [&estimate](const double fps, const PerformanceProduct::BoostSettings& boost) {
            estimate.unboostedFps = std::clamp(static_cast<float>(fps), 60.0f, 1200.0f);
            return estimate.unboostedFps * (1.0f - estimate.CombinedShare(boost));
        };
        const auto& active = PerformanceProduct::state.boost;
        float base = 0.0f;
        if (snapshot.matchActive && snapshot.rollingTenSecondAverageFps >= 30.0) {
            base = unboosted(snapshot.rollingTenSecondAverageFps, active);
        } else if (snapshot.matchActive && snapshot.averageFps >= 30.0) {
            base = unboosted(snapshot.averageFps, active);
        } else {
            const auto& matches = MatchHistory::Matches();
            float sum = 0.0f;
            int count = 0;
            for (auto it = matches.rbegin(); it != matches.rend() && count < 5; ++it) {
                if (it->averageFps < 30.0 || it->boostChanged) continue;
                sum += unboosted(it->averageFps, it->boost);
                ++count;
            }
            if (count > 0) {
                base = sum / static_cast<float>(count);
            } else if (snapshot.currentFps >= 30.0 && PerformanceProduct::state.menuFrameRateLimit <= 0.0f) {
                base = unboosted(snapshot.currentFps, active);
            }
        }
        estimate.unboostedFps = base > 0.0f ? std::clamp(base, 60.0f, 1200.0f) : 240.0f;
        g_estimate = estimate;
    }

    const char* HintNote(char (&buffer)[256], const char* text, const UiWidgets::Tone tone, const char* note) {
        return UiWidgets::FormatTooltipNote(buffer, sizeof(buffer), text, tone, note);
    }

    const char* HintFps(char (&buffer)[256], const char* text, const float share) {
        if (Proton::Active()) return text;
        const int percent = g_estimate.EstimatedPercent(share);
        if (percent <= 0) return HintNote(buffer, text, UiWidgets::Tone::Neutral, "Minimal FPS impact on your system");
        char note[48];
        std::snprintf(note, sizeof(note), "Est. +%d%% FPS on your system", percent);
        return HintNote(buffer, text, UiWidgets::Tone::Success, note);
    }

    const char* ShortFpsNote(char (&buffer)[192], const char* text, const float share) {
        if (Proton::Active()) return text;
        const int percent = g_estimate.EstimatedPercent(share);
        if (percent <= 0) return UiWidgets::FormatTooltipNote(buffer, sizeof(buffer), text, UiWidgets::Tone::Neutral, "Minimal FPS impact");
        char note[32];
        std::snprintf(note, sizeof(note), "Est. +%d%% FPS", percent);
        return UiWidgets::FormatTooltipNote(buffer, sizeof(buffer), text, UiWidgets::Tone::Success, note);
    }

    // "Est. +12% FPS" for a profile's whole set of options, or empty.
    void ProfileEstimate(char (&buffer)[32], const PerformanceProduct::BoostSettings& boost) {
        buffer[0] = '\0';
        if (Proton::Active()) return;
        const int percent = g_estimate.EstimatedPercent(g_estimate.CombinedShare(boost));
        if (percent > 0) std::snprintf(buffer, sizeof(buffer), "Est. +%d%% FPS", percent);
    }

    bool RateRow(const char* strId, const char* label, PerformanceProduct::UpdateRate* rate, const char* help, const float fullShare) {
        char monitorText[80];
        char halfText[80];
        char quarterText[80];
        std::snprintf(monitorText, sizeof(monitorText), "Updates %g times a second to match your monitor.", RateUpdates(PerformanceProduct::UpdateRate::Monitor));
        std::snprintf(halfText, sizeof(halfText), "Updates %g times a second (half your refresh rate).", RateUpdates(PerformanceProduct::UpdateRate::Half));
        std::snprintf(quarterText, sizeof(quarterText), "Updates %g times a second (a quarter of your refresh rate).", RateUpdates(PerformanceProduct::UpdateRate::Quarter));
        char monitor[192];
        char half[192];
        char quarter[192];
        const UiWidgets::Segment segments[] = {
            {"Instant", nullptr, true, "Updates every frame."},
            {"Monitor", nullptr, true, ShortFpsNote(monitor, monitorText, g_estimate.RateShare(PerformanceProduct::UpdateRate::Monitor, fullShare))},
            {"Half", nullptr, true, ShortFpsNote(half, halfText, g_estimate.RateShare(PerformanceProduct::UpdateRate::Half, fullShare))},
            {"Quarter", nullptr, true, ShortFpsNote(quarter, quarterText, g_estimate.RateShare(PerformanceProduct::UpdateRate::Quarter, fullShare))},
        };
        const PerformanceProduct::UpdateRate previewRate = *rate == PerformanceProduct::UpdateRate::EveryFrame ? PerformanceProduct::UpdateRate::Half : *rate;
        char rowHelp[256];
        int selected = static_cast<int>(*rate);
        if (!UiWidgets::SegmentedRow(strId, label, segments, IM_ARRAYSIZE(segments), &selected, HintFps(rowHelp, help, g_estimate.RateShare(previewRate, fullShare)))) return false;
        *rate = static_cast<PerformanceProduct::UpdateRate>(selected);
        return true;
    }

    // What a profile changes is gathered before it is drawn, so a list with
    // nothing in it is left out.
    struct ChangeLine {
        UiWidgets::Tone tone;
        char text[112];
        char detail[112];
        bool pulse;
    };
    std::vector<ChangeLine> g_changes;

    void AddChange(const UiWidgets::Tone tone, const char* text, const char* detail = nullptr, const bool pulse = false) {
        ChangeLine& line = g_changes.emplace_back();
        line.tone = tone;
        std::snprintf(line.text, sizeof(line.text), "%s", text);
        std::snprintf(line.detail, sizeof(line.detail), "%s", detail ? detail : "");
        line.pulse = pulse;
    }

    // Each feature's live status, listed under a profile as what it changes.
    void DedicatedCoreStatus() {
        const auto& boost = PerformanceProduct::state.boost;
        const int picked = boost.dedicatedCpu;
        char text[64];
        switch (DedicatedCore::CurrentStatus()) {
            case DedicatedCore::Status::Off:
            case DedicatedCore::Status::Choosing:
                if (picked >= 0) std::snprintf(text, sizeof(text), "Moving the game to CPU %d", picked);
                AddChange(UiWidgets::Tone::Neutral, picked >= 0 ? text : "Finding the quietest core", nullptr, true);
                break;
            case DedicatedCore::Status::Active:
                std::snprintf(text, sizeof(text), "The game runs on CPU %d", DedicatedCore::ReservedCpu());
                AddChange(UiWidgets::Tone::Success, text, picked >= 0 ? "You picked this CPU." : nullptr);
                break;
            case DedicatedCore::Status::Failed: {
                const bool outsideCache = picked >= 0 && boost.cacheCores && CpuMonitor::ExtraCacheCores() > 0 && !CpuMonitor::HasExtraCache(picked);
                if (picked >= 0) std::snprintf(text, sizeof(text), outsideCache ? "CPU %d has no extra cache. Pick one tagged Extra cache." : "CPU %d is not available on this PC.", picked);
                AddChange(UiWidgets::Tone::Warning, "No core reserved", picked >= 0 ? text : "This PC has no spare core, or Windows refused the change.");
                break;
            }
        }
    }

    void CacheCoresStatus() {
        const int cores = CpuMonitor::ExtraCacheCores();
        if (DedicatedCore::CurrentStatus() != DedicatedCore::Status::Active || cores == 0) return;
        if (!DedicatedCore::OnCacheCores()) {
            AddChange(UiWidgets::Tone::Warning, "The game cannot reach the cores with extra cache", "Another program limits which CPUs the game may use.");
            return;
        }
        char text[64];
        std::snprintf(text, sizeof(text), "The game stays on the %d cores with extra cache", cores);
        AddChange(UiWidgets::Tone::Success, text);
    }

    void RenderCoreStatus() {
        char text[48];
        switch (DedicatedCore::RenderStatus()) {
            case DedicatedCore::Status::Off:
                break;
            case DedicatedCore::Status::Choosing:
                AddChange(UiWidgets::Tone::Neutral, "Moving graphics to a core of their own", nullptr, true);
                break;
            case DedicatedCore::Status::Active:
                std::snprintf(text, sizeof(text), "Graphics run on CPU %d", DedicatedCore::RenderCpu());
                AddChange(UiWidgets::Tone::Success, text);
                break;
            case DedicatedCore::Status::Failed:
                AddChange(UiWidgets::Tone::Warning, "No second core reserved", PerformanceProduct::state.boost.dedicatedRenderCpu >= 0 ? "Pick a CPU on a different core than the game." : "This PC has no spare core, or Windows refused the change.");
                break;
        }
    }

    void OtherProgramsStatus() {
        if (DedicatedCore::CurrentStatus() != DedicatedCore::Status::Active) return;
        if (!CoreClearing::Supported()) {
            AddChange(UiWidgets::Tone::Warning, "Moving other programs is not supported on this system");
            return;
        }
        const int moved = CoreClearing::MovedPrograms();
        if (moved < 0) {
            AddChange(UiWidgets::Tone::Neutral, "Moving other programs", nullptr, true);
            return;
        }
        char text[48];
        std::snprintf(text, sizeof(text), DedicatedCore::OnCacheCores() ? "%d programs moved to the other cores" : "%d programs moved away", moved);
        AddChange(UiWidgets::Tone::Success, text);
    }

    void CoreStatuses() {
        const auto& boost = PerformanceProduct::state.boost;
        DedicatedCoreStatus();
        if (boost.dedicatedRenderCore) RenderCoreStatus();
        if (boost.cacheCores) CacheCoresStatus();
        if (boost.clearReservedCores) OtherProgramsStatus();
    }

    void HudRefreshStatus() {
        const auto refresh = PerformanceProduct::state.boost.hudRefresh;
        if (refresh == PerformanceProduct::UpdateRate::EveryFrame) return;
        char detail[32];
        switch (HudRefreshLimiter::CurrentStatus()) {
            case HudRefreshLimiter::Status::Waiting:
                AddChange(UiWidgets::Tone::Neutral, "HUD updates less often", "Starts in a match.");
                break;
            case HudRefreshLimiter::Status::Active:
                AddChange(UiWidgets::Tone::Success, "HUD updates less often", RateDetail(refresh, detail, sizeof(detail)));
                break;
            case HudRefreshLimiter::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "HUD refresh rate is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void HudCaptureStatus() {
        switch (HudCapture::CurrentStatus()) {
            case HudCapture::Status::Active:
                AddChange(UiWidgets::Tone::Success, "The HUD is redrawn only when it changes");
                break;
            case HudCapture::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Skipping unchanged HUD frames is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void HudScreenRateStatus() {
        if (!PerformanceProduct::state.boost.hudAtScreenRate) return;
        char detail[32];
        switch (HudCapture::SnapshotRateStatus()) {
            case HudCapture::Status::Off:
                AddChange(UiWidgets::Tone::Neutral, "The HUD is redrawn once per screen refresh", "Starts in a match.");
                break;
            case HudCapture::Status::Active:
                std::snprintf(detail, sizeof(detail), "%u times a second.", DisplayRate::Hertz());
                AddChange(UiWidgets::Tone::Success, "The HUD is redrawn once per screen refresh", detail);
                break;
            case HudCapture::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Redrawing the HUD once per screen refresh is not supported by this game version");
                break;
        }
    }

    void HudCacheStatus() {
        char detail[48];
        switch (HudCache::CurrentStatus()) {
            case HudCache::Status::Waiting:
                AddChange(UiWidgets::Tone::Neutral, "The HUD picture is reused", "Starts in a match.");
                break;
            case HudCache::Status::Active:
                std::snprintf(detail, sizeof(detail), "On %d%% of frames.", HudCache::ReusedPercent());
                AddChange(UiWidgets::Tone::Success, "The HUD picture is reused", detail);
                break;
            case HudCache::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Reusing the HUD picture is not supported with this game version or other mods");
                break;
            default:
                break;
        }
    }

    void AnimationStatus() {
        const auto rate = PerformanceProduct::state.boost.animationRate;
        if (rate == PerformanceProduct::UpdateRate::EveryFrame) return;
        char detail[32];
        switch (AnimationLimiter::CurrentStatus()) {
            case AnimationLimiter::Status::Waiting:
                AddChange(UiWidgets::Tone::Neutral, "Other characters animate less often", "Starts in a match.");
                break;
            case AnimationLimiter::Status::Active:
                AddChange(UiWidgets::Tone::Success, "Other characters animate less often", RateDetail(rate, detail, sizeof(detail)));
                break;
            case AnimationLimiter::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Animation rate is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void LightingStatus() {
        const auto rate = PerformanceProduct::state.boost.lightingRate;
        if (rate == PerformanceProduct::UpdateRate::EveryFrame) return;
        char detail[32];
        switch (LightingLimiter::CurrentStatus()) {
            case LightingLimiter::Status::Waiting:
                AddChange(UiWidgets::Tone::Neutral, "Lighting on other characters updates less often", "Starts in a match.");
                break;
            case LightingLimiter::Status::Active:
                AddChange(UiWidgets::Tone::Success, "Lighting on other characters updates less often", RateDetail(rate, detail, sizeof(detail)));
                break;
            case LightingLimiter::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Lighting rate is not supported by this game version");
                break;
            default:
                break;
        }
    }

    // The three limiters it runs through share their match gate.
    void OutOfSightStatus() {
        if (!PerformanceProduct::state.boost.outOfSight) return;
        const bool unsupported = AnimationLimiter::CurrentStatus() == AnimationLimiter::Status::Unsupported || LightingLimiter::CurrentStatus() == LightingLimiter::Status::Unsupported || EffectsLimiter::CurrentStatus() == EffectsLimiter::Status::Unsupported;
        if (unsupported) {
            AddChange(UiWidgets::Tone::Warning, "Slowing things out of sight is not fully supported by this game version");
        } else if (AnimationLimiter::CurrentStatus() == AnimationLimiter::Status::Waiting) {
            AddChange(UiWidgets::Tone::Neutral, "Things out of sight update less often", "Starts in a match.");
        } else {
            AddChange(UiWidgets::Tone::Success, "Things out of sight update less often", "30 times a second");
        }
    }

    void HiddenBodyStatus() {
        if (!PerformanceProduct::state.boost.ownHiddenBody) return;
        char detail[32];
        switch (AnimationLimiter::CurrentStatus()) {
            case AnimationLimiter::Status::Waiting:
                AddChange(UiWidgets::Tone::Neutral, "Your hidden body animates less often", "Starts in a match.");
                break;
            case AnimationLimiter::Status::Active:
                std::snprintf(detail, sizeof(detail), "%g times a second", PerformanceProduct::HiddenBodyUpdatesPerSecond(DisplayRate::Hertz()));
                AddChange(UiWidgets::Tone::Success, "Your hidden body animates less often", detail);
                break;
            case AnimationLimiter::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Slowing your hidden body is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void AmbientMapEffectsStatus() {
        if (!PerformanceProduct::state.boost.ambientMapEffects) return;
        switch (EffectsLimiter::CurrentStatus()) {
            case EffectsLimiter::Status::Waiting:
                AddChange(UiWidgets::Tone::Neutral, "Decorative map effects update less often", "Starts in a match.");
                break;
            case EffectsLimiter::Status::Active:
                AddChange(UiWidgets::Tone::Success, "Decorative map effects update less often", "15 times a second");
                break;
            case EffectsLimiter::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Slowing map effects is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void ClutterStatus() {
        if (!PerformanceProduct::state.boost.stripVisualClutter) return;
        switch (SceneOptimizer::ClutterStatus()) {
            case SceneOptimizer::Status::Active:
                AddChange(UiWidgets::Tone::Success, "Camera effects and extra shadows are turned off");
                break;
            case SceneOptimizer::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Stripping visual clutter is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void DepthPrePassStatus() {
        if (!PerformanceProduct::state.boost.skipDepthPrePass) return;
        switch (SceneOptimizer::DepthPrePassStatus()) {
            case SceneOptimizer::Status::Active:
                AddChange(UiWidgets::Tone::Success, "Opaque objects are submitted once per frame", "Depth pre-pass skipped.");
                break;
            case SceneOptimizer::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Skipping the depth pre-pass is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void MemoryCleanupStatus() {
        const auto cleanup = PerformanceProduct::state.boost.memoryCleanup;
        if (cleanup == PerformanceProduct::MemoryCleanup::GameDefault) return;
        const char* text = cleanup == PerformanceProduct::MemoryCleanup::Smart ? "Memory is cleaned up while you are out of the fight" : "Memory is cleaned up every 5 minutes";
        switch (GarbageCollection::CurrentStatus()) {
            case GarbageCollection::Status::Waiting:
                AddChange(UiWidgets::Tone::Neutral, text, "Starts in a match.");
                break;
            case GarbageCollection::Status::Active:
                AddChange(UiWidgets::Tone::Success, text);
                break;
            case GarbageCollection::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Memory clean-up timing is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void CleanupWalkStatus() {
        switch (CleanupWalk::CurrentStatus()) {
            case CleanupWalk::Status::Active:
                AddChange(UiWidgets::Tone::Success, "Memory clean-ups share their work between idle processor cores");
                break;
            case CleanupWalk::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Shorter clean-up pauses are not supported by this game version");
                break;
            default:
                break;
        }
    }

    void DecalWalkStatus() {
        switch (DecalWalk::CurrentStatus()) {
            case DecalWalk::Status::Active:
                AddChange(UiWidgets::Tone::Success, "Bullet marks and other decals are fitted to surfaces faster");
                break;
            case DecalWalk::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Faster decals are not supported by this game version");
                break;
            default:
                break;
        }
    }

    void AllocatorStatus() {
        switch (GameAllocator::CurrentStatus()) {
            case GameAllocator::Status::Active:
                AddChange(UiWidgets::Tone::Success, "The game's memory requests are served faster");
                break;
            case GameAllocator::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Faster memory requests are not supported by this game version");
                break;
            default:
                break;
        }
    }

    void TextureMemoryStatus() {
        switch (SceneOptimizer::TextureMemoryStatus()) {
            case SceneOptimizer::TextureStatus::Active:
                AddChange(UiWidgets::Tone::Success, "Textures stay loaded at full detail");
                break;
            case SceneOptimizer::TextureStatus::TooLittleMemory:
                AddChange(UiWidgets::Tone::Warning, "Keeping textures loaded needs a graphics card with 4 GB of memory");
                break;
            case SceneOptimizer::TextureStatus::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Keeping textures loaded is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void FullSpeedStatus() {
        if (!PerformanceProduct::state.boost.fullSpeedInBackground) return;
        if (WindowsScheduling::FullSpeedFailed()) {
            AddChange(UiWidgets::Tone::Warning, "Full speed in the background is not supported by this CPU");
        } else {
            AddChange(UiWidgets::Tone::Success, "Full speed while the game is in the background");
        }
    }

    void GameSchedulingStatus() {
        if (!PerformanceProduct::state.boost.gameScheduling) return;
        if (WindowsScheduling::GameSchedulingFailed()) {
            AddChange(UiWidgets::Tone::Warning, "Priority game scheduling could not be turned on");
        } else if (WindowsScheduling::GameSchedulingActive()) {
            AddChange(UiWidgets::Tone::Success, "Windows protects the game and graphics threads from background interruptions");
        }
    }

    void ProcessorHoldStatus() {
        switch (ProcessorHold::CurrentStatus()) {
            case ProcessorHold::Status::Active:
                AddChange(UiWidgets::Tone::Success, "The game and graphics threads no longer step aside for other programs");
                break;
            case ProcessorHold::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Hold the CPU could not be turned on");
                break;
            default:
                break;
        }
    }

    void UsageChecksStatus() {
        switch (UsageChecks::CurrentStatus()) {
            case UsageChecks::Status::Active:
                AddChange(UiWidgets::Tone::Success, "The game's usage checks run in the background");
                break;
            case UsageChecks::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Background usage checks could not be turned on");
                break;
            default:
                break;
        }
    }

    void TypingPopupsStatus() {
        switch (TypingPopups::CurrentStatus()) {
            case TypingPopups::Status::Active:
                AddChange(UiWidgets::Tone::Success, "The game checks for typing pop-ups less often");
                break;
            case TypingPopups::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Fewer typing pop-up checks is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void MouseMessagesStatus() {
        switch (MouseMessages::CurrentStatus()) {
            case MouseMessages::Status::Waiting:
                AddChange(UiWidgets::Tone::Neutral, "The game takes fewer mouse messages", "Starts while you aim.");
                break;
            case MouseMessages::Status::Active:
                AddChange(UiWidgets::Tone::Success, "The game takes fewer mouse messages");
                break;
            case MouseMessages::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Fewer mouse messages could not be turned on");
                break;
            default:
                break;
        }
    }

    void MouseReaderStatus() {
        switch (MouseReader::CurrentStatus()) {
            case MouseReader::Status::Waiting:
                AddChange(UiWidgets::Tone::Neutral, "Windows sends the game no pointer messages", "Starts while you aim.");
                break;
            case MouseReader::Status::Active:
                AddChange(UiWidgets::Tone::Success, "Windows sends the game no pointer messages");
                break;
            case MouseReader::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "No pointer messages while you aim could not be turned on");
                break;
            default:
                break;
        }
    }

    void BackgroundUpdatesStatus() {
        switch (BackgroundUpdates::CurrentStatus()) {
            case BackgroundUpdates::Status::Waiting:
                AddChange(UiWidgets::Tone::Neutral, "Background work updates less often", "Starts in a match.");
                break;
            case BackgroundUpdates::Status::Active:
                AddChange(UiWidgets::Tone::Success, "Background work updates less often");
                break;
            case BackgroundUpdates::Status::Partial:
                AddChange(UiWidgets::Tone::Warning, "Some background updates are not supported by this game version");
                break;
            case BackgroundUpdates::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Fewer background updates is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void HelperJobsStatus() {
        switch (HelperJobs::CurrentStatus()) {
            case HelperJobs::Status::Active:
                AddChange(UiWidgets::Tone::Success, "Helper threads get fewer, bigger jobs");
                break;
            case HelperJobs::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Fewer helper-thread jobs is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void ScriptCallCacheStatus() {
        switch (ScriptCallCache::CurrentStatus()) {
            case ScriptCallCache::Status::Active: {
                const ScriptCallCache::Usage usage = ScriptCallCache::CurrentUsage();
                char detail[96] = "";
                if (usage.lookupsPerFrame >= 1.f) std::snprintf(detail, sizeof(detail), "%.0f%% of %.0f lookups a frame come from memory.", usage.hitShare * 100.f, usage.lookupsPerFrame);
                AddChange(UiWidgets::Tone::Success, "Script calls skip repeated function searches", detail[0] ? detail : nullptr);
                break;
            }
            case ScriptCallCache::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Faster script calls is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void ScriptVariablesStatus() {
        switch (ScriptVariables::CurrentStatus()) {
            case ScriptVariables::Status::Active:
                AddChange(UiWidgets::Tone::Success, "Script variables copy plain values directly");
                break;
            case ScriptVariables::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Faster script variables is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void ControllerPollingStatus() {
        switch (ControllerPolling::CurrentStatus()) {
            case ControllerPolling::Status::Active: {
                const int kept = ControllerPolling::KeptControllers();
                if (kept == 0) {
                    AddChange(UiWidgets::Tone::Neutral, "Controllers stay connected between frames", "Starts when a controller is plugged in.");
                    break;
                }
                char detail[48];
                std::snprintf(detail, sizeof(detail), "%d controller%s.", kept, kept == 1 ? "" : "s");
                AddChange(UiWidgets::Tone::Success, "Controllers stay connected between frames", detail);
                break;
            }
            case ControllerPolling::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Faster controller polling is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void ServerLookupsStatus() {
        switch (ServerLookups::CurrentStatus()) {
            case ServerLookups::Status::Active:
                AddChange(UiWidgets::Tone::Success, "Server lookups are paused in matches and run every 10 minutes outside them");
                break;
            case ServerLookups::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Fewer server lookups is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void GpuSyncStatus() {
        switch (GpuSync::CurrentStatus()) {
            case GpuSync::Status::Active:
                AddChange(UiWidgets::Tone::Success, "Graphics sync waits without repeated flushes");
                break;
            case GpuSync::Status::Partial:
                AddChange(UiWidgets::Tone::Warning, "Part of faster graphics sync is not supported by this game version");
                break;
            case GpuSync::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Faster graphics sync is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void D3d11StateCacheStatus() {
        switch (D3D11StateCache::CurrentStatus()) {
            case D3D11StateCache::Status::Active:
                AddChange(UiWidgets::Tone::Success, "DirectX 11 state lookups and bindings are cached");
                break;
            case D3D11StateCache::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "DirectX 11 state cache is unavailable", "DirectX 11 only.");
                break;
            default:
                break;
        }
    }

    void SpinLocksStatus() {
        switch (SpinLocks::CurrentStatus()) {
            case SpinLocks::Status::Active:
                AddChange(UiWidgets::Tone::Success, "Thread locks spin briefly instead of sleeping right away");
                break;
            case SpinLocks::Status::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Faster thread locks is not supported on this system");
                break;
            default:
                break;
        }
    }

    void RenderHandOffStatus() {
        if (!PerformanceProduct::state.boost.renderHandOff || !EngineOptions::LookupDone()) return;
        if (EngineOptions::RenderHandOffActive()) {
            AddChange(UiWidgets::Tone::Success, "The render thread picks up new work without being woken for it");
        } else if (!EngineOptions::HasRenderHandOff()) {
            AddChange(UiWidgets::Tone::Warning, "Faster render hand-off is not supported by this game version");
        }
    }

    void LowLatencyStatus() {
        switch (FrameLimiter::CurrentLowLatencyStatus()) {
            case FrameLimiter::LowLatencyStatus::Active: {
                const double waitMs = FrameLimiter::InputWaitMs();
                const bool waits = waitMs >= 0.05;
                char detail[96] = "";
                if (FrameLimiter::RunsInStep()) {
                    if (waits) {
                        std::snprintf(detail, sizeof(detail), "Skips the one-frame delay and reads input %.1f ms later.", waitMs);
                    } else {
                        std::snprintf(detail, sizeof(detail), "Skips the one-frame delay.");
                    }
                } else if (waits) {
                    std::snprintf(detail, sizeof(detail), "Reads input %.1f ms later in each frame.", waitMs);
                }
                AddChange(UiWidgets::Tone::Success, "Frames pace before reading input", detail[0] ? detail : nullptr);
                break;
            }
            case FrameLimiter::LowLatencyStatus::Unsupported:
                AddChange(UiWidgets::Tone::Warning, "Low latency mode is not supported by this game version");
                break;
            default:
                break;
        }
    }

    // Bars that rise with a profile's strength; `level` of them are lit. A
    // negative level, for Custom, draws three sliders instead.
    void DrawProfileIcon(ImDrawList* draw, const ImVec2 center, const float size, const ImU32 color, const int level) {
        if (level < 0) {
            constexpr float kKnobs[] = {0.3f, 0.7f, 0.45f};
            const float width = std::round(size * 2.35f);
            const float left = std::round(center.x - width * 0.5f);
            for (int line = 0; line < 3; ++line) {
                const float y = std::round(center.y + (static_cast<float>(line) - 1.0f) * size * 0.7f);
                draw->AddLine(ImVec2(left, y), ImVec2(left + width, y), UiColor::ScaleAlpha(color, 0.45f), 1.5f);
                draw->AddCircleFilled(ImVec2(left + width * kKnobs[line], y), size * 0.24f, color);
            }
            return;
        }
        constexpr int kBars = 3;
        const float barWidth = std::round(size * 0.55f);
        const float gap = std::round(size * 0.35f);
        const float bottom = std::round(center.y + size * 0.9f);
        float x = std::round(center.x - (barWidth * kBars + gap * (kBars - 1)) * 0.5f);
        for (int bar = 0; bar < kBars; ++bar) {
            const float top = bottom - std::round(size * (0.8f + 0.5f * static_cast<float>(bar)));
            draw->AddRectFilled(ImVec2(x, top), ImVec2(x + barWidth, bottom), bar < level ? color : UiColor::ScaleAlpha(color, 0.3f), 1.0f);
            x += barWidth + gap;
        }
    }

    // The profiles side by side, each with its estimate; a narrow page wraps
    // them onto more rows.
    void ProfileTiles() {
        struct ProfileChoice {
            const char* id;
            const char* title;
            const char* description;
            PerformanceProduct::BoostProfile profile;
            int iconLevel;
        };
        static constexpr ProfileChoice kProfiles[] = {
            {"off", "Off", nullptr, PerformanceProduct::BoostProfile::Off, 0},
            {"minimal", "Minimal", "Gives the game its own CPU cores for the biggest jump with zero visual changes.", PerformanceProduct::BoostProfile::Minimal, 1},
            {"recommended", "Recommended", "Adds invisible engine, sync, and HUD tweaks while keeping the game looking identical.", PerformanceProduct::BoostProfile::Recommended, 2},
            {"maximum", "Maximum", "Pushes every safe FPS tweak, including simpler effects, while the HUD and animation stay smooth.", PerformanceProduct::BoostProfile::Maximum, 3},
            {"custom", "Custom", "Starts from the current profile and lets you change every option.", PerformanceProduct::BoostProfile::Custom, -1},
        };
        constexpr int kCount = IM_ARRAYSIZE(kProfiles);
        auto& state = PerformanceProduct::state;
        UiWidgets::BeginSection("Profile", "Pick a preset or fine-tune every tweak under Custom; switch to Recommended if Maximum ever feels unstable.");
        UiWidgets::BeginBlock();
        const float gap = ImGui::GetStyle().ItemSpacing.x;
        const float available = ImGui::GetContentRegionAvail().x;
        const int perRow = std::clamp(static_cast<int>((available + gap) / (ImGui::GetFontSize() * 8.5f + gap)), 1, kCount);
        const float width = std::floor((available - gap * static_cast<float>(perRow - 1)) / static_cast<float>(perRow));
        for (int index = 0; index < kCount; ++index) {
            const ProfileChoice& choice = kProfiles[index];
            if (index % perRow != 0) ImGui::SameLine(0.0f, gap);
            const bool selected = state.boostProfile == choice.profile;
            // Custom has an estimate only for the options it holds now. An
            // empty estimate still takes its line, so every tile is as tall.
            char estimate[32] = "";
            if (choice.profile != PerformanceProduct::BoostProfile::Custom) {
                ProfileEstimate(estimate, PerformanceProduct::BoostPreset(choice.profile));
            } else if (selected) {
                ProfileEstimate(estimate, state.boost);
            }
            const char* description = choice.description;
            if (Proton::Active() && choice.profile == PerformanceProduct::BoostProfile::Minimal) description = "Skips repeated graphics calls and gives the game priority over other programs. Looks the same.";
            if (!UiWidgets::ChoiceCard(choice.id, choice.title, estimate, description, selected, ImVec2(width, 0.0f), DrawProfileIcon, choice.iconLevel)) continue;
            // Custom starts from the options of the profile before it.
            state.boostProfile = choice.profile;
            if (choice.profile != PerformanceProduct::BoostProfile::Custom) state.boost = PerformanceProduct::BoostPreset(choice.profile);
        }
        UiWidgets::EndBlock();
        UiWidgets::EndSection();
    }

    using Readout = bool PerformanceProduct::State::*;
    // Every readout the in-game panel can show.
    constexpr Readout kReadouts[] = {
        &PerformanceProduct::State::showFps,
        &PerformanceProduct::State::showRollingTenSecondAverageFps,
        &PerformanceProduct::State::showFrameTime,
        &PerformanceProduct::State::showGpuTime,
        &PerformanceProduct::State::showGameTime,
        &PerformanceProduct::State::showAverageFps,
        &PerformanceProduct::State::showHighestFps,
        &PerformanceProduct::State::showOnePercentLow,
        &PerformanceProduct::State::showPointOnePercentLow,
        &PerformanceProduct::State::showWorstFrame,
        &PerformanceProduct::State::showGraph,
        &PerformanceProduct::State::showHitches,
        &PerformanceProduct::State::showStability,
        &PerformanceProduct::State::showPing,
        &PerformanceProduct::State::showPingStats,
        &PerformanceProduct::State::showMatchTime,
        &PerformanceProduct::State::showCpu,
        &PerformanceProduct::State::showMemory,
        &PerformanceProduct::State::showVram,
        &PerformanceProduct::State::showGpu,
        &PerformanceProduct::State::showDisplay,
    };
    constexpr Readout kSimpleReadouts[] = {&PerformanceProduct::State::showFps, &PerformanceProduct::State::showPing};
    constexpr Readout kDetailedReadouts[] = {
        &PerformanceProduct::State::showFps, &PerformanceProduct::State::showAverageFps, &PerformanceProduct::State::showOnePercentLow, &PerformanceProduct::State::showGraph, &PerformanceProduct::State::showPing, &PerformanceProduct::State::showPingStats,
    };

    enum StatsLayout {
        StatsOff,
        StatsSimple,
        StatsDetailed,
        StatsCustom,
    };

    bool Shows(const std::span<const Readout> shown, const Readout readout) {
        return std::find(shown.begin(), shown.end(), readout) != shown.end();
    }

    std::span<const Readout> LayoutReadouts(const int layout) {
        return layout == StatsSimple ? std::span<const Readout>(kSimpleReadouts) : std::span<const Readout>(kDetailedReadouts);
    }

    int CurrentStatsLayout(const PerformanceProduct::State& state) {
        if (!state.enabled) return StatsOff;
        for (const int layout : {StatsSimple, StatsDetailed}) {
            if (std::ranges::all_of(kReadouts, [&](const Readout readout) { return state.*readout == Shows(LayoutReadouts(layout), readout); })) return layout;
        }
        return StatsCustom;
    }

    // A screen with the readouts on it; a negative level draws sliders.
    void DrawStatsIcon(ImDrawList* draw, const ImVec2 center, const float size, const ImU32 color, const int level) {
        if (level < 0) {
            DrawProfileIcon(draw, center, size, color, level);
            return;
        }
        const ImVec2 half(std::round(size * 1.3f), std::round(size * 0.9f));
        const ImVec2 minimum(center.x - half.x, center.y - half.y);
        draw->AddRect(minimum, ImVec2(center.x + half.x, center.y + half.y), UiColor::ScaleAlpha(color, 0.45f), 2.0f, 0, 1.5f);
        constexpr float kWidths[] = {0.9f, 1.4f, 1.1f};
        const int lines = level == 0 ? 0 : (level == 1 ? 1 : 3);
        const float inset = std::round(size * 0.4f);
        const float thickness = std::round(size * 0.28f);
        for (int line = 0; line < lines; ++line) {
            const float y = minimum.y + inset + static_cast<float>(line) * (thickness + std::round(size * 0.2f));
            draw->AddRectFilled(ImVec2(minimum.x + inset, y), ImVec2(minimum.x + inset + std::round(size * kWidths[line]), y + thickness), color, 1.0f);
        }
    }

    struct SetupChoice {
        const char* id;
        const char* title;
        const char* detail;
        int value;
        int iconLevel;
    };

    // One row of choices. Returns the newly picked value, or -1.
    int SetupChoiceRow(const char* title, const SetupChoice* choices, const int count, const int selected, const UiWidgets::TileIconFn icon) {
        UiWidgets::SubHeader(title);
        ImGui::Dummy(ImVec2(0.0f, 2.0f));
        const float gap = ImGui::GetStyle().ItemSpacing.x;
        const float width = std::floor((ImGui::GetContentRegionAvail().x - gap * static_cast<float>(count - 1)) / static_cast<float>(count));
        int picked = -1;
        for (int index = 0; index < count; ++index) {
            const SetupChoice& choice = choices[index];
            if (index > 0) ImGui::SameLine(0.0f, gap);
            if (UiWidgets::ChoiceCard(choice.id, choice.title, choice.detail, nullptr, choice.value == selected, ImVec2(width, 0.0f), icon, choice.iconLevel)) picked = choice.value;
        }
        ImGui::Dummy(ImVec2(0.0f, std::round(ImGui::GetFontSize() * 0.9f)));
        return picked;
    }

    // The first time the page shows, it asks how much to boost and what to
    // show in game, over the menu blurred behind it.
    void RenderSetupSheet() {
        auto& state = PerformanceProduct::state;
        // What the player had when the sheet opened stays a choice, so a
        // Custom or Minimal setup is never lost by trying the others.
        struct Start {
            PerformanceProduct::BoostProfile profile;
            PerformanceProduct::BoostSettings boost;
            int stats;
            bool readouts[std::size(kReadouts)];
        };
        static std::optional<Start> start;
        if (!SetupSheet::Begin("setup", !state.setupDone, "Set up Performance", std::round(ImGui::GetFontSize() * 40.0f))) {
            start.reset();
            return;
        }
        if (!start) {
            start = Start{state.boostProfile, state.boost, CurrentStatsLayout(state), {}};
            for (std::size_t index = 0; index < std::size(kReadouts); ++index)
                start->readouts[index] = state.*kReadouts[index];
        }

        RefreshBoostEstimate();
        using PerformanceProduct::BoostProfile;
        const PerformanceProduct::BoostSettings customBoost = start->boost;
        struct BoostOffer {
            SetupChoice choice;
            PerformanceProduct::BoostSettings boost;
            bool always;
        };
        const BoostOffer kBoostOffers[] = {
            {{"off", "Off", nullptr, static_cast<int>(BoostProfile::Off), 0}, PerformanceProduct::BoostPreset(BoostProfile::Off), true},
            {{"minimal", "Minimal", nullptr, static_cast<int>(BoostProfile::Minimal), 1}, PerformanceProduct::BoostPreset(BoostProfile::Minimal), false},
            {{"recommended", "Recommended", nullptr, static_cast<int>(BoostProfile::Recommended), 2}, PerformanceProduct::BoostPreset(BoostProfile::Recommended), true},
            {{"maximum", "Maximum", nullptr, static_cast<int>(BoostProfile::Maximum), 3}, PerformanceProduct::BoostPreset(BoostProfile::Maximum), true},
            {{"custom", "Your options", nullptr, static_cast<int>(BoostProfile::Custom), -1}, customBoost, false},
        };
        SetupChoice boostChoices[std::size(kBoostOffers)];
        char estimates[std::size(kBoostOffers)][32];
        int boostCount = 0;
        for (const BoostOffer& offer : kBoostOffers) {
            if (!offer.always && offer.choice.value != static_cast<int>(start->profile)) continue;
            ProfileEstimate(estimates[boostCount], offer.boost);
            boostChoices[boostCount] = offer.choice;
            boostChoices[boostCount].detail = estimates[boostCount];
            ++boostCount;
        }
        const int pickedBoost = SetupChoiceRow("Boost", boostChoices, boostCount, static_cast<int>(state.boostProfile), DrawProfileIcon);
        if (pickedBoost >= 0) {
            state.boostProfile = static_cast<BoostProfile>(pickedBoost);
            state.boost = state.boostProfile == BoostProfile::Custom ? customBoost : PerformanceProduct::BoostPreset(state.boostProfile);
        }

        // An empty detail still takes its line, so every tile is as tall.
        static constexpr SetupChoice kStatsChoices[] = {
            {"statsOff", "Off", "", StatsOff, 0},
            {"statsSimple", "Simple", "FPS and ping", StatsSimple, 1},
            {"statsDetailed", "Detailed", "Lows, graph, network", StatsDetailed, 2},
            {"statsCustom", "Your panel", "", StatsCustom, -1},
        };
        const int statsCount = start->stats == StatsCustom ? 4 : 3;
        const int pickedStats = SetupChoiceRow("In-game stats", kStatsChoices, statsCount, CurrentStatsLayout(state), DrawStatsIcon);
        if (pickedStats >= 0) {
            state.enabled = pickedStats != StatsOff;
            for (std::size_t index = 0; index < std::size(kReadouts); ++index) {
                if (pickedStats == StatsCustom) state.*kReadouts[index] = start->readouts[index];
                if (pickedStats == StatsSimple || pickedStats == StatsDetailed) state.*kReadouts[index] = Shows(LayoutReadouts(pickedStats), kReadouts[index]);
            }
        }

        const float buttonWidth = std::round(ImGui::GetFontSize() * 7.0f);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - buttonWidth);
        if (UiWidgets::Button("Done", ImVec2(buttonWidth, ImGui::GetFrameHeight()), UiWidgets::ButtonKind::Primary)) state.setupDone = true;
        SetupSheet::End();
    }

    void ChangeList(const char* title, const std::size_t begin, const std::size_t end) {
        if (begin == end) return;
        UiWidgets::BeginSection(title);
        for (std::size_t index = begin; index < end; ++index) {
            const ChangeLine& line = g_changes[index];
            UiWidgets::StatusLine(line.tone, line.text, line.detail[0] ? line.detail : nullptr, line.pulse);
        }
        UiWidgets::EndSection();
    }

    // What a profile changes, in the two columns its options take under
    // Custom: the processor, memory, Windows, and display on the left, the
    // game on the right.
    void ProfileChanges() {
        const auto& boost = PerformanceProduct::state.boost;
        g_changes.clear();
        if (boost.dedicatedCore) CoreStatuses();
        MemoryCleanupStatus();
        CleanupWalkStatus();
        AllocatorStatus();
        TextureMemoryStatus();
        if (boost.gamePriority != PerformanceProduct::GamePriority::Default) AddChange(UiWidgets::Tone::Success, "The game goes first when programs compete for the CPU");
        FullSpeedStatus();
        GameSchedulingStatus();
        ProcessorHoldStatus();
        UsageChecksStatus();
        TypingPopupsStatus();
        MouseMessagesStatus();
        MouseReaderStatus();
        LowLatencyStatus();
        const std::size_t systemCount = g_changes.size();
        HudRefreshStatus();
        HudScreenRateStatus();
        HudCaptureStatus();
        HudCacheStatus();
        AnimationStatus();
        LightingStatus();
        OutOfSightStatus();
        HiddenBodyStatus();
        AmbientMapEffectsStatus();
        ClutterStatus();
        DepthPrePassStatus();
        DecalWalkStatus();
        BackgroundUpdatesStatus();
        HelperJobsStatus();
        ScriptCallCacheStatus();
        ScriptVariablesStatus();
        ControllerPollingStatus();
        ServerLookupsStatus();
        GpuSyncStatus();
        D3d11StateCacheStatus();
        SpinLocksStatus();
        RenderHandOffStatus();

        UiWidgets::BeginColumns("changeColumns", 2, ImGui::GetFontSize() * 24.0f);
        ChangeList("System", 0, systemCount);
        UiWidgets::NextColumn();
        ChangeList("Game", systemCount, g_changes.size());
        UiWidgets::EndColumns();
    }

    // Engine options the game version lacks, or that are still being looked
    // for, are left out.
    void EngineSettings() {
        auto& boost = PerformanceProduct::state.boost;
        char help[256];
        UiWidgets::BeginSection("Engine");
        SwitchRow("Fewer background updates", &boost.fewerBackgroundUpdates, HintFps(help, "Slows background systems like sound positions, streaming, overlays, voice, and RGB sync during matches.", g_estimate.BackgroundUpdatesShare()));
        SwitchRow("Fewer helper-thread jobs", &boost.fewerHelperJobs, HintFps(help, "Batches animation and effect work into fewer jobs to cut thread wake-up overhead.", g_estimate.HelperJobsShare()));
        SwitchRow("Faster script calls", &boost.scriptCallCache, HintFps(help, "Speeds up the game's own logic with zero visual changes.", g_estimate.ScriptCallCacheShare()));
        SwitchRow("Faster script variables", &boost.scriptVariables, HintFps(help, "Speeds up how the game's own logic reads its values, with zero visual changes.", g_estimate.ScriptVariablesShare()));
        SwitchRow("Faster controller polling", &boost.fasterControllerPolling);
        SwitchRow("Fewer server lookups", &boost.fewerServerLookups, HintNote(help, "Pauses server discovery checks during matches so they stop freezing your game.", UiWidgets::Tone::Info, "Prevents ~500 ms freezes"));
        SwitchRow("Faster graphics sync", &boost.fasterGpuSync, HintFps(help, "Stops the render thread from spamming GPU flushes while waiting for frame sync.", g_estimate.GpuSyncShare()));
        SwitchRow("DirectX 11 state cache", &boost.d3d11StateCache, HintFps(help, "Caches engine state lookups and skips duplicate DirectX 11 driver calls with zero visual changes.", g_estimate.D3d11StateCacheShare()));
        SwitchRow("Faster thread locks", &boost.spinLocks, HintNote(help, "Lets busy engine locks spin briefly instead of putting threads to sleep on short waits.", UiWidgets::Tone::Info, "Better 1% lows"));
        EngineOptions::RequestLookup();
        SceneOptimizer::RequestLookup();
        const bool found = EngineOptions::LookupDone();
        if (found && EngineOptions::HasRenderHandOff()) {
            SwitchRow("Faster render hand-off", &boost.renderHandOff, HintNote(help, "The render thread watches for new work for a moment before it sleeps, so the game thread no longer has to wake it for every piece of work.", UiWidgets::Tone::Info, "A few percent more FPS"));
        }
        if (found && EngineOptions::HasAsyncTick()) {
            bool asyncTick = boost.asyncTick == PerformanceProduct::EngineSwitch::GameDefault ? EngineOptions::AsyncTickByDefault() : boost.asyncTick == PerformanceProduct::EngineSwitch::On;
            if (SwitchRow("Parallel game updates", &asyncTick, HintNote(help, "Spreads actor updates across multiple CPU cores at once.", UiWidgets::Tone::Neutral, "Results vary by PC"))) {
                boost.asyncTick = asyncTick ? PerformanceProduct::EngineSwitch::On : PerformanceProduct::EngineSwitch::Off;
            }
        }
        if (SceneOptimizer::HasThreadLag()) {
            bool threadLag = boost.threadLag == PerformanceProduct::EngineSwitch::GameDefault ? SceneOptimizer::ThreadLagByDefault() : boost.threadLag == PerformanceProduct::EngineSwitch::On;
            const char* lagHelp = threadLag ? HintFps(help, "Lets the CPU start the next frame while the GPU draws the current one for higher FPS.", g_estimate.ThreadLagShare()) : HintNote(help, "Lets the CPU start the next frame while the GPU draws the current one for higher FPS.", UiWidgets::Tone::Warning, "Off lowers input lag, costs FPS");
            if (SwitchRow("Draw one frame behind", &threadLag, lagHelp)) {
                boost.threadLag = threadLag ? PerformanceProduct::EngineSwitch::On : PerformanceProduct::EngineSwitch::Off;
            }
        }
        if (!Proton::Active() && found && EngineOptions::HasFastEvents()) {
            static constexpr const char* kFastEvents[] = {"Off", "Game thread", "All threads"};
            int fastEvents = static_cast<int>(boost.fastEvents);
            if (UiWidgets::SegmentedRow("fastEvents", "Fast thread wake-up", kFastEvents, IM_ARRAYSIZE(kFastEvents), &fastEvents, HintNote(help, "Keeps worker threads briefly awake between frames so they react faster to new work.", UiWidgets::Tone::Info, "Better 1% lows"))) {
                boost.fastEvents = static_cast<PerformanceProduct::FastEvents>(fastEvents);
            }
            const bool spinning = boost.fastEvents != PerformanceProduct::FastEvents::Off;
            if (!spinning) ImGui::BeginDisabled();
            float awakeMilliseconds = static_cast<float>(boost.fastEventsAwakeMicroseconds) / 1000.0f;
            if (SliderRow("fastEventsAwake", "Stay awake for", &awakeMilliseconds, 0.04f, 4.0f, "%.2f ms", "How long threads stay ready before sleeping (higher uses more CPU power).")) {
                boost.fastEventsAwakeMicroseconds = static_cast<int>(std::round(awakeMilliseconds * 1000.0f));
            }
            if (!spinning) ImGui::EndDisabled();
        }
        UiWidgets::EndSection();
    }

    // On a CPU whose cores all share the same cache the row is greyed out
    // and reads off.
    void CacheCoresRow() {
        const int cores = CpuMonitor::ExtraCacheCores();
        if (cores == 0) {
            bool off = false;
            ImGui::BeginDisabled();
            SwitchRow("Keep the game on the cores with extra cache", &off, "Your CPU does not have separate extra-cache cores.");
            ImGui::EndDisabled();
            return;
        }
        char text[96];
        char help[256];
        std::snprintf(text, sizeof(text), "Keeps the game on your %d extra-cache cores for faster memory access.", cores);
        SwitchRow("Keep the game on the cores with extra cache", &PerformanceProduct::state.boost.cacheCores, HintFps(help, text, g_estimate.CacheCoresShare()));
    }

    // Options of the dedicated core sit indented under its switch and grey out
    // while it is off. The cores to pick from follow.
    void CoreSettings() {
        auto& boost = PerformanceProduct::state.boost;
        char help[256];
        UiWidgets::BeginSection("CPU core");
        SwitchRow("Dedicated CPU core", &boost.dedicatedCore, HintFps(help, "Pins the game to a quiet, fast CPU core of its own so background work stops fighting it.", g_estimate.DedicatedCoreShare()));
        ImGui::Indent(22.0f);
        if (!boost.dedicatedCore) ImGui::BeginDisabled();
        SwitchRow("Second core for graphics", &boost.dedicatedRenderCore, HintFps(help, "Gives rendering its own separate CPU core so it never stalls the game thread.", g_estimate.RenderCoreShare()));
        CacheCoresRow();
        if (!CoreClearing::Supported()) {
            bool off = false;
            ImGui::BeginDisabled();
            SwitchRow("Move other programs away", &off, "Not supported on this system.");
            ImGui::EndDisabled();
        } else {
            SwitchRow("Move other programs away", &boost.clearReservedCores, HintNote(help, "Pushes your other open apps off the game's reserved cores.", UiWidgets::Tone::Info, "Better 1% lows"));
        }
        SwitchRow("Avoid cores busy with devices", &boost.avoidInterruptCores, HintNote(help, "Skips cores busy with mouse, network, and audio interrupts (shown in amber below).", UiWidgets::Tone::Info, "Better 1% lows"));
        if (!boost.dedicatedCore) ImGui::EndDisabled();
        ImGui::Unindent(22.0f);
        if (boost.dedicatedCore) {
            UiWidgets::BeginBlock();
            CorePicker::Render(boost.dedicatedCpu, boost.dedicatedRenderCore ? &boost.dedicatedRenderCpu : nullptr);
            UiWidgets::EndBlock();
        }
        UiWidgets::EndSection();
    }

    void RateSettings() {
        auto& boost = PerformanceProduct::state.boost;
        char help[256];
        UiWidgets::BeginSection("HUD");
        RateRow("hudRefresh", "Refresh rate", &boost.hudRefresh, "Updates HUD numbers and bars less often to save CPU time (very low rates can flicker).", 0.045f);
        SwitchRow("Redraw once per screen refresh", &boost.hudAtScreenRate, HintFps(help, "Rebuilds the HUD once per screen refresh instead of every frame during matches.", g_estimate.HudScreenRateShare()));
        SwitchRow("Skip unchanged frames", &boost.reuseUnchangedHud, HintFps(help, "Skips rebuilding the HUD on frames where nothing on screen changed.", g_estimate.ReuseHudShare()));
        ImGui::Indent(22.0f);
        if (!boost.reuseUnchangedHud) ImGui::BeginDisabled();
        SwitchRow("Reuse the HUD picture", &boost.reuseHudPicture, HintFps(help, "Shows the last drawn HUD again until something on it changes, saving graphics work.", g_estimate.ReuseHudPictureShare()));
        if (!boost.reuseUnchangedHud) ImGui::EndDisabled();
        ImGui::Unindent(22.0f);
        UiWidgets::EndSection();

        UiWidgets::BeginSection("Other characters");
        RateRow("animationRate", "Animation", &boost.animationRate, "Updates other players' animations less often to free up CPU time (low rates can look choppy).", 0.035f);
        RateRow("lightingRate", "Lighting", &boost.lightingRate, "Refreshes dynamic lighting on other champions and objects less often during matches.", 0.024f);
        SwitchRow("Slower when out of sight", &boost.outOfSight, HintFps(help, "Drops animations, lighting, and effects for off-screen players down to 30 times a second.", g_estimate.OutOfSightShare()));
        UiWidgets::EndSection();

        UiWidgets::BeginSection("Your character");
        SwitchRow("Slower hidden body", &boost.ownHiddenBody, HintFps(help, "In first person, animates your own hidden third-person body once per screen refresh instead of every frame.", g_estimate.HiddenBodyShare()));
        UiWidgets::EndSection();

        UiWidgets::BeginSection("All characters");
        const bool holdsAnimation = HoldsAnimation(boost);
        if (!holdsAnimation) ImGui::BeginDisabled();
        SwitchRow("Fewer size checks", &boost.reuseBounds, HintFps(help, "Measures how much room a character takes up only when its pose or facing changes, not on every frame. Works with the slower animation options above.", g_estimate.ReuseBoundsShare()));
        if (!holdsAnimation) ImGui::EndDisabled();
        UiWidgets::EndSection();

        UiWidgets::BeginSection("Scene");
        SwitchRow("Strip visual clutter", &boost.stripVisualClutter, HintFps(help, "Turns off camera effects, ragdolls, foliage sway, and extra shadows and lights left on at Low. Fog, foliage, and props stay.", g_estimate.ClutterShare()));
        const char* prePassHelp = g_estimate.gpuBound ? HintNote(help, "Draws solid geometry once instead of twice per frame to cut render-thread CPU work.", UiWidgets::Tone::Warning, "Best when CPU-bound (you look GPU-bound)") : HintFps(help, "Draws solid geometry once instead of twice per frame to cut render-thread CPU work.", g_estimate.DepthPrePassShare());
        SwitchRow("Skip depth pre-pass", &boost.skipDepthPrePass, prePassHelp);
        SwitchRow("Slower map effects", &boost.ambientMapEffects, HintFps(help, "Slows decorative map particles to 15 Hz in matches while keeping champion abilities at full speed.", g_estimate.AmbientMapShare()));
        SwitchRow("Faster decals", &boost.fasterDecals, HintNote(help, "Fits bullet marks and other decals to the surface they land on in less time. They look the same.", UiWidgets::Tone::Info, "Fewer hitches"));
        UiWidgets::EndSection();
    }

    void MemorySettings() {
        auto& boost = PerformanceProduct::state.boost;
        char help[256];
        char rarelyHelp[192];
        char smartHelp[192];
        UiWidgets::BeginSection("Memory");
        const UiWidgets::Segment kCleanups[] = {
            {"Default", nullptr, true, "Runs the game's normal memory clean-up every 30 seconds."},
            {"Rarely", nullptr, true, UiWidgets::FormatTooltipNote(rarelyHelp, sizeof(rarelyHelp), "Stretches memory clean-up out to once every 5 minutes.", UiWidgets::Tone::Info, "Fewer stutters")},
            {"Smart", nullptr, true, UiWidgets::FormatTooltipNote(smartHelp, sizeof(smartHelp), "Waits for quiet moments between fights to clean up memory.", UiWidgets::Tone::Info, "Better 1% lows")},
        };
        static constexpr PerformanceProduct::MemoryCleanup kCleanupChoices[] = {
            PerformanceProduct::MemoryCleanup::GameDefault,
            PerformanceProduct::MemoryCleanup::Rarely,
            PerformanceProduct::MemoryCleanup::Smart,
        };
        int cleanup = static_cast<int>(std::find(std::begin(kCleanupChoices), std::end(kCleanupChoices), boost.memoryCleanup) - std::begin(kCleanupChoices));
        if (UiWidgets::SegmentedRow("memoryCleanup", "Clean-up", kCleanups, IM_ARRAYSIZE(kCleanups), &cleanup, HintNote(help, "Controls when unused memory is cleared so clean-up pauses stop hitting mid-fight.", UiWidgets::Tone::Info, "Fewer stutters"))) {
            boost.memoryCleanup = kCleanupChoices[cleanup];
        }
        SwitchRow("Shorter clean-up pauses", &boost.fasterCleanup, HintNote(help, "The game stops for a moment at each memory clean-up to check what is still in use. This shares that check between idle processor cores.", UiWidgets::Tone::Info, "Fewer stutters"));
        SwitchRow("Faster memory requests", &boost.fastAllocator, HintFps(help, "Swaps the game and C runtime allocators for mimalloc (turn off if you hit crashes).", g_estimate.FastAllocatorShare()));
        SwitchRow("Keep textures loaded", &boost.keepTexturesLoaded, HintNote(help, "Holds textures at full detail instead of reloading them as you move (needs a 4 GB graphics card).", UiWidgets::Tone::Warning, "The game uses about twice the memory"));
        UiWidgets::EndSection();
    }

    void WindowsSettings() {
        auto& boost = PerformanceProduct::state.boost;
        char help[256];
        UiWidgets::BeginSection("Windows");
        static constexpr const char* kPriorities[] = {"Default", "Above normal", "High"};
        int priority = static_cast<int>(boost.gamePriority);
        if (UiWidgets::SegmentedRow("gamePriority", "Game priority", kPriorities, IM_ARRAYSIZE(kPriorities), &priority, HintNote(help, "Gives Paladins priority over background apps (High can stutter streams or Discord).", UiWidgets::Tone::Info, "Better 1% lows"))) {
            boost.gamePriority = static_cast<PerformanceProduct::GamePriority>(priority);
        }
        const char* bgSpeedHelp = g_estimate.hardware.hybridCpu ? HintNote(help, "Stops Windows from throttling the game onto slower efficiency cores when unfocused.", UiWidgets::Tone::Info, "Prevents hybrid-CPU slowdowns") : HintNote(help, "Stops Windows from throttling the game onto slower efficiency cores when unfocused.", UiWidgets::Tone::Neutral, "Only needed on hybrid Intel CPUs");
        SwitchRow("Full speed in the background", &boost.fullSpeedInBackground, bgSpeedHelp);
        SwitchRow("Priority game scheduling", &boost.gameScheduling, HintNote(help, "Registers game threads with Windows Game Mode and sets a 0.5 ms timer for smoother pacing.", UiWidgets::Tone::Info, "Better 1% lows"));
        SwitchRow("Hold the CPU", &boost.holdProcessor, HintNote(help, "The game and the graphics driver step aside for other programs several times a frame, and Windows can then hold the game back for 20 ms or more. This keeps them running.", UiWidgets::Tone::Info, "Fewer hitches"));
        SwitchRow("Usage checks in the background", &boost.backgroundUsageChecks, HintNote(help, "Moves the game's periodic CPU usage checks off the main thread.", UiWidgets::Tone::Info, "Fewer micro-stutters"));
        SwitchRow("Fewer typing pop-up checks", &boost.fewerPopupChecks, HintFps(help, "Stops the game from polling Windows for typing pop-ups every single frame.", g_estimate.PopupChecksShare()));
        SwitchRow("Fewer mouse messages while you aim", &boost.fewerMouseMessages, HintNote(help, "With no pointer on screen, the game takes the pointer's position from Windows 20 times a second instead of 250. Aim reads the mouse directly and stays the same.", UiWidgets::Tone::Info, "For mice that report very often"));
        SwitchRow("No pointer messages while you aim", &boost.mouseReader, HintNote(help, "The mod reads the mouse in the game's place, and Windows stops sending the game a message for every movement. Aim gets the same mouse reports.", UiWidgets::Tone::Info, "For mice that report very often"));
        UiWidgets::EndSection();
    }

    using PerformanceProduct::MaxFrameRateLimit;
    using PerformanceProduct::MinFrameRateLimit;

    // The slider is logarithmic from the lowest to the highest limit, holds
    // the highest limit for a short stretch, and its right end is no limit.
    constexpr float kHighestLimitPosition = 0.98f;

    float FrameRateLimitToPosition(const float frameRate) {
        if (frameRate <= 0.0f) return 1.0f;
        return kHighestLimitPosition * std::log(frameRate / MinFrameRateLimit) / std::log(MaxFrameRateLimit / MinFrameRateLimit);
    }

    float PositionToFrameRateLimit(const float position) {
        if (position >= 1.0f) return 0.0f;
        const float scale = (std::min)(position / kHighestLimitPosition, 1.0f);
        return std::round(MinFrameRateLimit * std::pow(MaxFrameRateLimit / MinFrameRateLimit, scale));
    }

    void WriteFrameRateLimitText(const float position, char* buffer, const std::size_t size) {
        const float frameRate = PositionToFrameRateLimit(position);
        if (frameRate <= 0.0f) {
            std::snprintf(buffer, size, "Unlimited");
        } else {
            std::snprintf(buffer, size, "%.0f FPS", frameRate);
        }
    }

    void FrameRateLimitRow(const char* strId, const char* label, float& frameRate, const char* help = nullptr) {
        float position = FrameRateLimitToPosition(frameRate);
        if (SliderRow(strId, label, &position, 0.0f, 1.0f, WriteFrameRateLimitText, help)) frameRate = PositionToFrameRateLimit(position);
    }

    // Apart from the profiles, since no profile changes the limits.
    void FrameRateLimitSettings() {
        auto& state = PerformanceProduct::state;
        char help[256];
        UiWidgets::BeginSection("Frame rate limit", HintNote(help, "Caps your FPS separately from the game's setting for steadier pacing and lower temperatures.", UiWidgets::Tone::Neutral, "Steadier frame times"));
        FrameRateLimitRow("menuFrameRateLimit", "Outside matches", state.menuFrameRateLimit, "Caps FPS in menus, lobbies, and champion select so your PC stays quiet between games.");
        FrameRateLimitRow("matchFrameRateLimit", "In matches", state.matchFrameRateLimit, "Caps FPS during matches for consistent frame pacing and lower input delay when GPU-bound.");
        FrameRateLimitRow("backgroundFrameRateLimit", "In the background", state.backgroundFrameRateLimit, "Caps FPS while another window is in front, so the game leaves your processor and graphics card to it.");
        UiWidgets::EndSection();
    }

    void DisplaySettings() {
        auto& boost = PerformanceProduct::state.boost;
        char help[256];
        UiWidgets::BeginSection("Display");
        SwitchRow("Modern display mode", &boost.flipPresentation, HintNote(help, "Shows each frame as soon as it is drawn instead of queuing frames, on DirectX 11 (applies after restart).", UiWidgets::Tone::Info, "Lower input delay"));
        SwitchRow("Low latency mode", &boost.lowLatency, HintNote(help, "Waits right before reading your mouse and keyboard instead of right before showing a frame.", UiWidgets::Tone::Info, "Lower input delay"));
        UiWidgets::EndSection();
    }

    // Processor, memory, Windows, and display options take the left column
    // and the game's options the right one, like the lists under a profile.
    // A narrow page stacks them, since a column must fit a row's label and
    // its widest segmented control.
    void CustomSettings() {
        UiWidgets::BeginColumns("customColumns", 2, ImGui::GetFontSize() * 30.0f);
        if (!Proton::Active()) CoreSettings();
        MemorySettings();
        if (Proton::Active()) {
            auto& boost = PerformanceProduct::state.boost;
            UiWidgets::BeginSection("Scheduling and input");
            static constexpr const char* kPriorities[] = {"Default", "Above normal", "High"};
            int priority = static_cast<int>(boost.gamePriority);
            if (UiWidgets::SegmentedRow("gamePriority", "Game priority", kPriorities, IM_ARRAYSIZE(kPriorities), &priority, "Gives Paladins priority over other programs if your system allows it (High can stutter streams or Discord).")) {
                boost.gamePriority = static_cast<PerformanceProduct::GamePriority>(priority);
            }
            SwitchRow("Hold the CPU", &boost.holdProcessor, "The game steps aside for other programs several times a frame. This keeps it running.");
            SwitchRow("Usage checks in the background", &boost.backgroundUsageChecks, "Moves the game's periodic CPU usage checks off the main thread.");
            SwitchRow("Fewer typing pop-up checks", &boost.fewerPopupChecks, "Stops the game from checking for typing pop-ups every single frame.");
            SwitchRow("Fewer mouse messages while you aim", &boost.fewerMouseMessages, "With no pointer on screen, the game takes the pointer's position 20 times a second. Aim reads the mouse directly and stays the same.");
            UiWidgets::EndSection();
        } else {
            WindowsSettings();
            DisplaySettings();
        }
        UiWidgets::NextColumn();
        RateSettings();
        EngineSettings();
        UiWidgets::EndColumns();
    }

    void FindingRow(const SystemCheck::Finding& finding) {
        constexpr const char* kOpen = "Open settings";
        const bool opens = finding.page != SystemCheck::SettingsPage::None;
        const UiWidgets::Tone tone = finding.severity == SystemCheck::Severity::Problem ? UiWidgets::Tone::Warning : UiWidgets::Tone::Info;
        ImGui::PushID(finding.title.c_str());
        UiWidgets::BeginRow(finding.title.c_str(), finding.help.empty() ? nullptr : finding.help.c_str(), opens ? UiWidgets::ButtonWidth(kOpen) : 0.0f, 0.0f, UiWidgets::ToneColor(tone), finding.detail.empty() ? nullptr : finding.detail.c_str());
        if (opens && UiWidgets::Button(kOpen)) SystemCheck::Open(finding.page);
        UiWidgets::EndRow();
        ImGui::PopID();
    }

    // Findings only the running match shows. Returns true when it drew one.
    bool LiveFindings() {
        const auto& snapshot = PerformanceMonitor::GetSnapshot();
        if (!snapshot.matchActive || snapshot.presentSyncInterval == 0) return false;
        FindingRow({SystemCheck::Severity::Tip, "V-Sync is on", "FPS stays at the refresh rate.", "Turn V-Sync off in the game's video settings for more FPS and less delay.", SystemCheck::SettingsPage::None});
        return true;
    }

    void ProtonSettings() {
        const auto& launch = Proton::Settings();
        auto& enabled = PerformanceProduct::state.protonOptimizations;
        UiWidgets::BeginSection("Linux and Proton", "The launcher sets DXVK options before the game starts.");
        SwitchRow("Proton optimizations", &enabled, "Use Linux scheduling and DXVK presentation. Restart the game to apply changes.");
        if (launch.active != enabled) UiWidgets::StatusLine(UiWidgets::Tone::Info, "Restart the game to apply this change");
        if (launch.active) {
            auto& pin = PerformanceProduct::state.protonPinThreads;
            if (launch.gameCpu >= 0) {
                SwitchRow("Pin game and render threads", &pin, "Keeps the two threads on separate cores during matches. Linux can do better on its own, so compare your frame times.");
                if (pin) {
                    char pair[48];
                    std::snprintf(pair, sizeof(pair), "Game %d, render %d", launch.gameCpu, launch.renderCpu);
                    UiWidgets::ValueRow("Selected CPUs", pair);
                }
            }
            const auto status = ProtonAffinity::CurrentStatus();
            UiWidgets::ValueRow("Thread scheduling", status == ProtonAffinity::Status::Active ? "Pinned" : status == ProtonAffinity::Status::RestoreFailed ? "Still pinned" : "Linux");
            if (status == ProtonAffinity::Status::Unavailable) UiWidgets::StatusLine(UiWidgets::Tone::Warning, "Could not pin both threads", "Check the CPUs chosen in the launcher.");
            if (status == ProtonAffinity::Status::RestoreFailed) UiWidgets::StatusLine(UiWidgets::Tone::Warning, "Could not undo the pinning", "Restart Paladins to undo it.");
            if (launch.lowLatencyRequested) UiWidgets::ValueRow("DXVK request", "Low latency");
            if (launch.frameLimit) {
                char text[32];
                std::snprintf(text, sizeof(text), "%u FPS", launch.frameLimit);
                UiWidgets::ValueRow("DXVK limit requested", text);
            }
            const auto& snapshot = PerformanceMonitor::GetSnapshot();
            if (!snapshot.gpuName.empty()) UiWidgets::ValueRow("Graphics card", snapshot.gpuName.c_str());
            if (const unsigned hz = DisplayRate::Hertz()) {
                char text[32];
                std::snprintf(text, sizeof(text), "%u Hz", hz);
                UiWidgets::ValueRow("Refresh rate", text);
            }
            if (launch.frameLimit && (PerformanceProduct::state.matchFrameRateLimit > 0.0f || PerformanceProduct::state.menuFrameRateLimit > 0.0f)) {
                UiWidgets::StatusLine(UiWidgets::Tone::Warning, "Two frame limiters are enabled", "Set both foreground limits to zero to leave pacing to DXVK.");
            }
        }
        UiWidgets::EndSection();
    }

    // The check runs once per session on a worker; Check again repeats it.
    void YourPcSettings() {
        if (Proton::Settings().wine) {
            ProtonSettings();
            if (Proton::Active()) return;
        }
        const std::shared_ptr<const SystemCheck::Report> report = SystemCheck::Latest();
        UiWidgets::BeginSection("Your PC", "Read from this PC and its Windows settings.");
        if (!report) {
            UiWidgets::StatusLine(UiWidgets::Tone::Neutral, "Checking this PC", nullptr, true);
            UiWidgets::EndSection();
            return;
        }
        UiWidgets::ValueRow("Processor", report->processor.c_str(), report->processorDetail.empty() ? nullptr : report->processorDetail.c_str());
        UiWidgets::ValueRow("Memory", report->memory.c_str());
        UiWidgets::ValueRow("Graphics card", report->graphics.c_str());
        if (!report->display.empty()) UiWidgets::ValueRow("Display", report->display.c_str());
        if (!report->displayDelay.empty()) UiWidgets::ValueRow("Display delay", report->displayDelay.c_str(), "From a finished frame to the screen");
        UiWidgets::EndSection();

        UiWidgets::BeginSection("Suggestions");
        for (const SystemCheck::Finding& finding : report->findings)
            FindingRow(finding);
        const bool liveFinding = LiveFindings();
        if (report->findings.empty() && !liveFinding) UiWidgets::StatusLine(UiWidgets::Tone::Success, "Nothing to change on this PC");
        if (SystemCheck::Running()) {
            UiWidgets::StatusLine(UiWidgets::Tone::Neutral, "Checking again", nullptr, true);
        } else if (UiWidgets::ActionRow("Check again", nullptr, UiWidgets::ButtonKind::Secondary)) {
            SystemCheck::Latest(true);
        }
        UiWidgets::EndSection();
    }

    enum class ProfileLists {
        None,
        Changes,
        Options,
    };

    ProfileLists ListsOf(const PerformanceProduct::BoostProfile profile) {
        if (profile == PerformanceProduct::BoostProfile::Off) return ProfileLists::None;
        return profile == PerformanceProduct::BoostProfile::Custom ? ProfileLists::Options : ProfileLists::Changes;
    }

    void RenderLists(const ProfileLists lists) {
        if (lists == ProfileLists::Changes) ProfileChanges();
        if (lists == ProfileLists::Options) CustomSettings();
    }

    // The profile comes first with what it changes or, under Custom, its
    // options right below; the settings no profile touches follow.
    void RenderBoostView() {
        static ProfileLists shown = ProfileLists::None;
        RefreshBoostEstimate();
        ProfileTiles();
        // ImGui leaves a list blank for the first frame, in which it measures
        // it, so new lists spend that frame out of sight under the old ones.
        const ProfileLists chosen = ListsOf(PerformanceProduct::state.boostProfile);
        if (shown != chosen) {
            const ImVec2 top = ImGui::GetCursorPos();
            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 0.0f);
            RenderLists(chosen);
            ImGui::PopStyleVar();
            ImGui::SetCursorPos(top);
        }
        RenderLists(shown);
        shown = chosen;
        UiWidgets::BeginColumns("boostColumns", 2, ImGui::GetFontSize() * 24.0f);
        FrameRateLimitSettings();
        UiWidgets::BeginSection("Audio");
        SwitchRow("Skip old announcer lines after Alt-Tab", &PerformanceProduct::state.altTabAudio, "Leaves out lines that piled up while another window was in front, and keeps two lines from playing at once.");
        UiWidgets::EndSection();
        UiWidgets::NextColumn();
        YourPcSettings();
        UiWidgets::EndColumns();
    }

    enum View {
        PanelView,
        BoostView,
        HistoryView,
    };

    // Returns what the menu should know about the page as RenderTab's flags.
    std::uint32_t RenderSection() {
        static int view = PanelView;
        static int shownView = PanelView;
        static float reveal = 1.0f;

        static constexpr const char* kViews[] = {"Panel", "Boost", "History"};
        UiWidgets::PageHeader("Performance", "Stats and smoother play.", kViews, IM_ARRAYSIZE(kViews), &view);

        // A new view fades in; the header picks where it scrolls to.
        if (shownView != view) {
            shownView = view;
            reveal = 0.0f;
        }
        reveal = (std::min)(1.0f, reveal + OverlayMenuTheme::FrameDelta() * 6.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * reveal);
        std::uint32_t result = ProductExtension::Rendered;
        if (view == BoostView) {
            RenderBoostView();
        } else if (view == HistoryView) {
            PerformanceHistoryUi::Render();
            result |= ProductExtension::WidePage;
        } else if (RenderPanelView()) {
            result |= ProductExtension::CloseMenu;
        }
        ImGui::PopStyleVar();
        RenderSetupSheet();
        return result;
    }
} // namespace

namespace PerformanceUi {
    std::uint32_t __cdecl RenderTab(ImGuiContext* context, const int accent, ImGuiMemAllocFunc allocate, ImGuiMemFreeFunc free, void* userData) {
        if (!context) return 0;
        ProductUiSupport::ImGuiHostContext host(context, accent, allocate, free, userData);
        ImGui::PushID("Performance");
        const std::uint32_t result = RenderSection();
        ImGui::PopID();
        return result;
    }

    void __cdecl RenderOverlay(ImGuiContext* context, ImGuiMemAllocFunc allocate, ImGuiMemFreeFunc free, void* userData, bool) {
        if (!context) return;
        ProductUiSupport::ImGuiHostContext host(context, allocate, free, userData);
        RenderPerformanceOverlay();
    }

    void __cdecl DrawGlyph(ImDrawList* draw, const ImVec2 center, const float size, const ImU32 color) {
        if (!draw) return;
        const ImVec2 origin(center.x - size, center.y + size * 0.72f);
        const ImVec2 extent(center.x + size, center.y - size * 0.72f);
        draw->AddLine(origin, ImVec2(extent.x, origin.y), color, 2.0f);
        draw->AddLine(origin, ImVec2(origin.x, extent.y), color, 2.0f);
        const ImVec2 points[] = {
            ImVec2(center.x - size * 0.82f, center.y + size * 0.30f), ImVec2(center.x - size * 0.45f, center.y - size * 0.12f), ImVec2(center.x - size * 0.12f, center.y + size * 0.08f), ImVec2(center.x + size * 0.22f, center.y - size * 0.62f), ImVec2(center.x + size * 0.48f, center.y + size * 0.18f), ImVec2(center.x + size * 0.86f, center.y - size * 0.30f),
        };
        draw->AddPolyline(points, IM_ARRAYSIZE(points), color, 0, 2.0f);
    }
} // namespace PerformanceUi
