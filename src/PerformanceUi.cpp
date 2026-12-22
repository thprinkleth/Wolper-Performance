#include "PerformanceUi.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <iterator>
#include <optional>
#include <span>
#include <string>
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
#include "Features/PerformanceMonitor.h"
#include "Features/PerformanceOverlay.h"
#include "Features/ProcessorHold.h"
#include "Features/SceneOptimizer.h"
#include "Features/ScriptCallCache.h"
#include "Features/ScriptVariables.h"
#include "Features/ServerLookups.h"
#include "Features/SpinLocks.h"
#include "Features/SystemCheck.h"
#include "Features/TypingPopups.h"
#include "Features/UsageChecks.h"
#include "Features/WindowsScheduling.h"
#include "src/Overlay/OverlayBackdrop.h"
#include "src/Overlay/OverlayMenuTheme.h"
#include "src/Overlay/SetupSheet.h"
#include "src/Overlay/UiColor.h"
#include "src/Overlay/UiFeedback.h"
#include "src/Overlay/UiWidgets.h"
#include "src/PerformanceHistoryUi.h"
#include "src/PerformanceState.h"
#include "src/Runtime/ProductUiSupport.h"

namespace {
    namespace Palette = OverlayMenuTheme::Palette;

    // ---- The stats panel -------------------------------------------------

    struct PositionSpot {
        PerformanceProduct::Position position;
        const char* name;
    };

    constexpr PositionSpot kPositionSpots[] = {
        {PerformanceProduct::Position::TopLeft, "Top left"},         {PerformanceProduct::Position::TopMiddle, "Top middle"},   {PerformanceProduct::Position::TopRight, "Top right"},         {PerformanceProduct::Position::LeftMiddle, "Left middle"},
        {PerformanceProduct::Position::RightMiddle, "Right middle"}, {PerformanceProduct::Position::BottomLeft, "Bottom left"}, {PerformanceProduct::Position::BottomMiddle, "Bottom middle"}, {PerformanceProduct::Position::BottomRight, "Bottom right"},
    };

    const char* PositionName() {
        for (const PositionSpot& spot : kPositionSpots) {
            if (spot.position == PerformanceProduct::state.position) return spot.name;
        }
        return "Custom";
    }

    // What the preview shows: the running match, or outside one the numbers of
    // the last saved match.
    PerformanceMonitor::Snapshot PreviewNumbers() {
        PerformanceMonitor::Snapshot shown = PerformanceMonitor::GetSnapshot();
        const std::vector<MatchHistory::Record>& matches = MatchHistory::Matches();
        if (shown.matchActive || matches.empty()) return shown;
        const MatchHistory::Record& last = matches.back();
        shown.currentFps = last.averageFps;
        shown.rollingTenSecondAverageFps = last.averageFps;
        shown.frameTimeMs = last.averageFps > 0.0 ? 1000.0 / last.averageFps : 0.0;
        shown.averageFps = last.averageFps;
        shown.highestFps = last.highestFps;
        shown.onePercentLow = last.onePercentLow;
        shown.pointOnePercentLow = last.pointOnePercentLow;
        shown.worstFrameMs = last.worstFrameMs;
        shown.stabilityPercent = last.stabilityPercent;
        shown.sampledFrames = last.frames;
        shown.hitch33Count = last.hitch33Count;
        shown.hitch50Count = last.hitch50Count;
        shown.hitch100Count = last.hitch100Count;
        shown.currentPingMs = static_cast<int>(std::lround(last.averagePingMs));
        shown.averagePingMs = last.averagePingMs;
        shown.pingJitterMs = last.pingJitterMs;
        shown.p95PingMs = last.p95PingMs;
        shown.matchSeconds = last.matchSeconds;
        return shown;
    }

    // Moves the panel with the pointer that holds its preview. Close to a
    // preset spot it settles there.
    void DragPreview(const ImVec2& screenMinimum, const ImVec2& screenMaximum, const PerformancePanelRect& panel) {
        auto& state = PerformanceProduct::state;
        static ImVec2 grab;
        const ImVec2 size(panel.maximum.x - panel.minimum.x, panel.maximum.y - panel.minimum.y);
        const ImVec2 center((panel.minimum.x + panel.maximum.x) * 0.5f, (panel.minimum.y + panel.maximum.y) * 0.5f);
        ImGui::SetCursorScreenPos(panel.minimum);
        ImGui::InvisibleButton("##panel", ImVec2((std::max)(1.0f, size.x), (std::max)(1.0f, size.y)));
        if (ImGui::IsItemHovered() || ImGui::IsItemActive()) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        if (ImGui::IsItemActivated()) grab = ImVec2(mouse.x - center.x, mouse.y - center.y);
        if (!ImGui::IsItemActive() || !ImGui::IsMouseDragging(ImGuiMouseButton_Left)) return;

        // Pushed past an edge, the panel waits there.
        const ImVec2 half(size.x * 0.5f, size.y * 0.5f);
        const ImVec2 target((std::max)(screenMinimum.x + half.x, (std::min)(mouse.x - grab.x, screenMaximum.x - half.x)), (std::max)(screenMinimum.y + half.y, (std::min)(mouse.y - grab.y, screenMaximum.y - half.y)));
        const ImVec2 screen(screenMaximum.x - screenMinimum.x, screenMaximum.y - screenMinimum.y);
        const float pull = ImGui::GetFontSize();
        for (const PositionSpot& spot : kPositionSpots) {
            const ImVec2 anchor = PerformancePanelAnchor(spot.position);
            const float x = screenMinimum.x + half.x + (screen.x - size.x) * anchor.x;
            const float y = screenMinimum.y + half.y + (screen.y - size.y) * anchor.y;
            if (std::fabs(target.x - x) > pull || std::fabs(target.y - y) > pull) continue;
            state.position = spot.position;
            return;
        }
        state.position = PerformanceProduct::Position::Custom;
        state.customSpot = {std::clamp((target.x - screenMinimum.x) / screen.x, 0.0f, 1.0f), std::clamp((target.y - screenMinimum.y) / screen.y, 0.0f, 1.0f)};
    }

