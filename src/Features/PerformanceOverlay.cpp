#include "PerformanceOverlay.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "ext/imgui/imgui.h"
#include "ext/imgui/imgui_internal.h"
#include "Proton.h"
#include "src/State/OverlayState.h"
#include "src/Features/PerformanceMonitor.h"
#include "src/Game/GameContext.h"
#include "src/Overlay/OverlayMenuTheme.h"
#include "src/Overlay/OverlayPlacement.h"
#include "src/Overlay/UiWidgets.h"
#include "src/PerformanceColors.h"
#include "src/PerformanceState.h"

namespace {
    namespace Palette = OverlayMenuTheme::Palette;
    using PerformanceColors::HitchColor;
    using PerformanceColors::PingColor;
    using PerformanceColors::RateColor;

    OverlayPlacement::Mover g_mover;
    PerformanceProduct::Position g_positionBeforeMove = PerformanceProduct::Position::TopRight;
    OverlayPlacement::Spot g_spotBeforeMove;
    // Size of the last drawn panel, which keeps a custom spot on screen.
    ImVec2 g_panelSize;

    // The in-game panel uses the same tokens as the menu.
    constexpr ImU32 kText = Palette::Text;
    constexpr ImU32 kDim = Palette::TextMuted;
    constexpr ImU32 kCard = Palette::BoxBg;

    // The accent marks only the frame-time trace; numbers carry a colour only
    // when it says whether the value is good or bad. Both follow the panel's
    // fade through the style alpha.
    ImU32 Accent(const float opacity) {
        return ImGui::GetColorU32(ImGuiCol_SliderGrab, opacity);
    }

    ImU32 AccentBright() {
        return ImGui::GetColorU32(ImGuiCol_CheckMark);
    }

    // Expanded-panel font sizes match the menu's authored scale.
    constexpr float kHeaderFontSize = 19.0f;
    constexpr float kSectionFontSize = 15.0f;
    constexpr float kCardLabelFontSize = 14.0f;
    constexpr float kCardValueFontSize = 22.0f;
    constexpr float kGraphLabelFontSize = 14.0f;
    constexpr float kDetailFontSize = 17.0f;

    // Two columns keep metric values legible at the authored scale.
    constexpr int kMetricColumns = 2;
    constexpr float kCardHeight = 50.0f;
    constexpr float kCardPadding = 10.0f;
    constexpr float kCardRounding = OverlayMenuTheme::Metrics::CardRounding;
    constexpr float kCardGap = 3.0f;
    constexpr float kGraphHeight = 76.0f;
    constexpr float kPanelWidth = 336.0f;

    bool IsCompactSidePosition() {
        if (PerformanceProduct::state.layout != PerformanceProduct::Layout::Compact) return false;
        return PerformanceProduct::state.position == PerformanceProduct::Position::LeftMiddle || PerformanceProduct::state.position == PerformanceProduct::Position::RightMiddle;
    }

    ImVec2 RotateAround(const ImVec2& point, const ImVec2& inputPivot, const ImVec2& outputPivot, const float sine) {
        return ImRotate(point - inputPivot, 0.0f, sine) + outputPivot;
    }

    ImVec4 RotateClipRect(const ImVec4& clipRect, const ImVec2& inputPivot, const ImVec2& outputPivot, const float sine) {
        const ImVec2 corners[] = {
            ImVec2(clipRect.x, clipRect.y),
            ImVec2(clipRect.z, clipRect.y),
            ImVec2(clipRect.x, clipRect.w),
            ImVec2(clipRect.z, clipRect.w),
        };
        ImVec2 minimum = RotateAround(corners[0], inputPivot, outputPivot, sine);
        ImVec2 maximum = minimum;
        for (int index = 1; index < IM_ARRAYSIZE(corners); ++index) {
            const ImVec2 corner = RotateAround(corners[index], inputPivot, outputPivot, sine);
            minimum = ImMin(minimum, corner);
            maximum = ImMax(maximum, corner);
        }
        return ImVec4(minimum.x, minimum.y, maximum.x, maximum.y);
    }

