#include "PerformanceOverlay.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <vector>

#include "ext/imgui/imgui.h"
#include "ext/imgui/imgui_internal.h"
#include "src/State/OverlayState.h"
#include "src/Features/MatchHistory.h"
#include "src/Features/PerformanceMonitor.h"
#include "src/Game/GameContext.h"
#include "src/Overlay/OverlayMenuTheme.h"
#include "src/Overlay/OverlayPlacement.h"
#include "src/Overlay/UiColor.h"
#include "src/Overlay/UiWidgets.h"
#include "src/PerformanceState.h"

namespace {
    namespace Palette = OverlayMenuTheme::Palette;

    OverlayPlacement::Mover g_mover;
    PerformanceProduct::Position g_positionBeforeMove = PerformanceProduct::Position::TopRight;
    OverlayPlacement::Spot g_spotBeforeMove;
    // Size of the last drawn panel, which keeps a custom spot on screen.
    ImVec2 g_panelSize;

    // The in-game panel uses the same tokens as the menu.
    constexpr ImU32 kText = Palette::Text;
    constexpr ImU32 kDim = Palette::TextMuted;
    constexpr ImU32 kGood = Palette::Success;
    constexpr ImU32 kWarning = Palette::Warning;
    constexpr ImU32 kBad = Palette::Danger;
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

    ImU32 HitchColor(const int hitches) {
        return hitches > 0 ? kWarning : kText;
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

    // The size the panel is being drawn at: whole in the game, smaller in the
    // menu's preview.
    float g_scale = 1.0f;

    float Scaled(const float size) {
        return size * g_scale;
    }

    // For edges, which stay on whole pixels.
    float Px(const float size) {
        return std::round(size * g_scale);
    }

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

    // Retains each metric's widest value to prevent layout jitter, in font
    // sizes, since the panel and its preview draw at different ones.
    float StableValueWidth(const char* label, const char* value) {
        struct Slot {
            const char* label;
            float width;
        };
        static std::array<Slot, 20> slots{};
        static int used = 0;

        const float fontSize = ImGui::GetFontSize();
        const float measured = OverlayMenuTheme::StrongFont()->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, value).x / fontSize;
        for (int i = 0; i < used; ++i) {
            if (std::strcmp(slots[i].label, label) != 0) continue;
            slots[i].width = std::max(slots[i].width, measured);
            return std::ceil(slots[i].width * fontSize);
        }
        if (used < static_cast<int>(slots.size())) {
            slots[used++] = Slot{label, measured};
        }
        return std::ceil(measured * fontSize);
    }

    ImU32 RateColor(double value, double target) {
        if (value <= 0.0) return kDim;
        if (value >= target) return kGood;
        if (value >= target * 0.75) return kWarning;
        return kBad;
    }