    // The player's screen with the panel on it, to drag, and the preset spots,
    // to click.
    void PanelPreview(const ImVec2& size) {
        auto& state = PerformanceProduct::state;
        constexpr float rounding = OverlayMenuTheme::Metrics::CardRounding;
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const ImVec2 minimum(std::floor(origin.x), std::floor(origin.y));
        const ImVec2 maximum(minimum.x + size.x, minimum.y + size.y);
        ImDrawList* draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(minimum, maximum, ImGui::GetColorU32(Palette::BoxBg), rounding);
        if (UiWidgets::ReadingForSearch()) {
            ImGui::Dummy(size);
            return;
        }
        OverlayBackdrop::DrawGame(draw, minimum, maximum, rounding, ImGui::GetStyle().Alpha);

        if (state.enabled) {
            const PerformancePanelRect panel = RenderPerformancePanelPreview(minimum, maximum, PreviewNumbers());
            DragPreview(minimum, maximum, panel);
        }
        const float fontSize = ImGui::GetFontSize();
        const float reach = std::round(fontSize * 0.8f);
        const float inset = std::round(fontSize * 1.5f);
        ImGui::BeginDisabled(!state.enabled);
        for (const PositionSpot& spot : kPositionSpots) {
            if (state.enabled && state.position == spot.position) continue;
            const ImVec2 anchor = PerformancePanelAnchor(spot.position);
            const ImVec2 center(std::floor(minimum.x + inset + (size.x - inset * 2.0f) * anchor.x), std::floor(minimum.y + inset + (size.y - inset * 2.0f) * anchor.y));
            ImGui::SetCursorScreenPos(ImVec2(center.x - reach, center.y - reach));
            ImGui::PushID(spot.name);
            if (ImGui::InvisibleButton("##spot", ImVec2(reach * 2.0f, reach * 2.0f))) {
                state.position = spot.position;
                UiFeedback::Play(UiFeedback::Sound::Click);
            }
            const bool hovered = ImGui::IsItemHovered();
            if (hovered) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                UiWidgets::Tooltip(spot.name);
            }
            // A dark edge keeps the dot visible on any picture.
            const float radius = hovered ? fontSize * 0.4f : fontSize * 0.3f;
            draw->AddCircleFilled(center, radius + 3.0f, ImGui::GetColorU32(IM_COL32(14, 14, 16, 130)), 24);
            draw->AddCircleFilled(center, radius, ImGui::GetColorU32(IM_COL32(255, 255, 255, hovered ? 255 : 210)), 24);
            ImGui::PopID();
        }
        ImGui::EndDisabled();
        ImGui::SetCursorScreenPos(origin);
        ImGui::Dummy(size);
    }

    void DrawEyeIcon(ImDrawList* draw, const ImVec2 center, const float size, const ImU32 color, int) {
        const ImVec2 left(center.x - size * 1.4f, center.y);
        const ImVec2 right(center.x + size * 1.4f, center.y);
        const float thickness = size * 0.17f;
        draw->AddBezierQuadratic(left, ImVec2(center.x, center.y - size * 1.7f), right, color, thickness, 24);
        draw->AddBezierQuadratic(left, ImVec2(center.x, center.y + size * 1.7f), right, color, thickness, 24);
        draw->AddCircle(center, size * 0.42f, color, 24, thickness);
    }

    // The two layouts: one line, or a card with lines on it.
    void DrawLayoutIcon(ImDrawList* draw, const ImVec2 center, const float size, const ImU32 color, const int layout) {
        const float thickness = size * 0.17f;
        const ImVec2 half = layout == 0 ? ImVec2(size * 1.35f, size * 0.45f) : ImVec2(size * 1.05f, size * 1.05f);
        draw->AddRect(ImVec2(center.x - half.x, center.y - half.y), ImVec2(center.x + half.x, center.y + half.y), color, size * 0.25f, 0, thickness);
        const int lines = layout == 0 ? 1 : 3;
        for (int line = 0; line < lines; ++line) {
            const float y = center.y + (static_cast<float>(line) - static_cast<float>(lines - 1) * 0.5f) * size * 0.55f;
            draw->AddLine(ImVec2(center.x - half.x * 0.58f, y), ImVec2(center.x + half.x * (line == lines - 1 && lines > 1 ? 0.1f : 0.58f), y), color, thickness);
        }
    }

    // An arrow running back round to where it started.
    void DrawResetIcon(ImDrawList* draw, const ImVec2 center, const float size, const ImU32 color, int) {
        constexpr float kStart = 3.9f;
        const float radius = size * 0.95f;
        draw->PathArcTo(center, radius, kStart, kStart + 5.2f, 32);
        draw->PathStroke(color, ImDrawFlags_None, size * 0.17f);
        const ImVec2 tip(center.x + std::cos(kStart) * radius, center.y + std::sin(kStart) * radius);
        const float head = size * 0.62f;
        draw->AddTriangleFilled(ImVec2(tip.x - head * 0.35f, tip.y + head * 0.75f), ImVec2(tip.x - head * 0.45f, tip.y - head * 0.55f), ImVec2(tip.x + head * 0.8f, tip.y + head * 0.45f), color);
    }

    void WritePercent(const float share, char* buffer, const std::size_t size) {
        std::snprintf(buffer, size, "%.0f%%", share * 100.0f);
    }

    void WriteWhole(const float value, char* buffer, const std::size_t size) {
        std::snprintf(buffer, size, "%.0f", value);
    }

    // The interval a refresh amount rounds to.
    int RefreshInterval(const float milliseconds) {
        return static_cast<int>(std::round(milliseconds / 10.0f)) * 10;
    }

    void WriteInterval(const float milliseconds, char* buffer, const std::size_t size) {
        std::snprintf(buffer, size, "%d ms", RefreshInterval(milliseconds));
    }

    // The panel's own settings as dials, `perRow` side by side.
    void PanelDials(const int perRow, const float gap) {
        auto& state = PerformanceProduct::state;
        int index = 0;
        const float left = ImGui::GetCursorPosX();
        // Each child of a row starts at the row's left edge.
        const auto next = [&] {
            if (index % perRow != 0) {
                ImGui::SameLine(0.0f, gap);
            } else if (index > 0) {
                ImGui::SetCursorPos(ImVec2(left, ImGui::GetCursorPosY() + gap));
            }
            ++index;
        };

        next();
        UiWidgets::DialSwitch("Show in game", DrawEyeIcon, 0, &state.enabled);
        ImGui::BeginDisabled(!state.enabled);
        static constexpr UiWidgets::Segment kLayouts[] = {{"One line"}, {"Expanded", nullptr, true, "Adds details and a graph."}};
        int layout = state.layout == PerformanceProduct::Layout::Compact ? 0 : 1;
        next();
        if (UiWidgets::DialChoice("performanceLayout", "Layout", DrawLayoutIcon, kLayouts, IM_ARRAYSIZE(kLayouts), &layout)) state.layout = layout == 0 ? PerformanceProduct::Layout::Compact : PerformanceProduct::Layout::Expanded;
        next();
        UiWidgets::DialAmount("performanceOpacity", "Background", &state.opacity, 0.35f, 1.0f, WritePercent, "How solid the panel's background is.");
        float targetFps = static_cast<float>(state.targetFps);
        next();
        if (UiWidgets::DialAmount("performanceTargetFps", "Target FPS", &targetFps, 30.0f, 360.0f, WriteWhole, "Used for stability calculation.")) state.targetFps = static_cast<int>(std::round(targetFps));
        // The dial keeps the pointer's own amount while it turns, and the
        // setting the step it rounds to.
        static float interval = 0.0f;
        if (RefreshInterval(interval) != state.updateIntervalMs) interval = static_cast<float>(state.updateIntervalMs);
        next();
        if (UiWidgets::DialAmount("performanceUpdateInterval", "Refresh every", &interval, 50.0f, 1000.0f, WriteInterval)) state.updateIntervalMs = RefreshInterval(interval);
        next();
        if (UiWidgets::DialButton("Reset stats", DrawResetIcon, 0, "Resets the averages, lows, and peaks of this match.", PerformanceMonitor::GetSnapshot().matchActive)) PerformanceMonitor::RestartMatchStatistics();
        ImGui::EndDisabled();
    }

    // A readout that only the expanded panel shows greys out on the one-line
    // panel.
    void ExpandedReadout(const char* label, bool* value, const char* help) {
        ImGui::BeginDisabled(PerformanceProduct::state.layout == PerformanceProduct::Layout::Compact);
        UiWidgets::RingSwitch(label, value, help);
        ImGui::EndDisabled();
    }

    void PanelReadouts() {
        auto& state = PerformanceProduct::state;
        UiWidgets::BeginColumns("readouts", 4, ImGui::GetFontSize() * 11.0f);
        // Each column is its own child window, so the disabled scope cannot
        // span the column break.
        const auto column = [&](void (*draw)(PerformanceProduct::State&)) {
            ImGui::BeginDisabled(!state.enabled);
            draw(state);
            ImGui::EndDisabled();
        };
        column([](PerformanceProduct::State& state) {
            UiWidgets::BeginRings("Frame rate");
            UiWidgets::RingSwitch("FPS", &state.showFps);
            UiWidgets::RingSwitch("10-second average", &state.showRollingTenSecondAverageFps);
            UiWidgets::RingSwitch("Match average", &state.showAverageFps);
            UiWidgets::RingSwitch("Highest FPS", &state.showHighestFps);
            UiWidgets::RingSwitch("1% low", &state.showOnePercentLow);
            UiWidgets::RingSwitch("0.1% low", &state.showPointOnePercentLow);
            UiWidgets::EndRings();
        });
        UiWidgets::NextColumn();
        column([](PerformanceProduct::State& state) {
            UiWidgets::BeginRings("Frame times");
            UiWidgets::RingSwitch("Frame time", &state.showFrameTime);
            UiWidgets::RingSwitch("GPU time", &state.showGpuTime, "Time the graphics card spends drawing each frame. DirectX 11 only.");
            UiWidgets::RingSwitch("Game thread time", &state.showGameTime, "Time the game spends updating each frame on the CPU.");
            UiWidgets::RingSwitch("Worst frame", &state.showWorstFrame);
            UiWidgets::RingSwitch("Hitches", &state.showHitches, "Frames slower than 33 ms.");
            UiWidgets::RingSwitch("Stability", &state.showStability, "Share of frames at the target or above.");
            ExpandedReadout("Graph", &state.showGraph, "Graph of the last 12 seconds.");
            UiWidgets::EndRings();
        });
        UiWidgets::NextColumn();
        column([](PerformanceProduct::State& state) {
            UiWidgets::BeginRings("Match");
            UiWidgets::RingSwitch("Ping", &state.showPing);
            ExpandedReadout("Ping details", &state.showPingStats, "Average, jitter, and worst.");
            UiWidgets::RingSwitch("Match time", &state.showMatchTime);
            UiWidgets::EndRings();
        });
        UiWidgets::NextColumn();
        column([](PerformanceProduct::State& state) {
            UiWidgets::BeginRings("System");
            UiWidgets::RingSwitch("CPU usage", &state.showCpu);
            UiWidgets::RingSwitch("Memory", &state.showMemory);
            UiWidgets::RingSwitch("Video memory", &state.showVram);
            ExpandedReadout("Graphics card", &state.showGpu, nullptr);
            ExpandedReadout("Display", &state.showDisplay, "Resolution and refresh rate.");
            UiWidgets::EndRings();
        });
        UiWidgets::EndColumns();
    }

    // The panel on the player's screen with its settings beside it, and under
    // them what it shows. Returns true when the menu should close for a panel
    // move.
    bool RenderPanelView() {
        const float fontSize = ImGui::GetFontSize();
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        const ImVec2 dial = UiWidgets::DialSize();
        const float width = ImGui::GetContentRegionAvail().x;
        const float gap = std::round(fontSize * 2.4f);
        const float dialGap = std::round(fontSize * 1.1f);
        const float shape = std::clamp(display.x / (std::max)(display.y, 1.0f), 1.2f, 2.4f);
        // The preview is as large as the page's height allows beside at least
        // two dials.
        const float narrowDials = dial.x * 2.0f + dialGap;
        const float previewWidth = std::floor((std::min)(width - gap - narrowDials, fontSize * 23.5f * shape));
        const ImVec2 preview(previewWidth, std::floor(previewWidth / shape));
        const float beside = width - previewWidth - gap;
        const int perRow = beside >= dial.x * 3.0f + dialGap * 2.0f ? 3 : 2;
        const int rows = 6 / perRow;
        const ImVec2 dials(dial.x * static_cast<float>(perRow) + dialGap * static_cast<float>(perRow - 1), (dial.y + dialGap) * static_cast<float>(rows) - dialGap + ImGui::GetStyle().ItemSpacing.y * static_cast<float>(rows - 1));

        const ImVec2 origin = ImGui::GetCursorPos();
        PanelPreview(preview);
        const ImVec2 line = ImGui::GetCursorScreenPos();
        ImFont* strong = OverlayMenuTheme::StrongFont();
        ImGui::SetCursorScreenPos(ImVec2(line.x + strong->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, PositionName()).x + std::round(fontSize * 0.8f), line.y));
        ImGui::BeginDisabled(!PerformanceProduct::state.enabled);
        const bool move = UiWidgets::SmallButton("Drag on the whole screen");
        const float nameY = std::floor(line.y + (ImGui::GetItemRectSize().y - fontSize) * 0.5f) - 1.0f;
        ImGui::GetWindowDrawList()->AddText(strong, fontSize, ImVec2(line.x, nameY), ImGui::GetColorU32(Palette::Text), PositionName());
        ImGui::EndDisabled();
        const float below = ImGui::GetCursorPosY();

        ImGui::SetCursorPos(ImVec2(origin.x + preview.x + gap + std::floor((beside - dials.x) * 0.5f), origin.y + std::floor((std::max)(0.0f, (preview.y - dials.y) * 0.5f))));
        PanelDials(perRow, dialGap);
        ImGui::SetCursorPos(ImVec2(origin.x, (std::max)(below, ImGui::GetCursorPosY()) + std::round(fontSize * 0.5f)));
        PanelReadouts();
        if (move) BeginPerformancePanelMove();
        return move;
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
        int logicalCores = 12;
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
            if (cores > 0) {
                result.physicalCores = cores;
                result.logicalCores = static_cast<int>(sets.size());
            }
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
        const int percent = g_estimate.EstimatedPercent(share);
        if (percent <= 0) return HintNote(buffer, text, UiWidgets::Tone::Neutral, "Minimal FPS impact on your system");
        char note[48];
        std::snprintf(note, sizeof(note), "Est. +%d%% FPS on your system", percent);
        return HintNote(buffer, text, UiWidgets::Tone::Success, note);
    }

    const char* ShortFpsNote(char (&buffer)[192], const char* text, const float share) {
        const int percent = g_estimate.EstimatedPercent(share);
        if (percent <= 0) return UiWidgets::FormatTooltipNote(buffer, sizeof(buffer), text, UiWidgets::Tone::Neutral, "Minimal FPS impact");
        char note[32];
        std::snprintf(note, sizeof(note), "Est. +%d%% FPS", percent);
        return UiWidgets::FormatTooltipNote(buffer, sizeof(buffer), text, UiWidgets::Tone::Success, note);
    }

    // What a set of options is estimated to add, as a dial shows it: the
    // number, and how far the arc around it goes. Maximum's nearly fills it.
    struct ProfileEstimate {
        char text[24] = "";
        float amount = 0.0f;
        int percent = 0;
    };

    ProfileEstimate EstimateProfile(const PerformanceProduct::BoostSettings& boost) {
        constexpr float kMaximumAmount = 0.9f;
        const int most = g_estimate.EstimatedPercent(g_estimate.CombinedShare(PerformanceProduct::BoostPreset(PerformanceProduct::BoostProfile::Maximum)));
        ProfileEstimate estimate;
        estimate.percent = g_estimate.EstimatedPercent(g_estimate.CombinedShare(boost));
        estimate.amount = most > 0 ? kMaximumAmount * static_cast<float>(estimate.percent) / static_cast<float>(most) : 0.0f;
        std::snprintf(estimate.text, sizeof(estimate.text), estimate.percent > 0 ? "+%d%%\nFPS" : "%d%%\nFPS", estimate.percent);
        return estimate;
    }

    // What the option being drawn is doing in the running game, until the next
    // one asks for its own.
    struct LiveStatus {
        char text[112] = "";
        char detail[112] = "";
        UiWidgets::RingStatus ring;
    };
    LiveStatus g_status;

    void SetStatus(const UiWidgets::Tone tone, const char* text, const char* detail = nullptr, const bool pulse = false) {
        std::snprintf(g_status.text, sizeof(g_status.text), "%s", text);
        std::snprintf(g_status.detail, sizeof(g_status.detail), "%s", detail ? detail : "");
        g_status.ring = {tone, g_status.text, g_status.detail, pulse};
    }

    using StatusFn = void (*)();

    // Null for an option that is off or has nothing to say.
    const UiWidgets::RingStatus* StatusOf(const bool on, const StatusFn status) {
        g_status.ring = {};
        if (on && status) status();
        return g_status.ring.text ? &g_status.ring : nullptr;
    }

    // Changing any option leaves its profile for Custom, which starts from
    // what the profile had.
    void UseCustomProfile() {
        PerformanceProduct::state.boostProfile = PerformanceProduct::BoostProfile::Custom;
    }

    void Option(const char* label, bool* value, const char* help = nullptr, const StatusFn status = nullptr) {
        if (UiWidgets::RingSwitch(label, value, help, StatusOf(*value, status))) UseCustomProfile();
    }

    // One of a few values of an option; `none` of them is the game's own.
    template<typename Value>
    void ChoiceOption(const char* strId, const char* label, Value* value, const Value none, const UiWidgets::Segment* choices, const int count, const char* help = nullptr, const StatusFn status = nullptr) {
        int selected = static_cast<int>(*value);
        if (!UiWidgets::RingChoice(strId, label, choices, count, &selected, help, StatusOf(*value != none, status))) return;
        *value = static_cast<Value>(selected);
        UseCustomProfile();
    }

    void RateOption(const char* strId, const char* label, PerformanceProduct::UpdateRate* rate, const char* help, const float fullShare, const StatusFn status) {
        char monitorText[80];
        char halfText[80];
        char quarterText[80];
        std::snprintf(monitorText, sizeof(monitorText), "Updates %g times a second to match your monitor.", RateUpdates(PerformanceProduct::UpdateRate::Monitor));
        std::snprintf(halfText, sizeof(halfText), "Updates %g times a second (half your refresh rate).", RateUpdates(PerformanceProduct::UpdateRate::Half));
        std::snprintf(quarterText, sizeof(quarterText), "Updates %g times a second (a quarter of your refresh rate).", RateUpdates(PerformanceProduct::UpdateRate::Quarter));
        char monitor[192];
        char half[192];
        char quarter[192];
        const UiWidgets::Segment choices[] = {
            {"Instant", nullptr, true, "Updates every frame."},
            {"Monitor", nullptr, true, ShortFpsNote(monitor, monitorText, g_estimate.RateShare(PerformanceProduct::UpdateRate::Monitor, fullShare))},
            {"Half", nullptr, true, ShortFpsNote(half, halfText, g_estimate.RateShare(PerformanceProduct::UpdateRate::Half, fullShare))},
            {"Quarter", nullptr, true, ShortFpsNote(quarter, quarterText, g_estimate.RateShare(PerformanceProduct::UpdateRate::Quarter, fullShare))},
        };
        const PerformanceProduct::UpdateRate estimated = *rate == PerformanceProduct::UpdateRate::EveryFrame ? PerformanceProduct::UpdateRate::Half : *rate;
        char hint[256];
        ChoiceOption(strId, label, rate, PerformanceProduct::UpdateRate::EveryFrame, choices, IM_ARRAYSIZE(choices), HintFps(hint, help, g_estimate.RateShare(estimated, fullShare)), status);
    }

    // The live status of each feature, for its option's ring.
    void DedicatedCoreStatus() {
        const auto& boost = PerformanceProduct::state.boost;
        const int picked = boost.dedicatedCpu;
        char text[64];
        switch (DedicatedCore::CurrentStatus()) {
            case DedicatedCore::Status::Off:
            case DedicatedCore::Status::Choosing:
                if (picked >= 0) std::snprintf(text, sizeof(text), "Moving the game to CPU %d", picked);
                SetStatus(UiWidgets::Tone::Neutral, picked >= 0 ? text : "Finding the quietest core", nullptr, true);
                break;
            case DedicatedCore::Status::Active:
                std::snprintf(text, sizeof(text), "The game runs on CPU %d", DedicatedCore::ReservedCpu());
                SetStatus(UiWidgets::Tone::Success, text, picked >= 0 ? "You picked this CPU." : nullptr);
                break;
            case DedicatedCore::Status::Failed: {
                const bool outsideCache = picked >= 0 && boost.cacheCores && CpuMonitor::ExtraCacheCores() > 0 && !CpuMonitor::HasExtraCache(picked);
                if (picked >= 0) std::snprintf(text, sizeof(text), outsideCache ? "CPU %d has no extra cache. Pick one tagged Extra cache." : "CPU %d is not available on this PC.", picked);
                SetStatus(UiWidgets::Tone::Warning, "No core reserved", picked >= 0 ? text : "This PC has no spare core, or Windows refused the change.");
                break;
            }
        }
    }

    void CacheCoresStatus() {
        const int cores = CpuMonitor::ExtraCacheCores();
        if (DedicatedCore::CurrentStatus() != DedicatedCore::Status::Active || cores == 0) return;
        if (!DedicatedCore::OnCacheCores()) {
            SetStatus(UiWidgets::Tone::Warning, "The game cannot reach the cores with extra cache", "Another program limits which CPUs the game may use.");
            return;
        }
        char text[64];
        std::snprintf(text, sizeof(text), "The game stays on the %d cores with extra cache", cores);
        SetStatus(UiWidgets::Tone::Success, text);
    }

    void RenderCoreStatus() {
        char text[48];
        switch (DedicatedCore::RenderStatus()) {
            case DedicatedCore::Status::Off:
                break;
            case DedicatedCore::Status::Choosing:
                SetStatus(UiWidgets::Tone::Neutral, "Moving graphics to a core of their own", nullptr, true);
                break;
            case DedicatedCore::Status::Active:
                std::snprintf(text, sizeof(text), "Graphics run on CPU %d", DedicatedCore::RenderCpu());
                SetStatus(UiWidgets::Tone::Success, text);
                break;
            case DedicatedCore::Status::Failed:
                SetStatus(UiWidgets::Tone::Warning, "No second core reserved", PerformanceProduct::state.boost.dedicatedRenderCpu >= 0 ? "Pick a CPU on a different core than the game." : "This PC has no spare core, or Windows refused the change.");
                break;
        }
    }

    void OtherProgramsStatus() {
        if (DedicatedCore::CurrentStatus() != DedicatedCore::Status::Active) return;
        if (!CoreClearing::Supported()) {
            SetStatus(UiWidgets::Tone::Warning, "Moving other programs is not supported on this system");
            return;
        }
        const int moved = CoreClearing::MovedPrograms();
        if (moved < 0) {
            SetStatus(UiWidgets::Tone::Neutral, "Moving other programs", nullptr, true);
            return;
        }
        char text[48];
        std::snprintf(text, sizeof(text), DedicatedCore::OnCacheCores() ? "%d programs moved to the other cores" : "%d programs moved away", moved);
        SetStatus(UiWidgets::Tone::Success, text);
    }

    void HudRefreshStatus() {
        const auto refresh = PerformanceProduct::state.boost.hudRefresh;
        if (refresh == PerformanceProduct::UpdateRate::EveryFrame) return;
        char detail[32];
        switch (HudRefreshLimiter::CurrentStatus()) {
            case HudRefreshLimiter::Status::Waiting:
                SetStatus(UiWidgets::Tone::Neutral, "HUD updates less often", "Starts in a match.");
                break;
            case HudRefreshLimiter::Status::Active:
                SetStatus(UiWidgets::Tone::Success, "HUD updates less often", RateDetail(refresh, detail, sizeof(detail)));
                break;
            case HudRefreshLimiter::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "HUD refresh rate is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void HudCaptureStatus() {
        switch (HudCapture::CurrentStatus()) {
            case HudCapture::Status::Active:
                SetStatus(UiWidgets::Tone::Success, "The HUD is redrawn only when it changes");
                break;
            case HudCapture::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Skipping unchanged HUD frames is not supported by this game version");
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
                SetStatus(UiWidgets::Tone::Neutral, "The HUD is redrawn once per screen refresh", "Starts in a match.");
                break;
            case HudCapture::Status::Active:
                std::snprintf(detail, sizeof(detail), "%u times a second.", DisplayRate::Hertz());
                SetStatus(UiWidgets::Tone::Success, "The HUD is redrawn once per screen refresh", detail);
                break;
            case HudCapture::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Redrawing the HUD once per screen refresh is not supported by this game version");
                break;
        }
    }

    void HudCacheStatus() {
        char detail[48];
        switch (HudCache::CurrentStatus()) {
            case HudCache::Status::Waiting:
                SetStatus(UiWidgets::Tone::Neutral, "The HUD picture is reused", "Starts in a match.");
                break;
            case HudCache::Status::Active:
                std::snprintf(detail, sizeof(detail), "On %d%% of frames.", HudCache::ReusedPercent());
                SetStatus(UiWidgets::Tone::Success, "The HUD picture is reused", detail);
                break;
            case HudCache::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Reusing the HUD picture is not supported with this game version or other mods");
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
                SetStatus(UiWidgets::Tone::Neutral, "Other characters animate less often", "Starts in a match.");
                break;
            case AnimationLimiter::Status::Active:
                SetStatus(UiWidgets::Tone::Success, "Other characters animate less often", RateDetail(rate, detail, sizeof(detail)));
                break;
            case AnimationLimiter::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Animation rate is not supported by this game version");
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
                SetStatus(UiWidgets::Tone::Neutral, "Lighting on other characters updates less often", "Starts in a match.");
                break;
            case LightingLimiter::Status::Active:
                SetStatus(UiWidgets::Tone::Success, "Lighting on other characters updates less often", RateDetail(rate, detail, sizeof(detail)));
                break;
            case LightingLimiter::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Lighting rate is not supported by this game version");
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
            SetStatus(UiWidgets::Tone::Warning, "Slowing things out of sight is not fully supported by this game version");
        } else if (AnimationLimiter::CurrentStatus() == AnimationLimiter::Status::Waiting) {
            SetStatus(UiWidgets::Tone::Neutral, "Things out of sight update less often", "Starts in a match.");
        } else {
            SetStatus(UiWidgets::Tone::Success, "Things out of sight update less often", "30 times a second");
        }
    }

    void HiddenBodyStatus() {
        if (!PerformanceProduct::state.boost.ownHiddenBody) return;
        char detail[32];
        switch (AnimationLimiter::CurrentStatus()) {
            case AnimationLimiter::Status::Waiting:
                SetStatus(UiWidgets::Tone::Neutral, "Your hidden body animates less often", "Starts in a match.");
                break;
            case AnimationLimiter::Status::Active:
                std::snprintf(detail, sizeof(detail), "%g times a second", PerformanceProduct::HiddenBodyUpdatesPerSecond(DisplayRate::Hertz()));
                SetStatus(UiWidgets::Tone::Success, "Your hidden body animates less often", detail);
                break;
            case AnimationLimiter::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Slowing your hidden body is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void AmbientMapEffectsStatus() {
        if (!PerformanceProduct::state.boost.ambientMapEffects) return;
        switch (EffectsLimiter::CurrentStatus()) {
            case EffectsLimiter::Status::Waiting:
                SetStatus(UiWidgets::Tone::Neutral, "Decorative map effects update less often", "Starts in a match.");
                break;
            case EffectsLimiter::Status::Active:
                SetStatus(UiWidgets::Tone::Success, "Decorative map effects update less often", "15 times a second");
                break;
            case EffectsLimiter::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Slowing map effects is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void ClutterStatus() {
        if (!PerformanceProduct::state.boost.stripVisualClutter) return;
        switch (SceneOptimizer::ClutterStatus()) {
            case SceneOptimizer::Status::Active:
                SetStatus(UiWidgets::Tone::Success, "Camera effects and extra shadows are turned off");
                break;
            case SceneOptimizer::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Stripping visual clutter is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void DepthPrePassStatus() {
        if (!PerformanceProduct::state.boost.skipDepthPrePass) return;
        switch (SceneOptimizer::DepthPrePassStatus()) {
            case SceneOptimizer::Status::Active:
                SetStatus(UiWidgets::Tone::Success, "Opaque objects are submitted once per frame", "Depth pre-pass skipped.");
                break;
            case SceneOptimizer::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Skipping the depth pre-pass is not supported by this game version");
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
                SetStatus(UiWidgets::Tone::Neutral, text, "Starts in a match.");
                break;
            case GarbageCollection::Status::Active:
                SetStatus(UiWidgets::Tone::Success, text);
                break;
            case GarbageCollection::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Memory clean-up timing is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void CleanupWalkStatus() {
        switch (CleanupWalk::CurrentStatus()) {
            case CleanupWalk::Status::Active:
                SetStatus(UiWidgets::Tone::Success, "Memory clean-ups share their work between idle processor cores");
                break;
            case CleanupWalk::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Shorter clean-up pauses are not supported by this game version");
                break;
            default:
                break;
        }
    }

    void DecalWalkStatus() {
        switch (DecalWalk::CurrentStatus()) {
            case DecalWalk::Status::Active:
                SetStatus(UiWidgets::Tone::Success, "Bullet marks and other decals are fitted to surfaces faster");
                break;
            case DecalWalk::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Faster decals are not supported by this game version");
                break;
            default:
                break;
        }
    }

    void AllocatorStatus() {
        switch (GameAllocator::CurrentStatus()) {
            case GameAllocator::Status::Active:
                SetStatus(UiWidgets::Tone::Success, "The game's memory requests are served faster");
                break;
            case GameAllocator::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Faster memory requests are not supported by this game version");
                break;
            default:
                break;
        }
    }

    void TextureMemoryStatus() {
        switch (SceneOptimizer::TextureMemoryStatus()) {
            case SceneOptimizer::TextureStatus::Active:
                SetStatus(UiWidgets::Tone::Success, "Textures stay loaded at full detail");
                break;
            case SceneOptimizer::TextureStatus::TooLittleMemory:
                SetStatus(UiWidgets::Tone::Warning, "Keeping textures loaded needs a graphics card with 4 GB of memory");
                break;
            case SceneOptimizer::TextureStatus::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Keeping textures loaded is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void FullSpeedStatus() {
        if (!PerformanceProduct::state.boost.fullSpeedInBackground) return;
        if (WindowsScheduling::FullSpeedFailed()) {
            SetStatus(UiWidgets::Tone::Warning, "Full speed in the background is not supported by this CPU");
        } else {
            SetStatus(UiWidgets::Tone::Success, "Full speed while the game is in the background");
        }
    }

    void GameSchedulingStatus() {
        if (!PerformanceProduct::state.boost.gameScheduling) return;
        if (WindowsScheduling::GameSchedulingFailed()) {
            SetStatus(UiWidgets::Tone::Warning, "Priority game scheduling could not be turned on");
        } else if (WindowsScheduling::GameSchedulingActive()) {
            SetStatus(UiWidgets::Tone::Success, "Windows protects the game and graphics threads from background interruptions");
        }
    }

    void ProcessorHoldStatus() {
        switch (ProcessorHold::CurrentStatus()) {
            case ProcessorHold::Status::Active:
                SetStatus(UiWidgets::Tone::Success, "The game and graphics threads no longer step aside for other programs");
                break;
            case ProcessorHold::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Hold the CPU could not be turned on");
                break;
            default:
                break;
        }
    }

    void UsageChecksStatus() {
        switch (UsageChecks::CurrentStatus()) {
            case UsageChecks::Status::Active:
                SetStatus(UiWidgets::Tone::Success, "The game's usage checks run in the background");
                break;
            case UsageChecks::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Background usage checks could not be turned on");
                break;
            default:
                break;
        }
    }

    void TypingPopupsStatus() {
        switch (TypingPopups::CurrentStatus()) {
            case TypingPopups::Status::Active:
                SetStatus(UiWidgets::Tone::Success, "The game checks for typing pop-ups less often");
                break;
            case TypingPopups::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Fewer typing pop-up checks is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void MouseMessagesStatus() {
        switch (MouseMessages::CurrentStatus()) {
            case MouseMessages::Status::Waiting:
                SetStatus(UiWidgets::Tone::Neutral, "The game takes fewer mouse messages", "Starts while you aim.");
                break;
            case MouseMessages::Status::Active:
                SetStatus(UiWidgets::Tone::Success, "The game takes fewer mouse messages");
                break;
            case MouseMessages::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Fewer mouse messages could not be turned on");
                break;
            default:
                break;
        }
    }

    void BackgroundUpdatesStatus() {
        switch (BackgroundUpdates::CurrentStatus()) {
            case BackgroundUpdates::Status::Waiting:
                SetStatus(UiWidgets::Tone::Neutral, "Background work updates less often", "Starts in a match.");
                break;
            case BackgroundUpdates::Status::Active:
                SetStatus(UiWidgets::Tone::Success, "Background work updates less often");
                break;
            case BackgroundUpdates::Status::Partial:
                SetStatus(UiWidgets::Tone::Warning, "Some background updates are not supported by this game version");
                break;
            case BackgroundUpdates::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Fewer background updates is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void HelperJobsStatus() {
        switch (HelperJobs::CurrentStatus()) {
            case HelperJobs::Status::Active:
                SetStatus(UiWidgets::Tone::Success, "Helper threads get fewer, bigger jobs");
                break;
            case HelperJobs::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Fewer helper-thread jobs is not supported by this game version");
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
                SetStatus(UiWidgets::Tone::Success, "Script calls skip repeated function searches", detail[0] ? detail : nullptr);
                break;
            }
            case ScriptCallCache::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Faster script calls is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void ScriptVariablesStatus() {
        switch (ScriptVariables::CurrentStatus()) {
            case ScriptVariables::Status::Active:
                SetStatus(UiWidgets::Tone::Success, "Script variables copy plain values directly");
                break;
            case ScriptVariables::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Faster script variables is not supported by this game version");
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
                    SetStatus(UiWidgets::Tone::Neutral, "Controllers stay connected between frames", "Starts when a controller is plugged in.");
                    break;
                }
                char detail[48];
                std::snprintf(detail, sizeof(detail), "%d controller%s.", kept, kept == 1 ? "" : "s");
                SetStatus(UiWidgets::Tone::Success, "Controllers stay connected between frames", detail);
                break;
            }
            case ControllerPolling::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Faster controller polling is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void ServerLookupsStatus() {
        switch (ServerLookups::CurrentStatus()) {
            case ServerLookups::Status::Active:
                SetStatus(UiWidgets::Tone::Success, "Server lookups are paused in matches and run every 10 minutes outside them");
                break;
            case ServerLookups::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Fewer server lookups is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void GpuSyncStatus() {
        switch (GpuSync::CurrentStatus()) {
            case GpuSync::Status::Active:
                SetStatus(UiWidgets::Tone::Success, "Graphics sync waits without repeated flushes");
                break;
            case GpuSync::Status::Partial:
                SetStatus(UiWidgets::Tone::Warning, "Part of faster graphics sync is not supported by this game version");
                break;
            case GpuSync::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Faster graphics sync is not supported by this game version");
                break;
            default:
                break;
        }
    }

    void D3d11StateCacheStatus() {
        switch (D3D11StateCache::CurrentStatus()) {
            case D3D11StateCache::Status::Active:
                SetStatus(UiWidgets::Tone::Success, "DirectX 11 state lookups and bindings are cached");
                break;
            case D3D11StateCache::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "DirectX 11 state cache is unavailable", "DirectX 11 only.");
                break;
            default:
                break;
        }
    }

    void SpinLocksStatus() {
        switch (SpinLocks::CurrentStatus()) {
            case SpinLocks::Status::Active:
                SetStatus(UiWidgets::Tone::Success, "Thread locks spin briefly instead of sleeping right away");
                break;
            case SpinLocks::Status::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Faster thread locks is not supported on this system");
                break;
            default:
                break;
        }
    }

    void RenderHandOffStatus() {
        if (!PerformanceProduct::state.boost.renderHandOff || !EngineOptions::LookupDone()) return;
        if (EngineOptions::RenderHandOffActive()) {
            SetStatus(UiWidgets::Tone::Success, "The render thread picks up new work without being woken for it");
        } else if (!EngineOptions::HasRenderHandOff()) {
            SetStatus(UiWidgets::Tone::Warning, "Faster render hand-off is not supported by this game version");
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
                SetStatus(UiWidgets::Tone::Success, "Frames pace before reading input", detail[0] ? detail : nullptr);
                break;
            }
            case FrameLimiter::LowLatencyStatus::Unsupported:
                SetStatus(UiWidgets::Tone::Warning, "Low latency mode is not supported by this game version");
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

    // The profiles side by side, each with what it is estimated to add.
    void ProfileDials() {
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
            {"maximum", "Maximum", "Pushes every safe FPS tweak, including simpler effects, while the HUD and animation stay smooth. Switch to Recommended if it ever feels unstable.", PerformanceProduct::BoostProfile::Maximum, 3},
            {"custom", "Custom", "Your own mix. Changing any option below starts it from the profile you are on.", PerformanceProduct::BoostProfile::Custom, -1},
        };
        constexpr int kCount = IM_ARRAYSIZE(kProfiles);
        auto& state = PerformanceProduct::state;
        const float gap = std::round(ImGui::GetFontSize() * 1.2f);
        UiWidgets::CenterDials(kCount, gap);
        for (int index = 0; index < kCount; ++index) {
            const ProfileChoice& choice = kProfiles[index];
            if (index > 0) ImGui::SameLine(0.0f, gap);
            const bool selected = state.boostProfile == choice.profile;
            // Custom has options to estimate only while it is on.
            const bool custom = choice.profile == PerformanceProduct::BoostProfile::Custom;
            const bool estimated = !custom || selected;
            const ProfileEstimate estimate = estimated ? EstimateProfile(custom ? state.boost : PerformanceProduct::BoostPreset(choice.profile)) : ProfileEstimate{};
            UiWidgets::DialContent content;
            content.text = estimated ? estimate.text : nullptr;
            content.amount = estimate.amount;
            content.icon = DrawProfileIcon;
            content.iconValue = choice.iconLevel;
            char hint[256];
            const char* description = choice.description;
            if (description && estimate.percent > 0) description = HintNote(hint, description, UiWidgets::Tone::Success, "Estimated for your PC");
            if (!UiWidgets::DialOption(choice.id, choice.title, content, description, selected)) continue;
            state.boostProfile = choice.profile;
            if (!custom) state.boost = PerformanceProduct::BoostPreset(choice.profile);
        }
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
        const char* id = nullptr;
        const char* title = nullptr;
        // Under the title, for a choice without an estimate.
        const char* detail = nullptr;
        int value = 0;
        int iconLevel = 0;
        std::optional<ProfileEstimate> estimate;
    };

    // One row of dials. Returns the newly picked value, or -1.
    int SetupChoiceRow(const char* title, const SetupChoice* choices, const int count, const int selected, const UiWidgets::TileIconFn icon) {
        UiWidgets::SubHeader(title);
        ImGui::Dummy(ImVec2(0.0f, 4.0f));
        const float gap = std::round(ImGui::GetFontSize() * 0.4f);
        UiWidgets::CenterDials(count, gap);
        int picked = -1;
        for (int index = 0; index < count; ++index) {
            const SetupChoice& choice = choices[index];
            if (index > 0) ImGui::SameLine(0.0f, gap);
            UiWidgets::DialContent content;
            content.text = choice.estimate ? choice.estimate->text : nullptr;
            content.amount = choice.estimate ? choice.estimate->amount : 0.0f;
            content.icon = icon;
            content.iconValue = choice.iconLevel;
            content.detail = choice.detail;
            if (UiWidgets::DialOption(choice.id, choice.title, content, nullptr, choice.value == selected)) picked = choice.value;
        }
        ImGui::Dummy(ImVec2(0.0f, std::round(ImGui::GetFontSize() * 0.6f)));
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
        int boostCount = 0;
        for (const BoostOffer& offer : kBoostOffers) {
            if (!offer.always && offer.choice.value != static_cast<int>(start->profile)) continue;
            boostChoices[boostCount] = offer.choice;
            boostChoices[boostCount++].estimate = EstimateProfile(offer.boost);
        }
        const int pickedBoost = SetupChoiceRow("Boost", boostChoices, boostCount, static_cast<int>(state.boostProfile), DrawProfileIcon);
        if (pickedBoost >= 0) {
            state.boostProfile = static_cast<BoostProfile>(pickedBoost);
            state.boost = state.boostProfile == BoostProfile::Custom ? customBoost : PerformanceProduct::BoostPreset(state.boostProfile);
        }

        static const SetupChoice kStatsChoices[] = {
            {"statsOff", "Off", nullptr, StatsOff, 0},
            {"statsSimple", "Simple", "FPS and ping", StatsSimple, 1},
            {"statsDetailed", "Detailed", "Lows, graph, network", StatsDetailed, 2},
            {"statsCustom", "Your panel", nullptr, StatsCustom, -1},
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

    // Options that depend on the one above them stand further in and grey out
    // while it is off.
    void BeginDependent(const bool available) {
        ImGui::Indent(UiWidgets::RingIndent());
        ImGui::BeginDisabled(!available);
    }

    void EndDependent() {
        ImGui::EndDisabled();
        ImGui::Unindent(UiWidgets::RingIndent());
    }

    // An option this PC or game cannot have, which reads off.
    void UnavailableOption(const char* label, const char* why) {
        bool off = false;
        ImGui::BeginDisabled();
        UiWidgets::RingSwitch(label, &off, why);
        ImGui::EndDisabled();
    }

    // A switch the engine has a default for, which counts until the player
    // sets it.
    void EngineSwitchOption(const char* label, PerformanceProduct::EngineSwitch* setting, const bool on, const char* help) {
        bool value = on;
        if (!UiWidgets::RingSwitch(label, &value, help)) return;
        *setting = value ? PerformanceProduct::EngineSwitch::On : PerformanceProduct::EngineSwitch::Off;
        UseCustomProfile();
    }

    void WriteAwakeTime(const float milliseconds, char* buffer, const std::size_t size) {
        std::snprintf(buffer, size, "%.2f ms", milliseconds);
    }

    // Engine options the game version lacks, or that are still being looked
    // for, are left out.
    void EngineOptionRings() {
        auto& boost = PerformanceProduct::state.boost;
        char help[256];
        UiWidgets::BeginRings("Engine");
        Option("Fewer background updates", &boost.fewerBackgroundUpdates, HintFps(help, "Slows background systems like sound positions, streaming, overlays, voice, and RGB sync during matches.", g_estimate.BackgroundUpdatesShare()), BackgroundUpdatesStatus);
        Option("Fewer helper-thread jobs", &boost.fewerHelperJobs, HintFps(help, "Batches animation and effect work into fewer jobs to cut thread wake-up overhead.", g_estimate.HelperJobsShare()), HelperJobsStatus);
        Option("Faster script calls", &boost.scriptCallCache, HintFps(help, "Speeds up the game's own logic with zero visual changes.", g_estimate.ScriptCallCacheShare()), ScriptCallCacheStatus);
        Option("Faster script variables", &boost.scriptVariables, HintFps(help, "Speeds up how the game's own logic reads its values, with zero visual changes.", g_estimate.ScriptVariablesShare()), ScriptVariablesStatus);
        Option("Faster controller polling", &boost.fasterControllerPolling, nullptr, ControllerPollingStatus);
        Option("Fewer server lookups", &boost.fewerServerLookups, HintNote(help, "Pauses server discovery checks during matches so they stop freezing your game.", UiWidgets::Tone::Info, "Prevents ~500 ms freezes"), ServerLookupsStatus);
        Option("Faster graphics sync", &boost.fasterGpuSync, HintFps(help, "Stops the render thread from spamming GPU flushes while waiting for frame sync.", g_estimate.GpuSyncShare()), GpuSyncStatus);
        Option("DirectX 11 state cache", &boost.d3d11StateCache, HintFps(help, "Caches engine state lookups and skips duplicate DirectX 11 driver calls with zero visual changes.", g_estimate.D3d11StateCacheShare()), D3d11StateCacheStatus);
        Option("Faster thread locks", &boost.spinLocks, HintNote(help, "Lets busy engine locks spin briefly instead of putting threads to sleep on short waits.", UiWidgets::Tone::Info, "Better 1% lows"), SpinLocksStatus);
        EngineOptions::RequestLookup();
        SceneOptimizer::RequestLookup();
        const bool found = EngineOptions::LookupDone();
        if (found && EngineOptions::HasRenderHandOff()) {
            Option("Faster render hand-off", &boost.renderHandOff, HintNote(help, "The render thread watches for new work for a moment before it sleeps, so the game thread no longer has to wake it for every piece of work.", UiWidgets::Tone::Info, "A few percent more FPS"), RenderHandOffStatus);
        }
        if (found && EngineOptions::HasAsyncTick()) {
            const bool asyncTick = boost.asyncTick == PerformanceProduct::EngineSwitch::GameDefault ? EngineOptions::AsyncTickByDefault() : boost.asyncTick == PerformanceProduct::EngineSwitch::On;
            EngineSwitchOption("Parallel game updates", &boost.asyncTick, asyncTick, HintNote(help, "Spreads actor updates across multiple CPU cores at once.", UiWidgets::Tone::Neutral, "Results vary by PC"));
        }
        if (SceneOptimizer::HasThreadLag()) {
            const bool threadLag = boost.threadLag == PerformanceProduct::EngineSwitch::GameDefault ? SceneOptimizer::ThreadLagByDefault() : boost.threadLag == PerformanceProduct::EngineSwitch::On;
            const char* lagHelp = threadLag ? HintFps(help, "Lets the CPU start the next frame while the GPU draws the current one for higher FPS.", g_estimate.ThreadLagShare()) : HintNote(help, "Lets the CPU start the next frame while the GPU draws the current one for higher FPS.", UiWidgets::Tone::Warning, "Off lowers input lag, costs FPS");
            EngineSwitchOption("Draw one frame behind", &boost.threadLag, threadLag, lagHelp);
        }
        if (found && EngineOptions::HasFastEvents()) {
            static constexpr UiWidgets::Segment kFastEvents[] = {{"Off"}, {"Game thread"}, {"All threads"}};
            ChoiceOption("fastEvents", "Fast thread wake-up", &boost.fastEvents, PerformanceProduct::FastEvents::Off, kFastEvents, IM_ARRAYSIZE(kFastEvents), HintNote(help, "Keeps worker threads briefly awake between frames so they react faster to new work.", UiWidgets::Tone::Info, "Better 1% lows"));
            BeginDependent(boost.fastEvents != PerformanceProduct::FastEvents::Off);
            float awakeMilliseconds = static_cast<float>(boost.fastEventsAwakeMicroseconds) / 1000.0f;
            if (UiWidgets::RingAmount("fastEventsAwake", "Stay awake for", &awakeMilliseconds, 0.04f, 4.0f, WriteAwakeTime, "How long threads stay ready before sleeping (higher uses more CPU power).")) {
                boost.fastEventsAwakeMicroseconds = static_cast<int>(std::round(awakeMilliseconds * 1000.0f));
                UseCustomProfile();
            }
            EndDependent();
        }
        UiWidgets::EndRings();
    }

    // Which CPU the game runs on, and the CPUs to pick another from in a
    // pop-up, which is all that measures them.
    void CorePick() {
        auto& boost = PerformanceProduct::state.boost;
        // A part of the ring stands for a few CPUs on a PC with many.
        const int parts = std::clamp(g_estimate.hardware.physicalCores, 2, 8);
        const bool picked = boost.dedicatedCpu >= 0;
        const int cpu = picked ? boost.dedicatedCpu : DedicatedCore::CurrentStatus() == DedicatedCore::Status::Active ? DedicatedCore::ReservedCpu() : -1;
        char value[48] = "Automatic";
        if (cpu >= 0) std::snprintf(value, sizeof(value), picked ? "CPU %d" : "CPU %d, automatic", cpu);
        const int part = cpu < 0 ? -1 : (std::min)(parts - 1, cpu * parts / (std::max)(1, g_estimate.hardware.logicalCores));
        if (UiWidgets::RingButton("dedicatedCpu", "Runs on", value, parts, part, "Pick the CPU for the game, and one for graphics with a second core.")) ImGui::OpenPopup("##corePicker");

        ImGui::SetNextWindowSize(ImVec2(ImGui::GetFontSize() * 48.5f, 0.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f, 14.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(10.0f, 8.0f));
        if (ImGui::BeginPopup("##corePicker")) {
            UiWidgets::SubHeader(boost.dedicatedRenderCore ? "Click a CPU for the game, right-click one for graphics" : "Click a CPU for the game");
            const int gameCpu = boost.dedicatedCpu;
            const int renderCpu = boost.dedicatedRenderCpu;
            CorePicker::Render(boost.dedicatedCpu, boost.dedicatedRenderCore ? &boost.dedicatedRenderCpu : nullptr);
            if (boost.dedicatedCpu != gameCpu || boost.dedicatedRenderCpu != renderCpu) UseCustomProfile();
            if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        ImGui::PopStyleVar(2);
    }

    void CoreOptionRings() {
        auto& boost = PerformanceProduct::state.boost;
        char help[256];
        UiWidgets::BeginRings("CPU core");
        Option("Dedicated CPU core", &boost.dedicatedCore, HintFps(help, "Pins the game to a quiet, fast CPU core of its own so background work stops fighting it.", g_estimate.DedicatedCoreShare()), DedicatedCoreStatus);
        BeginDependent(boost.dedicatedCore);
        CorePick();
        Option("Second core for graphics", &boost.dedicatedRenderCore, HintFps(help, "Gives rendering its own separate CPU core so it never stalls the game thread.", g_estimate.RenderCoreShare()), RenderCoreStatus);
        if (const int cores = CpuMonitor::ExtraCacheCores(); cores > 0) {
            char text[96];
            std::snprintf(text, sizeof(text), "Keeps the game on your %d extra-cache cores for faster memory access.", cores);
            Option("Stay on the extra-cache cores", &boost.cacheCores, HintFps(help, text, g_estimate.CacheCoresShare()), CacheCoresStatus);
        } else {
            UnavailableOption("Stay on the extra-cache cores", "Your CPU does not have separate extra-cache cores.");
        }
        if (CoreClearing::Supported()) {
            Option("Move other programs away", &boost.clearReservedCores, HintNote(help, "Pushes your other open apps off the game's reserved cores.", UiWidgets::Tone::Info, "Better 1% lows"), OtherProgramsStatus);
        } else {
            UnavailableOption("Move other programs away", "Not supported on this system.");
        }
        Option("Avoid cores busy with devices", &boost.avoidInterruptCores, HintNote(help, "Skips cores busy with mouse, network, and audio interrupts (shown in amber where you pick the CPU).", UiWidgets::Tone::Info, "Better 1% lows"));
        EndDependent();
        UiWidgets::EndRings();
    }

    void HudOptionRings() {
        auto& boost = PerformanceProduct::state.boost;
        char help[256];
        UiWidgets::BeginRings("HUD");
        RateOption("hudRefresh", "Refresh rate", &boost.hudRefresh, "Updates HUD numbers and bars less often to save CPU time (very low rates can flicker).", 0.045f, HudRefreshStatus);
        Option("Redraw once per screen refresh", &boost.hudAtScreenRate, HintFps(help, "Rebuilds the HUD once per screen refresh instead of every frame during matches.", g_estimate.HudScreenRateShare()), HudScreenRateStatus);
        Option("Skip unchanged frames", &boost.reuseUnchangedHud, HintFps(help, "Skips rebuilding the HUD on frames where nothing on screen changed.", g_estimate.ReuseHudShare()), HudCaptureStatus);
        BeginDependent(boost.reuseUnchangedHud);
        Option("Reuse the HUD picture", &boost.reuseHudPicture, HintFps(help, "Shows the last drawn HUD again until something on it changes, saving graphics work.", g_estimate.ReuseHudPictureShare()), HudCacheStatus);
        EndDependent();
        UiWidgets::EndRings();
    }

    // Position smoothing is apart from the profiles, since it changes where
    // players are drawn and not how fast the game runs.
    void CharacterOptionRings() {
        auto& state = PerformanceProduct::state;
        auto& boost = state.boost;
        char help[256];
        UiWidgets::BeginRings("Characters");
        RateOption("animationRate", "Animation", &boost.animationRate, "Updates other players' animations less often to free up CPU time (low rates can look choppy).", 0.035f, AnimationStatus);
        RateOption("lightingRate", "Lighting", &boost.lightingRate, "Refreshes dynamic lighting on other champions and objects less often during matches.", 0.024f, LightingStatus);
        static constexpr UiWidgets::Segment kSmoothing[] = {
            {"Game", nullptr, true, "The game slides players to each new position over an eighth of a second."},
            {"Half", nullptr, true, "Half the game's time."},
            {"Quarter", nullptr, true, "A quarter of the game's time."},
            {"None", nullptr, true, "Players are drawn exactly where the server last put them."},
        };
        int smoothing = static_cast<int>(state.positionSmoothing);
        if (UiWidgets::RingChoice("positionSmoothing", "Position smoothing", kSmoothing, IM_ARRAYSIZE(kSmoothing), &smoothing, HintNote(help, "Less draws other players closer to where the server has them and where your shots land, and their movement looks less smooth.", UiWidgets::Tone::Neutral, "Stays as it is in every profile"))) {
            state.positionSmoothing = static_cast<PerformanceProduct::Smoothing>(smoothing);
        }
        Option("Slower when out of sight", &boost.outOfSight, HintFps(help, "Drops animations, lighting, and effects for off-screen players down to 30 times a second.", g_estimate.OutOfSightShare()), OutOfSightStatus);
        Option("Slower hidden body", &boost.ownHiddenBody, HintFps(help, "In first person, animates your own hidden third-person body once per screen refresh instead of every frame.", g_estimate.HiddenBodyShare()), HiddenBodyStatus);
        ImGui::BeginDisabled(!HoldsAnimation(boost));
        Option("Fewer size checks", &boost.reuseBounds, HintFps(help, "Measures how much room a character takes up only when its pose or facing changes, not on every frame. Works with the slower animation options above.", g_estimate.ReuseBoundsShare()));
        ImGui::EndDisabled();
        UiWidgets::EndRings();
    }

    void SceneOptionRings() {
        auto& boost = PerformanceProduct::state.boost;
        char help[256];
        UiWidgets::BeginRings("Scene");
        Option("Strip visual clutter", &boost.stripVisualClutter, HintFps(help, "Turns off camera effects, ragdolls, foliage sway, and extra shadows and lights left on at Low. Fog, foliage, and props stay.", g_estimate.ClutterShare()), ClutterStatus);
        const char* prePassHelp = g_estimate.gpuBound ? HintNote(help, "Draws solid geometry once instead of twice per frame to cut render-thread CPU work.", UiWidgets::Tone::Warning, "Best when CPU-bound (you look GPU-bound)") : HintFps(help, "Draws solid geometry once instead of twice per frame to cut render-thread CPU work.", g_estimate.DepthPrePassShare());
        Option("Skip depth pre-pass", &boost.skipDepthPrePass, prePassHelp, DepthPrePassStatus);
        Option("Slower map effects", &boost.ambientMapEffects, HintFps(help, "Slows decorative map particles to 15 Hz in matches while keeping champion abilities at full speed.", g_estimate.AmbientMapShare()), AmbientMapEffectsStatus);
        Option("Faster decals", &boost.fasterDecals, HintNote(help, "Fits bullet marks and other decals to the surface they land on in less time. They look the same.", UiWidgets::Tone::Info, "Fewer hitches"), DecalWalkStatus);
        UiWidgets::EndRings();
    }

    void MemoryOptionRings() {
        auto& boost = PerformanceProduct::state.boost;
        char help[256];
        char rarelyHelp[192];
        char smartHelp[192];
        UiWidgets::BeginRings("Memory");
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
        if (UiWidgets::RingChoice("memoryCleanup", "Clean-up", kCleanups, IM_ARRAYSIZE(kCleanups), &cleanup, HintNote(help, "Controls when unused memory is cleared so clean-up pauses stop hitting mid-fight.", UiWidgets::Tone::Info, "Fewer stutters"), StatusOf(boost.memoryCleanup != PerformanceProduct::MemoryCleanup::GameDefault, MemoryCleanupStatus))) {
            boost.memoryCleanup = kCleanupChoices[cleanup];
            UseCustomProfile();
        }
        Option("Shorter clean-up pauses", &boost.fasterCleanup, HintNote(help, "The game stops for a moment at each memory clean-up to check what is still in use. This shares that check between idle processor cores.", UiWidgets::Tone::Info, "Fewer stutters"), CleanupWalkStatus);
        Option("Faster memory requests", &boost.fastAllocator, HintFps(help, "Swaps the game and C runtime allocators for mimalloc (turn off if you hit crashes).", g_estimate.FastAllocatorShare()), AllocatorStatus);
        Option("Keep textures loaded", &boost.keepTexturesLoaded, HintNote(help, "Holds textures at full detail instead of reloading them as you move (needs a 4 GB graphics card).", UiWidgets::Tone::Warning, "The game uses about twice the memory"), TextureMemoryStatus);
        UiWidgets::EndRings();
    }

    void GamePriorityStatus() {
        SetStatus(UiWidgets::Tone::Success, "The game goes first when programs compete for the CPU");
    }

    void WindowsOptionRings() {
        auto& boost = PerformanceProduct::state.boost;
        char help[256];
        UiWidgets::BeginRings("Windows");
        static constexpr UiWidgets::Segment kPriorities[] = {{"Default"}, {"Above normal"}, {"High"}};
        ChoiceOption("gamePriority", "Game priority", &boost.gamePriority, PerformanceProduct::GamePriority::Default, kPriorities, IM_ARRAYSIZE(kPriorities), HintNote(help, "Gives Paladins priority over background apps (High can stutter streams or Discord).", UiWidgets::Tone::Info, "Better 1% lows"), GamePriorityStatus);
        const char* bgSpeedHelp = g_estimate.hardware.hybridCpu ? HintNote(help, "Stops Windows from throttling the game onto slower efficiency cores when unfocused.", UiWidgets::Tone::Info, "Prevents hybrid-CPU slowdowns") : HintNote(help, "Stops Windows from throttling the game onto slower efficiency cores when unfocused.", UiWidgets::Tone::Neutral, "Only needed on hybrid Intel CPUs");
        Option("Full speed in the background", &boost.fullSpeedInBackground, bgSpeedHelp, FullSpeedStatus);
        Option("Priority game scheduling", &boost.gameScheduling, HintNote(help, "Registers game threads with Windows Game Mode and sets a 0.5 ms timer for smoother pacing.", UiWidgets::Tone::Info, "Better 1% lows"), GameSchedulingStatus);
        Option("Hold the CPU", &boost.holdProcessor, HintNote(help, "The game and the graphics driver step aside for other programs several times a frame, and Windows can then hold the game back for 20 ms or more. This keeps them running.", UiWidgets::Tone::Info, "Fewer hitches"), ProcessorHoldStatus);
        Option("Usage checks in the background", &boost.backgroundUsageChecks, HintNote(help, "Moves the game's periodic CPU usage checks off the main thread.", UiWidgets::Tone::Info, "Fewer micro-stutters"), UsageChecksStatus);
        Option("Fewer typing pop-up checks", &boost.fewerPopupChecks, HintFps(help, "Stops the game from polling Windows for typing pop-ups every single frame.", g_estimate.PopupChecksShare()), TypingPopupsStatus);
        Option("Fewer mouse messages while you aim", &boost.fewerMouseMessages, HintNote(help, "With no pointer on screen, the game takes the pointer's position from Windows 20 times a second instead of 250. Aim reads the mouse directly and stays the same.", UiWidgets::Tone::Info, "For mice that report very often"), MouseMessagesStatus);
        UiWidgets::EndRings();
    }

    using PerformanceProduct::MaxFrameRateLimit;
    using PerformanceProduct::MinFrameRateLimit;

    // The amount is logarithmic from the lowest to the highest limit, holds
    // the highest limit for a short stretch, and its end is no limit.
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

    void FrameRateLimit(const char* strId, const char* label, float& frameRate, const char* help) {
        float position = FrameRateLimitToPosition(frameRate);
        if (UiWidgets::RingAmount(strId, label, &position, 0.0f, 1.0f, WriteFrameRateLimitText, help)) frameRate = PositionToFrameRateLimit(position);
    }

    // Apart from the profiles, since no profile changes the limits.
    void FrameRateLimitRings() {
        auto& state = PerformanceProduct::state;
        char help[256];
        UiWidgets::BeginRings("Frame rate limit", HintNote(help, "Caps your FPS separately from the game's setting for steadier pacing and lower temperatures. No profile changes it.", UiWidgets::Tone::Neutral, "Steadier frame times"));
        FrameRateLimit("menuFrameRateLimit", "Outside matches", state.menuFrameRateLimit, "Caps FPS in menus, lobbies, and champion select so your PC stays quiet between games.");
        FrameRateLimit("matchFrameRateLimit", "In matches", state.matchFrameRateLimit, "Caps FPS during matches for consistent frame pacing and lower input delay when GPU-bound.");
        FrameRateLimit("backgroundFrameRateLimit", "In the background", state.backgroundFrameRateLimit, "Caps FPS while another window is in front, so the game leaves your processor and graphics card to it.");
        UiWidgets::EndRings();
    }

    void DisplayOptionRings() {
        auto& boost = PerformanceProduct::state.boost;
        char help[256];
        UiWidgets::BeginRings("Display");
        Option("Modern display mode", &boost.flipPresentation, HintNote(help, "Shows each frame as soon as it is drawn instead of queuing frames, on DirectX 11 (applies after restart).", UiWidgets::Tone::Info, "Lower input delay"));
        Option("Low latency mode", &boost.lowLatency, HintNote(help, "Waits right before reading your mouse and keyboard instead of right before showing a frame.", UiWidgets::Tone::Info, "Lower input delay"), LowLatencyStatus);
        UiWidgets::EndRings();
    }

    // The options in as many columns as fit, each group whole. `column` is
    // where a group stands on a page of one, two, three, or four columns.
    struct OptionGroup {
        void (*draw)();
        int column[4];
    };

    void OptionColumns() {
        static constexpr OptionGroup kGroups[] = {
            {EngineOptionRings, {0, 0, 0, 0}}, {CoreOptionRings, {0, 0, 0, 1}}, {MemoryOptionRings, {0, 0, 1, 1}}, {DisplayOptionRings, {0, 0, 1, 1}}, {WindowsOptionRings, {0, 1, 1, 2}}, {HudOptionRings, {0, 1, 1, 2}}, {FrameRateLimitRings, {0, 1, 2, 2}}, {CharacterOptionRings, {0, 1, 2, 3}}, {SceneOptionRings, {0, 1, 2, 3}},
        };
        // Wide enough for the longest name.
        const float narrowest = ImGui::GetFontSize() * 20.0f;
        const int count = std::clamp(static_cast<int>(ImGui::GetContentRegionAvail().x / narrowest), 1, 4);
        UiWidgets::BeginColumns("options", count, 0.0f);
        int column = 0;
        for (const OptionGroup& group : kGroups) {
            if (group.column[count - 1] != column) {
                column = group.column[count - 1];
                UiWidgets::NextColumn();
            }
            group.draw();
        }
        UiWidgets::EndColumns();
    }

    // A fact about the PC: its name, and what was read beside it.
    void PcFact(const char* label, const std::string& value, const std::string& detail = {}) {
        if (value.empty()) return;
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float fontSize = ImGui::GetFontSize();
        ImGui::GetWindowDrawList()->AddText(at, ImGui::GetColorU32(Palette::TextMuted), label);
        ImGui::SetCursorScreenPos(ImVec2(at.x + fontSize * 7.5f, at.y));
        ImGui::TextUnformatted(value.c_str());
        if (!detail.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) UiWidgets::Tooltip(detail.c_str());
    }

    void Finding(const SystemCheck::Finding& finding) {
        const UiWidgets::Tone tone = finding.severity == SystemCheck::Severity::Problem ? UiWidgets::Tone::Warning : UiWidgets::Tone::Info;
        ImGui::PushID(finding.title.c_str());
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float fontSize = ImGui::GetFontSize();
        const float indent = std::round(fontSize * 1.1f);
        ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(at.x + fontSize * 0.3f, at.y + std::round(fontSize * 0.55f)), fontSize * 0.25f, ImGui::GetColorU32(UiWidgets::ToneColor(tone)), 16);
        ImGui::Indent(indent);
        ImGui::TextUnformatted(finding.title.c_str());
        if (!finding.help.empty()) {
            ImGui::SameLine();
            UiWidgets::HelpMarker(finding.help.c_str());
        }
        if (finding.page != SystemCheck::SettingsPage::None) {
            ImGui::SameLine();
            if (UiWidgets::SmallButton("Open settings")) SystemCheck::Open(finding.page);
        }
        if (!finding.detail.empty()) UiWidgets::Caption(finding.detail.c_str());
        ImGui::Unindent(indent);
        ImGui::PopID();
    }

    // Findings only the running match shows. Returns true when it drew one.
    bool LiveFindings() {
        const auto& snapshot = PerformanceMonitor::GetSnapshot();
        if (!snapshot.matchActive || snapshot.presentSyncInterval == 0) return false;
        Finding({SystemCheck::Severity::Tip, "V-Sync is on", "FPS stays at the refresh rate.", "Turn V-Sync off in the game's video settings for more FPS and less delay.", SystemCheck::SettingsPage::None});
        return true;
    }

    // The check runs once per session on a worker; Check again repeats it.
    void YourPc() {
        const std::shared_ptr<const SystemCheck::Report> report = SystemCheck::Latest();
        UiWidgets::BeginColumns("pc", 2, ImGui::GetFontSize() * 24.0f);
        UiWidgets::SectionHeader("Your PC", "Read from this PC and its Windows settings.");
        if (!report) {
            UiWidgets::StatusLine(UiWidgets::Tone::Neutral, "Checking this PC", nullptr, true);
            UiWidgets::EndColumns();
            return;
        }
        PcFact("Processor", report->processor, report->processorDetail);
        PcFact("Memory", report->memory);
        PcFact("Graphics card", report->graphics);
        PcFact("Display", report->display);
        PcFact("Display delay", report->displayDelay, "From a finished frame to the screen");
        UiWidgets::NextColumn();

        UiWidgets::SectionHeader("Suggestions");
        for (const SystemCheck::Finding& finding : report->findings)
            Finding(finding);
        const bool liveFinding = LiveFindings();
        if (report->findings.empty() && !liveFinding) UiWidgets::StatusLine(UiWidgets::Tone::Success, "Nothing to change on this PC");
        if (SystemCheck::Running()) {
            UiWidgets::StatusLine(UiWidgets::Tone::Neutral, "Checking again", nullptr, true);
        } else if (UiWidgets::SmallButton("Check again")) {
            SystemCheck::Latest(true);
        }
        UiWidgets::EndColumns();
    }

    // The profiles, then every option as the profile sets it.
    void RenderBoostView() {
        RefreshBoostEstimate();
        ProfileDials();
        OptionColumns();
        YourPc();
    }

    enum View {
        PanelView,
        BoostView,
        HistoryView,
    };

    // Returns true when the menu should close.
    bool RenderSection() {
        static int view = PanelView;
        static int shownView = PanelView;
        static float reveal = 1.0f;

        static constexpr const char* kViews[] = {"Panel", "Boost", "History"};
        UiWidgets::ViewHeader("Performance", kViews, IM_ARRAYSIZE(kViews), &view);

        // A new view fades in; the header picks where it scrolls to.
        if (shownView != view) {
            shownView = view;
            reveal = 0.0f;
        }
        reveal = (std::min)(1.0f, reveal + OverlayMenuTheme::FrameDelta() * 6.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * reveal);
        bool closeMenu = false;
        if (view == BoostView) {
            RenderBoostView();
        } else if (view == HistoryView) {
            PerformanceHistoryUi::Render();
        } else {
            closeMenu = RenderPanelView();
        }
        ImGui::PopStyleVar();
        RenderSetupSheet();
        return closeMenu;
    }
} // namespace

namespace PerformanceUi {
    std::uint32_t __cdecl RenderTab(ImGuiContext* context, const int accent, ImGuiMemAllocFunc allocate, ImGuiMemFreeFunc free, void* userData) {
        if (!context) return 0;
        ProductUiSupport::ImGuiHostContext host(context, accent, allocate, free, userData);
        ImGui::PushID("Performance");
        const bool closeMenu = RenderSection();
        ImGui::PopID();
        return ProductExtension::Rendered | ProductExtension::WidePage | (closeMenu ? ProductExtension::CloseMenu : 0);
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