    // Returns the center of the turned panel.
    ImVec2 RotateCompactSideOverlay(ImGuiWindow* window, const ImVec2& workPosition, const ImVec2& workSize, const float margin) {
        const bool leftSide = PerformanceProduct::state.position == PerformanceProduct::Position::LeftMiddle;
        const ImVec2 inputPivot = window->Pos + window->Size * 0.5f;
        const float sideCenterX = leftSide ? workPosition.x + margin + window->Size.y * 0.5f : workPosition.x + workSize.x - margin - window->Size.y * 0.5f;
        const ImVec2 outputPivot(sideCenterX, workPosition.y + workSize.y * 0.5f);
        if (window->DrawList->VtxBuffer.empty()) return outputPivot;

        // Keep the labels facing into the play area: left reads bottom-to-top,
        // right reads top-to-bottom.
        const float sine = leftSide ? -1.0f : 1.0f;
        ImGui::ShadeVertsTransformPos(window->DrawList, 0, window->DrawList->VtxBuffer.Size, inputPivot, 0.0f, sine, outputPivot);

        // The window background uses the viewport clip, while the content uses
        // the narrow horizontal inner clip. Rotate only that inner clip so the
        // full vertical panel remains visible.
        const ImVec4 innerClip(window->InnerClipRect.Min.x, window->InnerClipRect.Min.y, window->InnerClipRect.Max.x, window->InnerClipRect.Max.y);
        for (ImDrawCmd& command : window->DrawList->CmdBuffer) {
            if (command.ElemCount == 0 || command.ClipRect.x < innerClip.x || command.ClipRect.y < innerClip.y || command.ClipRect.z > innerClip.z || command.ClipRect.w > innerClip.w) {
                continue;
            }
            command.ClipRect = RotateClipRect(command.ClipRect, inputPivot, outputPivot, sine);
        }
        return outputPivot;
    }

    // Caps panel width on narrow viewports.
    float ExpandedPanelWidth() {
        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        return std::min(kPanelWidth, viewport->WorkSize.x * 0.28f);
    }

    // Retains each metric's widest value to prevent layout jitter.
    float StableValueWidth(const char* label, const float measured) {
        struct Slot {
            const char* label;
            float width;
        };
        static std::array<Slot, 20> slots{};
        static int used = 0;
        static float slotFontSize = 0.0f;

        const float fontSize = ImGui::GetFontSize();
        if (fontSize != slotFontSize) {
            slotFontSize = fontSize;
            used = 0;
        }

        for (int i = 0; i < used; ++i) {
            if (slots[i].label != label && std::strcmp(slots[i].label, label) != 0) continue;
            slots[i].width = std::max(slots[i].width, measured);
            return slots[i].width;
        }
        if (used < static_cast<int>(slots.size())) {
            slots[used++] = Slot{label, measured};
        }
        return measured;
    }

    void FormatTime(int seconds, char* output, std::size_t capacity) {
        seconds = std::max(0, seconds);
        std::snprintf(output, capacity, "%d:%02d", seconds / 60, seconds % 60);
    }

    struct Metric {
        const char* label = "";
        char value[32]{};
        ImU32 color = kText;
    };

    template<std::size_t Capacity, typename... Args>
    void AddMetric(std::array<Metric, Capacity>& metrics, int& count, const char* label, ImU32 color, const char* format, Args... args) {
        if (count >= static_cast<int>(metrics.size())) return;
        Metric& metric = metrics[count++];
        metric.label = label;
        metric.color = color;
        std::snprintf(metric.value, sizeof(metric.value), format, args...);
    }