    ImU32 PingColor(int ping) {
        if (ping <= 0) return kDim;
        if (ping < 60) return kGood;
        if (ping < 120) return kWarning;
        return kBad;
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

    void DrawCompactToken(const Metric& metric, bool& first, ImDrawList* draw) {
        const float separatorWidth = Px(11.0f);
        const float labelGap = Px(7.0f);
        const float height = ImGui::GetTextLineHeight();
        if (!first) {
            ImGui::SameLine(0.0f, Px(6.0f));
            const ImVec2 separator = ImGui::GetCursorScreenPos();
            draw->AddCircleFilled(ImVec2(separator.x + separatorWidth * 0.5f, separator.y + height * 0.5f), Scaled(1.7f), ImGui::GetColorU32(Palette::TextFaint), 12);
            ImGui::Dummy(ImVec2(separatorWidth, height));
            ImGui::SameLine(0.0f, 0.0f);
        }

        const ImVec2 position = ImGui::GetCursorScreenPos();
        const float labelWidth = ImGui::CalcTextSize(metric.label).x;
        const float valueSlotWidth = StableValueWidth(metric.label, metric.value);
        const float tokenWidth = labelWidth + labelGap + valueSlotWidth;
        ImGui::Dummy(ImVec2(tokenWidth, height));
        draw->AddText(position, ImGui::GetColorU32(kDim), metric.label);
        // Numbers are semibold so they read at a glance during play.
        ImFont* valueFont = OverlayMenuTheme::StrongFont();
        const float valueWidth = valueFont->CalcTextSizeA(ImGui::GetFontSize(), FLT_MAX, 0.0f, metric.value).x;
        draw->AddText(valueFont, ImGui::GetFontSize(), ImVec2(position.x + tokenWidth - valueWidth, position.y), ImGui::GetColorU32(metric.color), metric.value);
        first = false;
    }

    void DrawCompact(const PerformanceMonitor::Snapshot& snapshot) {
        std::array<Metric, 15> metrics{};
        const int count = BuildPerformanceMetrics(snapshot, metrics);
        bool first = true;
        ImDrawList* draw = ImGui::GetWindowDrawList();
        for (int i = 0; i < count; ++i) {
            DrawCompactToken(metrics[i], first, draw);
        }

        if (PerformanceProduct::state.showMatchTime) {
            char time[16];
            FormatTime(snapshot.matchSeconds, time, sizeof(time));
            Metric metric{"Time", {}, kText};
            std::snprintf(metric.value, sizeof(metric.value), "%s", time);
            DrawCompactToken(metric, first, draw);
        }
        if (PerformanceProduct::state.showCpu) {
            Metric metric{"CPU", {}, kText};
            std::snprintf(metric.value, sizeof(metric.value), "%.0f%%", snapshot.processCpuPercent);
            DrawCompactToken(metric, first, draw);
        }
        if (PerformanceProduct::state.showMemory) {
            Metric metric{"RAM", {}, kText};
            std::snprintf(metric.value, sizeof(metric.value), "%.1f GB", snapshot.committedMemoryMb / 1024.0);
            DrawCompactToken(metric, first, draw);
        }
        if (PerformanceProduct::state.showVram) {
            Metric metric{"VRAM", {}, kText};
            std::snprintf(metric.value, sizeof(metric.value), "%.1f GB", snapshot.vramUsageMb / 1024.0);
            DrawCompactToken(metric, first, draw);
        }
    }

    void DrawSectionTitle(const char* title) {
        ImGui::PushFont(nullptr, Scaled(kSectionFontSize));
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kDim));
        ImGui::TextUnformatted(title);
        ImGui::PopStyleColor();
        ImGui::PopFont();
    }

    void DrawMetricGrid(const PerformanceMonitor::Snapshot& snapshot) {
        std::array<Metric, 15> metrics{};
        const int count = BuildPerformanceMetrics(snapshot, metrics);
        if (count == 0) return;

        constexpr ImGuiTableFlags flags = ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_PadOuterX;
        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(Scaled(kCardGap), Scaled(kCardGap)));
        if (!ImGui::BeginTable("##performanceMetricGrid", kMetricColumns, flags)) {
            ImGui::PopStyleVar();
            return;
        }
        for (int i = 0; i < count; ++i) {
            ImGui::TableNextColumn();
            ImGui::PushID(i);
            const ImVec2 start = ImGui::GetCursorScreenPos();
            const float width = ImGui::GetContentRegionAvail().x;
            const float height = Px(kCardHeight);
            ImGui::GetWindowDrawList()->AddRectFilled(start, ImVec2(start.x + width, start.y + height), ImGui::GetColorU32(kCard), Scaled(kCardRounding));
            ImGui::PushFont(nullptr, Scaled(kCardLabelFontSize));
            ImGui::SetCursorScreenPos(ImVec2(start.x + Px(kCardPadding), start.y + Px(6.0f)));
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kDim), "%s", metrics[i].label);
            ImGui::PopFont();
            ImGui::PushFont(OverlayMenuTheme::StrongFont(), Scaled(kCardValueFontSize));
            ImGui::SetCursorScreenPos(ImVec2(start.x + Px(kCardPadding), start.y + Px(22.0f)));
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(metrics[i].color), "%s", metrics[i].value);
            ImGui::PopFont();
            ImGui::SetCursorScreenPos(ImVec2(start.x, start.y + height));
            ImGui::Dummy(ImVec2(width, 0.0f));
            ImGui::PopID();
        }
        ImGui::EndTable();
        ImGui::PopStyleVar();
    }

    void DrawGraph(const PerformanceMonitor::Snapshot& snapshot, float requestedHeight) {
        const float width = ImGui::GetContentRegionAvail().x;
        ImGui::InvisibleButton("##frametimeGraph", ImVec2(width, requestedHeight));
        const ImVec2 minimum = ImGui::GetItemRectMin();
        const ImVec2 maximum = ImGui::GetItemRectMax();
        ImDrawList* draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(minimum, maximum, ImGui::GetColorU32(kCard), Scaled(kCardRounding));

        const float inset = Px(kCardPadding);
        const ImVec2 graphMinimum(minimum.x + inset, minimum.y + Px(24.0f));
        const ImVec2 graphMaximum(maximum.x - inset, maximum.y - inset);
        draw->PushClipRect(graphMinimum, graphMaximum, true);

        float maximumMs = 33.333f;
        for (std::size_t i = 0; i < snapshot.graphCount; ++i) {
            const std::size_t index = (snapshot.graphHead + PerformanceMonitor::GraphSampleCapacity - snapshot.graphCount + i) % PerformanceMonitor::GraphSampleCapacity;
            maximumMs = std::max(maximumMs, snapshot.graphSamples[index]);
        }
        maximumMs = std::min(100.0f, maximumMs * 1.1f);

        const float targetMs = 1000.0f / std::max(1, PerformanceProduct::state.targetFps);
        if (targetMs <= maximumMs) {
            const float targetY = graphMaximum.y - (targetMs / maximumMs) * (graphMaximum.y - graphMinimum.y);
            draw->AddLine(ImVec2(graphMinimum.x, targetY), ImVec2(graphMaximum.x, targetY), Accent(0.35f), 1.0f);
        }

        if (snapshot.graphCount > 1) {
            std::array<ImVec2, PerformanceMonitor::GraphSampleCapacity> points;
            const std::size_t firstIndex = (snapshot.graphHead + PerformanceMonitor::GraphSampleCapacity - snapshot.graphCount) % PerformanceMonitor::GraphSampleCapacity;
            const float xStep = (graphMaximum.x - graphMinimum.x) / static_cast<float>(snapshot.graphCount - 1);
            const ImU32 fillColor = Accent(0.1f);
            for (std::size_t i = 0; i < snapshot.graphCount; ++i) {
                const std::size_t index = (firstIndex + i) % PerformanceMonitor::GraphSampleCapacity;
                const float value = std::min(maximumMs, snapshot.graphSamples[index]);
                const float x = graphMinimum.x + static_cast<float>(i) * xStep;
                const float y = graphMaximum.y - value / maximumMs * (graphMaximum.y - graphMinimum.y);
                points[i] = ImVec2(x, y);
                if ((i & 3u) == 0u || i + 1 == snapshot.graphCount) {
                    draw->AddLine(ImVec2(x, graphMaximum.y), points[i], fillColor, 1.0f);
                }
            }
            draw->AddPolyline(points.data(), static_cast<int>(snapshot.graphCount), AccentBright(), ImDrawFlags_None, 1.6f);
        }
        draw->PopClipRect();

        ImGui::PushFont(nullptr, Scaled(kGraphLabelFontSize));
        const float labelY = minimum.y + Px(6.0f);
        draw->AddText(ImVec2(minimum.x + inset, labelY), ImGui::GetColorU32(kDim), "Frame time, last 12 s");
        char scaleText[24];
        std::snprintf(scaleText, sizeof(scaleText), "%.0f ms", maximumMs);
        const float scaleWidth = ImGui::CalcTextSize(scaleText).x;
        draw->AddText(ImVec2(maximum.x - inset - scaleWidth, labelY), ImGui::GetColorU32(kDim), scaleText);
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
        if (labelWidth + valueWidth + Px(16.0f) <= available) {
            ImGui::SameLine();
        }
        ImGui::SetCursorPosX(std::max(regionMinimum, regionMaximum - valueWidth));
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(color), "%s", value);
    }

    void DrawExpanded(const PerformanceMonitor::Snapshot& snapshot) {
        const ImVec2 headerStart = ImGui::GetCursorScreenPos();
        ImGui::PushFont(OverlayMenuTheme::StrongFont(), Scaled(kHeaderFontSize));
        ImGui::TextUnformatted("Performance");
        ImGui::PopFont();
        ImGui::PushFont(nullptr, Scaled(kHeaderFontSize));

        if (PerformanceProduct::state.showMatchTime) {
            char time[16];
            FormatTime(snapshot.matchSeconds, time, sizeof(time));
            char headerValue[48]{};
            std::snprintf(headerValue, sizeof(headerValue), "Match %s", time);
            const float width = ImGui::CalcTextSize(headerValue).x;
            ImGui::GetWindowDrawList()->AddText(ImVec2(ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x - width, headerStart.y), ImGui::GetColorU32(kDim), headerValue);
        }
        ImGui::PopFont();

        ImGui::Dummy(ImVec2(0.0f, 1.0f));
        DrawMetricGrid(snapshot);

        if (PerformanceProduct::state.showGraph) {
            ImGui::Dummy(ImVec2(0.0f, Px(2.0f)));
            DrawGraph(snapshot, Px(kGraphHeight));
        }

        ImGui::PushFont(nullptr, Scaled(kDetailFontSize));
        char value[160];
        if (PerformanceProduct::state.showPingStats || PerformanceProduct::state.showHitches) {
            ImGui::Dummy(ImVec2(0.0f, Px(2.0f)));
            DrawSectionTitle("Session");
        }
        if (PerformanceProduct::state.showPingStats) {
            std::snprintf(value, sizeof(value), "%.0f avg  %.1f jit  %d p95", snapshot.averagePingMs, snapshot.pingJitterMs, snapshot.p95PingMs);
            DrawDetailRow("Network", value, PingColor(snapshot.p95PingMs));
        }
        if (PerformanceProduct::state.showHitches) {
            std::snprintf(value, sizeof(value), "%d %d %d  33/50/100", snapshot.hitch33Count, snapshot.hitch50Count, snapshot.hitch100Count);
            DrawDetailRow("Spikes", value, HitchColor(snapshot.hitch33Count));
        }
        if (PerformanceProduct::state.showCpu || PerformanceProduct::state.showMemory || PerformanceProduct::state.showVram || PerformanceProduct::state.showGpu || PerformanceProduct::state.showDisplay) {
            ImGui::Dummy(ImVec2(0.0f, Px(2.0f)));
            DrawSectionTitle("System");
        }
        if (PerformanceProduct::state.showCpu) {
            std::snprintf(value, sizeof(value), "%.1f%% proc", snapshot.processCpuPercent);
            DrawDetailRow("CPU", value, kText);
        }
        if (PerformanceProduct::state.showMemory) {
            std::snprintf(value, sizeof(value), "%.1f GB  %.1f peak", snapshot.committedMemoryMb / 1024.0, snapshot.peakWorkingSetMb / 1024.0);
            DrawDetailRow("Memory", value, kText);
        }
        if (PerformanceProduct::state.showVram) {
            std::snprintf(value, sizeof(value), "%.1f / %.1f GB", snapshot.vramUsageMb / 1024.0, snapshot.vramBudgetMb / 1024.0);
            DrawDetailRow("VRAM", value, kText);
        }
        if (PerformanceProduct::state.showGpu && !snapshot.gpuName.empty()) {
            char elided[72];
            const float room = ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize("GPU").x - Px(16.0f);
            DrawDetailRow("GPU", ElideToWidth(snapshot.gpuName.c_str(), room, elided, sizeof(elided)), kText);
        }
        if (PerformanceProduct::state.showDisplay) {
            if (snapshot.presentSyncInterval > 0) {
                std::snprintf(value, sizeof(value), "%ux%u @%u  %s  sync %u", snapshot.displayWidth, snapshot.displayHeight, snapshot.refreshRateHz, snapshot.exclusiveFullscreen ? "excl" : "wnd", snapshot.presentSyncInterval);
            } else {
                std::snprintf(value, sizeof(value), "%ux%u @%u  %s", snapshot.displayWidth, snapshot.displayHeight, snapshot.refreshRateHz, snapshot.exclusiveFullscreen ? "excl" : "wnd");
            }
            DrawDetailRow("Display", value, kText);
        }
        ImGui::PopFont();
    }

    void DrawPanel(const PerformanceMonitor::Snapshot& snapshot) {
        if (PerformanceProduct::state.layout == PerformanceProduct::Layout::Compact) {
            DrawCompact(snapshot);
        } else {
            DrawExpanded(snapshot);
        }
    }

    ImVec2 PanelPadding() {
        return PerformanceProduct::state.layout == PerformanceProduct::Layout::Compact ? ImVec2(Px(12.0f), Px(8.0f)) : ImVec2(Px(12.0f), Px(10.0f));
    }

    ImVec2 PanelSpacing() {
        const ImVec2 menu = ImGui::GetStyle().ItemSpacing;
        return PerformanceProduct::state.layout == PerformanceProduct::Layout::Compact ? ImVec2(Scaled(menu.x), Scaled(menu.y)) : ImVec2(Px(6.0f), Px(4.0f));
    }

    constexpr float kScreenMargin = 9.0f;

    // What the panel shows while the player sets it up: the running match, or
    // outside one the numbers of the last saved match.
    PerformanceMonitor::Snapshot SetupNumbers() {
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
} // namespace