    int BuildPerformanceMetrics(const PerformanceMonitor::Snapshot& snapshot, std::array<Metric, 15>& metrics) {
        int count = 0;
        const double target = PerformanceProduct::state.targetFps;
        if (PerformanceProduct::state.showFps) {
            if (snapshot.currentFps > 0.0) {
                AddMetric(metrics, count, "FPS", RateColor(snapshot.currentFps, target), "%.0f", snapshot.currentFps);
            } else {
                AddMetric(metrics, count, "FPS", kDim, "%s", "--");
            }
        }
        if (PerformanceProduct::state.showRollingTenSecondAverageFps) {
            if (snapshot.rollingTenSecondAverageFps > 0.0) {
                AddMetric(metrics, count, "10s avg", RateColor(snapshot.rollingTenSecondAverageFps, target), "%.0f", snapshot.rollingTenSecondAverageFps);
            } else {
                AddMetric(metrics, count, "10s avg", kDim, "%s", "--");
            }
        }
        if (PerformanceProduct::state.showFrameTime) {
            if (snapshot.frameTimeMs > 0.0) {
                AddMetric(metrics, count, "Frame", kText, "%.1f ms", snapshot.frameTimeMs);
            } else {
                AddMetric(metrics, count, "Frame", kDim, "%s", "--");
            }
        }
        if (PerformanceProduct::state.showGpuTime) {
            if (snapshot.gpuTimeMs > 0.0) {
                AddMetric(metrics, count, "GPU", kText, "%.1f ms", snapshot.gpuTimeMs);
            } else {
                AddMetric(metrics, count, "GPU", kDim, "%s", "--");
            }
        }
        if (PerformanceProduct::state.showGameTime) {
            if (snapshot.gameTimeMs > 0.0) {
                AddMetric(metrics, count, "Game", kText, "%.1f ms", snapshot.gameTimeMs);
            } else {
                AddMetric(metrics, count, "Game", kDim, "%s", "--");
            }
        }
        if (PerformanceProduct::state.showAverageFps) {
            if (snapshot.sampledFrames > 0) {
                AddMetric(metrics, count, "Match avg", RateColor(snapshot.averageFps, target), "%.0f", snapshot.averageFps);
            } else {
                AddMetric(metrics, count, "Match avg", kDim, "%s", "--");
            }
        }
        if (PerformanceProduct::state.showHighestFps) {
            if (snapshot.highestFps > 0.0) {
                AddMetric(metrics, count, "Highest", RateColor(snapshot.highestFps, target), "%.0f", snapshot.highestFps);
            } else {
                AddMetric(metrics, count, "Highest", kDim, "%s", "--");
            }
        }
        if (PerformanceProduct::state.showOnePercentLow) {
            if (snapshot.sampledFrames >= 100) {
                AddMetric(metrics, count, "1% low", RateColor(snapshot.onePercentLow, target), "%.0f", snapshot.onePercentLow);
            } else {
                AddMetric(metrics, count, "1% low", kDim, "%s", "--");
            }
        }
        if (PerformanceProduct::state.showPointOnePercentLow) {
            if (snapshot.sampledFrames >= 1000) {
                AddMetric(metrics, count, "0.1% low", RateColor(snapshot.pointOnePercentLow, target), "%.0f", snapshot.pointOnePercentLow);
            } else {
                AddMetric(metrics, count, "0.1% low", kDim, "%s", "--");
            }
        }
        if (PerformanceProduct::state.showWorstFrame) {
            if (snapshot.sampledFrames > 0) {
                AddMetric(metrics, count, "Worst", kText, "%.1f ms", snapshot.worstFrameMs);
            } else {
                AddMetric(metrics, count, "Worst", kDim, "%s", "--");
            }
        }
        if (PerformanceProduct::state.showStability) {
            if (snapshot.sampledFrames > 0) {
                AddMetric(metrics, count, "Stability", kText, "%.1f%%", snapshot.stabilityPercent);
            } else {
                AddMetric(metrics, count, "Stability", kDim, "%s", "--");
            }
        }
        if (PerformanceProduct::state.showHitches) {
            AddMetric(metrics, count, "Hitches", HitchColor(snapshot.hitch33Count), "%d", snapshot.hitch33Count);
        }
        if (PerformanceProduct::state.showPing) {
            if (snapshot.currentPingMs > 0) {
                AddMetric(metrics, count, "Ping", PingColor(snapshot.currentPingMs), "%d ms", snapshot.currentPingMs);
            } else {
                AddMetric(metrics, count, "Ping", kDim, "%s", "--");
            }
        }
        return count;
    }

    struct MetricList {
        std::array<Metric, 15> entries{};
        int count = 0;
        std::uint64_t revision = 0;
        int lastFrame = -2;
        bool valid = false;
        PerformanceProduct::Layout layout = PerformanceProduct::Layout::Compact;
        Metric compactTime{"Time", {}, kText};
        Metric compactCpu{"CPU", {}, kText};
        Metric compactRam{"RAM", {}, kText};
        Metric compactVram{"VRAM", {}, kText};
        char network[160]{};
        char spikes[64]{};
        char expandedMatch[48]{};
        char expandedCpu[48]{};
        char expandedMemory[64]{};
        char expandedVram[64]{};
        char expandedDisplay[96]{};
    };

    // Both layouts read the same formatted values. The panel is hidden
    // during edits and moving it outside a match needs a fresh preview.
    const MetricList& PanelMetrics(const PerformanceMonitor::Snapshot& snapshot) {
        static MetricList metrics;
        const int frame = ImGui::GetFrameCount();
        const PerformanceProduct::Layout currentLayout = PerformanceProduct::state.layout;
        if (!Proton::Active() || !metrics.valid || !snapshot.matchActive || snapshot.revision != metrics.revision || metrics.layout != currentLayout || metrics.lastFrame != frame - 1 || g_mover.IsActive()) {
            metrics.count = BuildPerformanceMetrics(snapshot, metrics.entries);
            metrics.revision = snapshot.revision;
            metrics.layout = currentLayout;
            metrics.valid = true;
            if (currentLayout == PerformanceProduct::Layout::Compact) {
                if (PerformanceProduct::state.showMatchTime) FormatTime(snapshot.matchSeconds, metrics.compactTime.value, sizeof(metrics.compactTime.value));
                if (PerformanceProduct::state.showCpu) std::snprintf(metrics.compactCpu.value, sizeof(metrics.compactCpu.value), "%.0f%%", snapshot.processCpuPercent);
                if (PerformanceProduct::state.showMemory) std::snprintf(metrics.compactRam.value, sizeof(metrics.compactRam.value), "%.1f GB", snapshot.committedMemoryMb / 1024.0);
                if (PerformanceProduct::state.showVram) std::snprintf(metrics.compactVram.value, sizeof(metrics.compactVram.value), "%.1f GB", snapshot.vramUsageMb / 1024.0);
            } else {
                if (PerformanceProduct::state.showMatchTime) {
                    char time[16];
                    FormatTime(snapshot.matchSeconds, time, sizeof(time));
                    std::snprintf(metrics.expandedMatch, sizeof(metrics.expandedMatch), "Match %s", time);
                }
                if (PerformanceProduct::state.showPingStats) std::snprintf(metrics.network, sizeof(metrics.network), "%.0f avg  %.1f jit  %d p95", snapshot.averagePingMs, snapshot.pingJitterMs, snapshot.p95PingMs);
                if (PerformanceProduct::state.showHitches) std::snprintf(metrics.spikes, sizeof(metrics.spikes), "%d %d %d  33/50/100", snapshot.hitch33Count, snapshot.hitch50Count, snapshot.hitch100Count);
                if (PerformanceProduct::state.showCpu) std::snprintf(metrics.expandedCpu, sizeof(metrics.expandedCpu), "%.1f%% proc", snapshot.processCpuPercent);
                if (PerformanceProduct::state.showMemory) std::snprintf(metrics.expandedMemory, sizeof(metrics.expandedMemory), "%.1f GB  %.1f peak", snapshot.committedMemoryMb / 1024.0, snapshot.peakWorkingSetMb / 1024.0);
                if (PerformanceProduct::state.showVram) std::snprintf(metrics.expandedVram, sizeof(metrics.expandedVram), "%.1f / %.1f GB", snapshot.vramUsageMb / 1024.0, snapshot.vramBudgetMb / 1024.0);
                if (PerformanceProduct::state.showDisplay) {
                    if (snapshot.presentSyncInterval > 0) {
                        std::snprintf(metrics.expandedDisplay, sizeof(metrics.expandedDisplay), "%ux%u @%u  %s  sync %u", snapshot.displayWidth, snapshot.displayHeight, snapshot.refreshRateHz, snapshot.exclusiveFullscreen ? "excl" : "wnd", snapshot.presentSyncInterval);
                    } else {
                        std::snprintf(metrics.expandedDisplay, sizeof(metrics.expandedDisplay), "%ux%u @%u  %s", snapshot.displayWidth, snapshot.displayHeight, snapshot.refreshRateHz, snapshot.exclusiveFullscreen ? "excl" : "wnd");
                    }
                }
            }
        }
        metrics.lastFrame = frame;
        return metrics;
    }