ImVec2 PerformancePanelAnchor(const PerformanceProduct::Position position) {
    using PerformanceProduct::Position;
    switch (position) {
        case Position::TopMiddle:
            return ImVec2(0.5f, 0.0f);
        case Position::TopRight:
            return ImVec2(1.0f, 0.0f);
        case Position::LeftMiddle:
            return ImVec2(0.0f, 0.5f);
        case Position::RightMiddle:
            return ImVec2(1.0f, 0.5f);
        case Position::BottomLeft:
            return ImVec2(0.0f, 1.0f);
        case Position::BottomMiddle:
            return ImVec2(0.5f, 1.0f);
        case Position::BottomRight:
            return ImVec2(1.0f, 1.0f);
        case Position::Custom:
            return ImVec2(0.5f, 0.5f);
        case Position::TopLeft:
        default:
            return ImVec2(0.0f, 0.0f);
    }
}

PerformancePanelRect RenderPerformancePanelPreview(const ImVec2& screenMinimum, const ImVec2& screenMaximum) {
    const PerformanceProduct::State& state = PerformanceProduct::state;
    const bool compact = state.layout == PerformanceProduct::Layout::Compact;
    const bool turned = IsCompactSidePosition();
    const ImVec2 screen = screenMaximum - screenMinimum;
    const float scale = screen.x / (std::max)(1.0f, ImGui::GetIO().DisplaySize.x);
    const ImVec2 margin(kScreenMargin * scale, kScreenMargin * scale);
    // The panel's size when it was last drawn, and the scale it had.
    static ImVec2 size;
    static float sizeScale = 0.0f;
    static bool sizeIsCompact = false;
    if (sizeScale <= 0.0f || sizeIsCompact != compact) {
        size = compact ? ImVec2(220.0f, 34.0f) : ImVec2(kPanelWidth, 240.0f);
        sizeScale = 1.0f;
    }
    size *= scale / sizeScale;
    sizeScale = scale;
    sizeIsCompact = compact;
    const ImVec2 half = (turned ? ImVec2(size.y, size.x) : size) * 0.5f;

    ImVec2 center;
    if (state.position == PerformanceProduct::Position::Custom) {
        center = screenMinimum + ImVec2(state.customSpot.x, state.customSpot.y) * screen;
    } else {
        const ImVec2 anchor = PerformancePanelAnchor(state.position);
        center = screenMinimum + half + margin + (screen - half * 2.0f - margin * 2.0f) * anchor;
    }
    center = ImMax(screenMinimum + half + margin, ImMin(center, screenMaximum - half - margin));

    // A turned panel is laid out level in the middle of the screen, where
    // nothing clips it, and then turned into its place.
    const ImVec2 layoutCenter = turned ? (screenMinimum + screenMaximum) * 0.5f : center;
    g_scale = scale;
    const ImVec2 cursor = ImGui::GetCursorScreenPos();
    ImGui::SetCursorScreenPos(ImFloor(layoutCenter - size * 0.5f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, PanelPadding());
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, PanelSpacing());
    ImGui::PushFont(nullptr, Scaled(ImGui::GetStyle().FontSizeBase));
    constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings;
    const ImGuiChildFlags fitting = ImGuiChildFlags_AutoResizeY | (compact ? ImGuiChildFlags_AutoResizeX : 0);
    ImGui::BeginChild("##performancePanelPreview", ImVec2(compact ? 0.0f : Px(kPanelWidth), 0.0f), fitting | ImGuiChildFlags_AlwaysUseWindowPadding, flags);
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    // PushHudStyle's surface. ImGui would draw a child's own under what the
    // page draws after it, and leave it level when the panel turns.
    const float rounding = Scaled(OverlayMenuTheme::Metrics::WindowRounding);
    const ImVec2 edge(0.5f, 0.5f);
    window->DrawList->PushClipRect(window->OuterRectClipped.Min, window->OuterRectClipped.Max);
    window->DrawList->AddRectFilled(window->Pos, window->Pos + window->Size, ImGui::GetColorU32(Palette::WindowBg, UiColor::Clamp01(state.opacity)), rounding);
    window->DrawList->AddRect(window->Pos + edge, window->Pos + window->Size - edge, ImGui::GetColorU32(IM_COL32(255, 255, 255, 26)), rounding);
    window->DrawList->PopClipRect();
    DrawPanel(SetupNumbers());
    size = window->DC.CursorMaxPos + window->WindowPadding - window->Pos;
    if (!compact) size.x = Px(kPanelWidth);
    ImGui::EndChild();
    ImGui::PopFont();
    ImGui::PopStyleVar(2);
    ImGui::SetCursorScreenPos(cursor);
    g_scale = 1.0f;

    if (turned) RotateCompactSideOverlay(window, screenMinimum, screen, margin.x);
    return {center - half, center + half};
}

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

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const ImVec2 workPosition = viewport->WorkPos;
    const ImVec2 workSize = viewport->WorkSize;
    constexpr float margin = kScreenMargin;

    const ImVec2 anchor = PerformancePanelAnchor(PerformanceProduct::state.position);
    ImVec2 position = workPosition + ImVec2(margin, margin) + (workSize - ImVec2(margin, margin) * 2.0f) * anchor;
    if (PerformanceProduct::state.position == PerformanceProduct::Position::Custom) position = OverlayPlacement::Center(PerformanceProduct::state.customSpot, g_panelSize);
    ImGui::SetNextWindowPos(position, ImGuiCond_Always, anchor);
    if (PerformanceProduct::state.layout != PerformanceProduct::Layout::Compact) {
        const float panelWidth = ExpandedPanelWidth();
        ImGui::SetNextWindowSizeConstraints(ImVec2(panelWidth, 0.0f), ImVec2(panelWidth, workSize.y - margin * 2.0f));
    }
    UiWidgets::PushHudStyle("WolperPerformanceOverlay", PerformanceProduct::state.opacity, PanelPadding());
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, PanelSpacing());

    constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing;
    ImGuiWindow* overlayWindow = nullptr;
    if (ImGui::Begin("##WolperPerformanceOverlay", nullptr, flags)) {
        overlayWindow = ImGui::GetCurrentWindow();
        if (moving) {
            DrawPanel(SetupNumbers());
        } else {
            DrawPanel(PerformanceMonitor::GetSnapshot());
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