    void DrawCompactToken(const Metric& metric, bool& first, ImDrawList* draw) {
        constexpr float separatorWidth = 11.0f;
        constexpr float labelGap = 7.0f;
        const float height = ImGui::GetTextLineHeight();
        if (!first) {
            ImGui::SameLine(0.0f, 6.0f);
            const ImVec2 separator = ImGui::GetCursorScreenPos();
            draw->AddCircleFilled(ImVec2(separator.x + separatorWidth * 0.5f, separator.y + height * 0.5f), 1.7f, ImGui::GetColorU32(Palette::TextFaint), 12);
            ImGui::Dummy(ImVec2(separatorWidth, height));
            ImGui::SameLine(0.0f, 0.0f);
        }

        const ImVec2 position = ImGui::GetCursorScreenPos();
        const float fontSize = ImGui::GetFontSize();
        const float labelWidth = ImGui::CalcTextSize(metric.label).x;
        // Numbers are semibold so they read at a glance during play. Measure
        // once and pass the width into StableValueWidth.
        ImFont* valueFont = OverlayMenuTheme::StrongFont();
        const float valueWidth = valueFont->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, metric.value).x;
        const float valueSlotWidth = StableValueWidth(metric.label, valueWidth);
        const float tokenWidth = labelWidth + labelGap + valueSlotWidth;
        ImGui::Dummy(ImVec2(tokenWidth, height));
        draw->AddText(position, ImGui::GetColorU32(kDim), metric.label);
        draw->AddText(valueFont, fontSize, ImVec2(position.x + tokenWidth - valueWidth, position.y), ImGui::GetColorU32(metric.color), metric.value);
        first = false;
    }

    void DrawCompact(const PerformanceMonitor::Snapshot& snapshot) {
        const auto& list = PanelMetrics(snapshot);
        bool first = true;
        ImDrawList* draw = ImGui::GetWindowDrawList();
        for (int i = 0; i < list.count; ++i) {
            DrawCompactToken(list.entries[i], first, draw);
        }

        if (PerformanceProduct::state.showMatchTime) DrawCompactToken(list.compactTime, first, draw);
        if (PerformanceProduct::state.showCpu) DrawCompactToken(list.compactCpu, first, draw);
        if (PerformanceProduct::state.showMemory) DrawCompactToken(list.compactRam, first, draw);
        if (PerformanceProduct::state.showVram) DrawCompactToken(list.compactVram, first, draw);
    }

    void DrawSectionTitle(const char* title) {
        ImGui::PushFont(nullptr, kSectionFontSize);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kDim));
        ImGui::TextUnformatted(title);
        ImGui::PopStyleColor();
        ImGui::PopFont();
    }

    void DrawMetricGrid(const MetricList& list) {
        const auto& metrics = list.entries;
        const int count = list.count;
        if (count == 0) return;

        constexpr ImGuiTableFlags flags = ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_PadOuterX;
        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(kCardGap, kCardGap));
        if (!ImGui::BeginTable("##performanceMetricGrid", kMetricColumns, flags)) {
            ImGui::PopStyleVar();
            return;
        }
        for (int i = 0; i < count; ++i) {
            ImGui::TableNextColumn();
            ImGui::PushID(i);
            const ImVec2 start = ImGui::GetCursorScreenPos();
            const float width = ImGui::GetContentRegionAvail().x;
            ImGui::GetWindowDrawList()->AddRectFilled(start, ImVec2(start.x + width, start.y + kCardHeight), ImGui::GetColorU32(kCard), kCardRounding);
            ImGui::PushFont(nullptr, kCardLabelFontSize);
            ImGui::SetCursorScreenPos(ImVec2(start.x + kCardPadding, start.y + 6.0f));
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kDim), "%s", metrics[i].label);
            ImGui::PopFont();
            ImGui::PushFont(OverlayMenuTheme::StrongFont(), kCardValueFontSize);
            ImGui::SetCursorScreenPos(ImVec2(start.x + kCardPadding, start.y + 22.0f));
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(metrics[i].color), "%s", metrics[i].value);
            ImGui::PopFont();
            ImGui::SetCursorScreenPos(ImVec2(start.x, start.y + kCardHeight));
            ImGui::Dummy(ImVec2(width, 0.0f));
            ImGui::PopID();
        }
        ImGui::EndTable();
        ImGui::PopStyleVar();
    }

    // Cache only coordinates and text. ImGui still owns draw commands,
    // clipping, opacity and theme changes on every presentation.
    struct GraphPlot {
        std::array<ImVec2, PerformanceMonitor::GraphSampleCapacity> points{};
        ImVec2 minimum{};
        ImVec2 maximum{};
        std::uint64_t revision = 0;
        float maximumMs = 0.0f;
        char scale[24]{};

        void Project(const PerformanceMonitor::Snapshot& snapshot, const ImVec2& low, const ImVec2& high) {
            if (Proton::Active() && snapshot.matchActive && revision == snapshot.revision && minimum == low && maximum == high && maximumMs > 0.0f) return;
            minimum = low;
            maximum = high;
            revision = snapshot.revision;
            constexpr std::size_t capacity = PerformanceMonitor::GraphSampleCapacity;
            const std::size_t count = std::min(snapshot.graphCount, capacity);
            const std::size_t first = (snapshot.graphHead + capacity - count) % capacity;
            maximumMs = 33.333f;
            for (std::size_t i = 0; i < count; ++i) {
                maximumMs = std::max(maximumMs, snapshot.graphSamples[(first + i) % capacity]);
            }
            maximumMs = std::min(100.0f, maximumMs * 1.1f);
            std::snprintf(scale, sizeof(scale), "%.0f ms", maximumMs);
            if (count < 2) return;
            const float step = (high.x - low.x) / static_cast<float>(count - 1);
            for (std::size_t i = 0; i < count; ++i) {
                const float value = std::min(maximumMs, snapshot.graphSamples[(first + i) % capacity]);
                points[i] = ImVec2(low.x + static_cast<float>(i) * step, high.y - value / maximumMs * (high.y - low.y));
            }
        }
    };

    void DrawGraph(const PerformanceMonitor::Snapshot& snapshot, float requestedHeight) {
        const float width = ImGui::GetContentRegionAvail().x;
        ImGui::InvisibleButton("##frametimeGraph", ImVec2(width, requestedHeight));
        const ImVec2 minimum = ImGui::GetItemRectMin();
        const ImVec2 maximum = ImGui::GetItemRectMax();
        ImDrawList* draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(minimum, maximum, ImGui::GetColorU32(kCard), kCardRounding);

        const float inset = kCardPadding;
        const ImVec2 graphMinimum(minimum.x + inset, minimum.y + 24.0f);
        const ImVec2 graphMaximum(maximum.x - inset, maximum.y - inset);
        draw->PushClipRect(graphMinimum, graphMaximum, true);

        static GraphPlot plot;
        plot.Project(snapshot, graphMinimum, graphMaximum);
        const float maximumMs = plot.maximumMs;
        const float targetMs = 1000.0f / std::max(1, PerformanceProduct::state.targetFps);
        if (targetMs <= maximumMs) {
            const float targetY = graphMaximum.y - (targetMs / maximumMs) * (graphMaximum.y - graphMinimum.y);
            draw->AddLine(ImVec2(graphMinimum.x, targetY), ImVec2(graphMaximum.x, targetY), Accent(0.35f), 1.0f);
        }

        const std::size_t graphCount = std::min(snapshot.graphCount, PerformanceMonitor::GraphSampleCapacity);
        if (graphCount > 1) {
            const ImU32 fillColor = Accent(0.1f);
            const auto bar = [&](const ImVec2& point) { draw->AddLine(ImVec2(point.x, graphMaximum.y), point, fillColor, 1.0f); };
            for (std::size_t i = 0; i < graphCount; i += 4)
                bar(plot.points[i]);
            const std::size_t last = graphCount - 1;
            if ((last & 3u) != 0u) bar(plot.points[last]);
            draw->AddPolyline(plot.points.data(), static_cast<int>(graphCount), AccentBright(), ImDrawFlags_None, 1.6f);
        }
        draw->PopClipRect();

        ImGui::PushFont(nullptr, kGraphLabelFontSize);
        const float labelY = minimum.y + 6.0f;
        draw->AddText(ImVec2(minimum.x + inset, labelY), ImGui::GetColorU32(kDim), "Frame time, last 12 s");
        const float scaleWidth = ImGui::CalcTextSize(plot.scale).x;
        draw->AddText(ImVec2(maximum.x - inset - scaleWidth, labelY), ImGui::GetColorU32(kDim), plot.scale);
        ImGui::PopFont();
    }

    // Truncates text to fit a single line.
    const char* ElideToWidth(const char* text, float maximumWidth, char* buffer, std::size_t capacity) {
        const float full = ImGui::CalcTextSize(text).x;
        if (full <= maximumWidth || capacity < 8) return text;
        const std::size_t length = std::strlen(text);
        if (length == 0) return text;
        const float perCharacter = full / static_cast<float>(length);
        std::size_t keep = static_cast<std::size_t>(std::max(0.0f, maximumWidth / perCharacter));
        keep = std::min(keep, std::min(length, capacity - 4));
        for (;; --keep) {
            std::snprintf(buffer, capacity, "%.*s...", static_cast<int>(keep), text);
            if (keep == 0 || ImGui::CalcTextSize(buffer).x <= maximumWidth) {
                break;
            }
        }
        return buffer;
    }

    // Draws a label with a right-aligned value.
    void DrawDetailRow(const char* label, const char* value, ImU32 color) {
        const float available = ImGui::GetContentRegionAvail().x;
        const float labelWidth = ImGui::CalcTextSize(label).x;
        const float valueWidth = ImGui::CalcTextSize(value).x;
        const float regionMinimum = ImGui::GetWindowContentRegionMin().x;
        const float regionMaximum = ImGui::GetWindowContentRegionMax().x;
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kDim), "%s", label);
        if (labelWidth + valueWidth + 16.0f <= available) {
            ImGui::SameLine();
        }
        ImGui::SetCursorPosX(std::max(regionMinimum, regionMaximum - valueWidth));
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(color), "%s", value);
    }

    void DrawExpanded(const PerformanceMonitor::Snapshot& snapshot) {
        const auto& list = PanelMetrics(snapshot);
        const ImVec2 headerStart = ImGui::GetCursorScreenPos();
        ImGui::PushFont(OverlayMenuTheme::StrongFont(), kHeaderFontSize);
        ImGui::TextUnformatted("Performance");
        ImGui::PopFont();
        ImGui::PushFont(nullptr, kHeaderFontSize);

        if (PerformanceProduct::state.showMatchTime) {
            const float width = ImGui::CalcTextSize(list.expandedMatch).x;
            ImGui::GetWindowDrawList()->AddText(ImVec2(ImGui::GetWindowPos().x + ImGui::GetWindowSize().x - ImGui::GetStyle().WindowPadding.x - width, headerStart.y), ImGui::GetColorU32(kDim), list.expandedMatch);
        }
        ImGui::PopFont();

        ImGui::Dummy(ImVec2(0.0f, 1.0f));
        DrawMetricGrid(list);

        if (PerformanceProduct::state.showGraph) {
            ImGui::Dummy(ImVec2(0.0f, 2.0f));
            DrawGraph(snapshot, kGraphHeight);
        }

        ImGui::PushFont(nullptr, kDetailFontSize);
        if (PerformanceProduct::state.showPingStats || PerformanceProduct::state.showHitches) {
            ImGui::Dummy(ImVec2(0.0f, 2.0f));
            DrawSectionTitle("Session");
        }
        if (PerformanceProduct::state.showPingStats) {
            DrawDetailRow("Network", list.network, PingColor(snapshot.p95PingMs));
        }
        if (PerformanceProduct::state.showHitches) {
            DrawDetailRow("Spikes", list.spikes, HitchColor(snapshot.hitch33Count));
        }
        if (PerformanceProduct::state.showCpu || PerformanceProduct::state.showMemory || PerformanceProduct::state.showVram || PerformanceProduct::state.showGpu || PerformanceProduct::state.showDisplay) {
            ImGui::Dummy(ImVec2(0.0f, 2.0f));
            DrawSectionTitle("System");
        }
        if (PerformanceProduct::state.showCpu) {
            DrawDetailRow("CPU", list.expandedCpu, kText);
        }
        if (PerformanceProduct::state.showMemory) {
            DrawDetailRow("Memory", list.expandedMemory, kText);
        }
        if (PerformanceProduct::state.showVram) {
            DrawDetailRow("VRAM", list.expandedVram, kText);
        }
        if (PerformanceProduct::state.showGpu && !snapshot.gpuName.empty()) {
            char elided[72];
            const float room = ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize("GPU").x - 16.0f;
            DrawDetailRow("GPU", ElideToWidth(snapshot.gpuName.c_str(), room, elided, sizeof(elided)), kText);
        }
        if (PerformanceProduct::state.showDisplay) {
            DrawDetailRow("Display", list.expandedDisplay, kText);
        }
        ImGui::PopFont();
    }

} // namespace

bool ShouldRenderPerformanceOverlay() {
    if (g_mover.IsActive()) return true;
    return PerformanceProduct::state.enabled && GameContext::isInGame.load(std::memory_order_acquire);
}

void BeginPerformancePanelMove() {
    g_positionBeforeMove = PerformanceProduct::state.position;
    g_spotBeforeMove = PerformanceProduct::state.customSpot;
    g_mover.Begin();
}

bool IsPerformancePanelMoving() {
    return g_mover.IsActive();
}

bool ConsumePerformancePanelMoveEnded() {
    return g_mover.ConsumeEnded();
}

void RenderPerformanceOverlay() {
    // A move shows the panel outside matches too.
    const bool moving = g_mover.IsActive();
    if (!moving && (!ShouldRenderPerformanceOverlay() || overlayState.menuOpen.load(std::memory_order_acquire))) {
        return;
    }

    const auto& snapshot = PerformanceMonitor::GetSnapshot();
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const ImVec2 workPosition = viewport->WorkPos;
    const ImVec2 workSize = viewport->WorkSize;
    constexpr float margin = 9.0f;

    ImVec2 position(workPosition.x + margin, workPosition.y + margin);
    ImVec2 pivot(0.0f, 0.0f);
    switch (PerformanceProduct::state.position) {
        case PerformanceProduct::Position::Custom:
            position = OverlayPlacement::Center(PerformanceProduct::state.customSpot, g_panelSize);
            pivot = ImVec2(0.5f, 0.5f);
            break;
        case PerformanceProduct::Position::TopMiddle:
            position.x = workPosition.x + workSize.x * 0.5f;
            pivot.x = 0.5f;
            break;
        case PerformanceProduct::Position::TopRight:
            position.x = workPosition.x + workSize.x - margin;
            pivot.x = 1.0f;
            break;
        case PerformanceProduct::Position::LeftMiddle:
            position.y = workPosition.y + workSize.y * 0.5f;
            pivot.y = 0.5f;
            break;
        case PerformanceProduct::Position::RightMiddle:
            position = ImVec2(workPosition.x + workSize.x - margin, workPosition.y + workSize.y * 0.5f);
            pivot = ImVec2(1.0f, 0.5f);
            break;
        case PerformanceProduct::Position::BottomLeft:
            position.y = workPosition.y + workSize.y - margin;
            pivot.y = 1.0f;
            break;
        case PerformanceProduct::Position::BottomMiddle:
            position = ImVec2(workPosition.x + workSize.x * 0.5f, workPosition.y + workSize.y - margin);
            pivot = ImVec2(0.5f, 1.0f);
            break;
        case PerformanceProduct::Position::BottomRight:
            position = ImVec2(workPosition.x + workSize.x - margin, workPosition.y + workSize.y - margin);
            pivot = ImVec2(1.0f, 1.0f);
            break;
        case PerformanceProduct::Position::TopLeft:
        default:
            break;
    }

    ImGui::SetNextWindowPos(position, ImGuiCond_Always, pivot);
    const bool compact = PerformanceProduct::state.layout == PerformanceProduct::Layout::Compact;
    if (!compact) {
        const float panelWidth = ExpandedPanelWidth();
        ImGui::SetNextWindowSizeConstraints(ImVec2(panelWidth, 0.0f), ImVec2(panelWidth, workSize.y - margin * 2.0f));
    }
    UiWidgets::PushHudStyle("WolperPerformanceOverlay", PerformanceProduct::state.opacity, compact ? ImVec2(12.0f, 8.0f) : ImVec2(12.0f, 10.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, compact ? ImGui::GetStyle().ItemSpacing : ImVec2(6.0f, 4.0f));

    constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing;
    ImGuiWindow* overlayWindow = nullptr;
    if (ImGui::Begin("##WolperPerformanceOverlay", nullptr, flags)) {
        overlayWindow = ImGui::GetCurrentWindow();
        if (compact) {
            DrawCompact(snapshot);
        } else {
            DrawExpanded(snapshot);
        }
    }
    ImGui::End();
    ImGui::PopStyleVar();
    UiWidgets::PopHudStyle();
    if (!overlayWindow) return;

    g_panelSize = overlayWindow->Size;
    const ImVec2 center = IsCompactSidePosition() ? RotateCompactSideOverlay(overlayWindow, workPosition, workSize, margin) : overlayWindow->Pos + overlayWindow->Size * 0.5f;
    if (!moving) return;
    // A move first draws the panel at its preset, then drags it from there.
    if (PerformanceProduct::state.position != PerformanceProduct::Position::Custom) {
        PerformanceProduct::state.customSpot = OverlayPlacement::SpotAt(center);
        PerformanceProduct::state.position = PerformanceProduct::Position::Custom;
        return;
    }
    if (g_mover.Update(overlayWindow->Pos, overlayWindow->Pos + overlayWindow->Size, PerformanceProduct::state.customSpot) == OverlayPlacement::MoveEnd::Cancelled) {
        PerformanceProduct::state.position = g_positionBeforeMove;
        PerformanceProduct::state.customSpot = g_spotBeforeMove;
    }
}
