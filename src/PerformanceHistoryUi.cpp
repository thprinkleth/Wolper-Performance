#include "PerformanceHistoryUi.h"

#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "ext/imgui/imgui.h"
#include "Features/MatchHistory.h"
#include "src/Overlay/OverlayMenuTheme.h"
#include "src/Overlay/UiColor.h"
#include "src/Overlay/UiFeedback.h"
#include "src/Overlay/UiWidgets.h"
#include "src/PerformanceState.h"
#include "src/State/StreamerMode.h"

namespace {
    namespace Palette = OverlayMenuTheme::Palette;
    using MatchHistory::Event;
    using MatchHistory::EventKind;
    using MatchHistory::Record;
    using MatchHistory::Timeline;
    using PerformanceProduct::BoostProfile;
    using PerformanceProduct::HistorySeries;
    using UiColor::ScaleAlpha;
    using UiColor::WithAlpha;
    using UiWidgets::Tone;

    constexpr float kLineThickness = 1.6f;
    constexpr float kDotRadius = 2.6f;
    // Dots mark each match while the graph is sparse enough to tell them apart.
    constexpr std::size_t kDottedMatchLimit = 60;

    // The match the detail card shows, by finish time; zero shows the newest.
    std::int64_t g_selectedMatch = 0;

    // A match's delete button asks for a second click within this time.
    constexpr double kDeleteConfirmSeconds = 2.0;
    // The match whose delete button was clicked once, by finish time, and when.
    std::int64_t g_armedDelete = 0;
    double g_armedDeleteAt = 0.0;
    // The match whose files could not be deleted, by finish time.
    std::int64_t g_deleteFailed = 0;

    ImU32 Faded(const ImU32 color) {
        return ScaleAlpha(color, ImGui::GetStyle().Alpha);
    }

    ImU32 Accent() {
        return UiWidgets::ToneColor(Tone::Accent);
    }

    float SmallFontSize() {
        return std::round(ImGui::GetFontSize() * 0.85f);
    }

    float TextWidth(const char* text, const bool strong = false, const float size = 0.0f) {
        ImFont* font = strong ? OverlayMenuTheme::StrongFont() : ImGui::GetFont();
        return font->CalcTextSizeA(size > 0.0f ? size : ImGui::GetFontSize(), FLT_MAX, 0.0f, text).x;
    }

    void TextAt(ImDrawList* draw, const ImVec2 position, const char* text, const ImU32 color, const bool strong = false, const float size = 0.0f) {
        ImFont* font = strong ? OverlayMenuTheme::StrongFont() : ImGui::GetFont();
        draw->AddText(font, size > 0.0f ? size : ImGui::GetFontSize(), position, Faded(color), text);
    }

    std::string Date(const std::int64_t unix, const char* format) {
        const std::time_t time = static_cast<std::time_t>(unix);
        std::tm local{};
        char buffer[48];
        if (unix <= 0 || localtime_s(&local, &time) != 0 || !std::strftime(buffer, sizeof(buffer), format, &local)) return "Date unknown";
        return buffer;
    }

    // m:ss, with tenths when asked for.
    std::string Duration(const double seconds, const bool tenths = false) {
        const double clamped = std::clamp(seconds, 0.0, 864000.0);
        const int whole = static_cast<int>(clamped);
        char buffer[32];
        if (tenths) {
            std::snprintf(buffer, sizeof(buffer), "%d:%02d.%d", whole / 60, whole % 60, static_cast<int>((clamped - whole) * 10.0));
        } else {
            std::snprintf(buffer, sizeof(buffer), "%d:%02d", whole / 60, whole % 60);
        }
        return buffer;
    }

    constexpr BoostProfile kProfiles[] = {BoostProfile::Off, BoostProfile::Minimal, BoostProfile::Recommended, BoostProfile::Maximum, BoostProfile::Custom};

    const char* ProfileName(const BoostProfile profile) {
        switch (profile) {
            case BoostProfile::Minimal:
                return "Minimal";
            case BoostProfile::Recommended:
                return "Recommended";
            case BoostProfile::Maximum:
                return "Maximum";
            case BoostProfile::Custom:
                return "Custom";
            default:
                return "Off";
        }
    }

    // Profiles brighten with what they change; Custom stands apart.
    ImU32 ProfileColor(const BoostProfile profile) {
        switch (profile) {
            case BoostProfile::Minimal:
                return WithAlpha(Accent(), 90);
            case BoostProfile::Recommended:
                return WithAlpha(Accent(), 150);
            case BoostProfile::Maximum:
                return Accent();
            case BoostProfile::Custom:
                return Palette::Info;
            default:
                return Palette::Raised;
        }
    }

    // Rates are relative to the monitor the match was played on. Matches from
    // before that saved 240, 120, and 60 a second as the same steps.
    const char* RateText(const PerformanceProduct::UpdateRate rate) {
        switch (rate) {
            case PerformanceProduct::UpdateRate::Monitor:
                return "at the monitor's rate";
            case PerformanceProduct::UpdateRate::Half:
                return "at half the monitor's rate";
            case PerformanceProduct::UpdateRate::Quarter:
                return "at a quarter of the monitor's rate";
            default:
                return "every frame";
        }
    }

    // Lines of one unit share a track; the FPS track holds three.
    enum class Track {
        Fps,
        WorstFrame,
        Hitches,
        Stability,
        Ping,
        Memory,
    };

    struct TrackInfo {
        Track track;
        const char* label;
        float heightEm;
    };

    constexpr TrackInfo kTracks[] = {
        {Track::Fps, "FPS", 9.0f}, {Track::WorstFrame, "Worst frame", 3.4f}, {Track::Hitches, "Hitches per minute", 3.4f}, {Track::Stability, "Stability", 3.4f}, {Track::Ping, "Average ping", 3.4f}, {Track::Memory, "Peak memory", 3.4f},
    };

    struct Series {
        const char* label;
        Track track;
        Tone tone;
        bool HistorySeries::* shown;
        double (*value)(const Record&);
        const char* format;
    };

    double HitchesPerMinute(const Record& r) {
        return r.seconds > 0.0 ? r.hitch33Count * 60.0 / r.seconds : 0.0;
    }

    constexpr Series kSeries[] = {
        {"Average FPS", Track::Fps, Tone::Accent, &HistorySeries::averageFps, [](const Record& r) { return r.averageFps; }, "%.0f"},
        {"1% low", Track::Fps, Tone::Success, &HistorySeries::onePercentLow, [](const Record& r) { return r.onePercentLow; }, "%.0f"},
        {"0.1% low", Track::Fps, Tone::Info, &HistorySeries::pointOnePercentLow, [](const Record& r) { return r.pointOnePercentLow; }, "%.0f"},
        {"Worst frame", Track::WorstFrame, Tone::Warning, &HistorySeries::worstFrame, [](const Record& r) { return r.worstFrameMs; }, "%.0f ms"},
        {"Hitches", Track::Hitches, Tone::Danger, &HistorySeries::hitches, HitchesPerMinute, "%.1f / min"},
        {"Stability", Track::Stability, Tone::Neutral, &HistorySeries::stability, [](const Record& r) { return r.stabilityPercent; }, "%.0f%%"},
        {"Ping", Track::Ping, Tone::Info, &HistorySeries::ping, [](const Record& r) { return r.averagePingMs; }, "%.0f ms"},
        {"Memory", Track::Memory, Tone::Neutral, &HistorySeries::memory, [](const Record& r) { return r.peakMemoryMb / 1024.0; }, "%.1f GB"},
    };

    float ChipWidth(const char* label) {
        return std::round(ImGui::CalcTextSize(label).x + ImGui::GetFontSize() * 2.3f);
    }

    // Legend entry that switches its line on and off.
    void SeriesChip(const char* label, const ImU32 color, bool* shown) {
        ImGui::PushID(label);
        const ImVec2 size(ChipWidth(label), ImGui::GetFrameHeight());
        const ImVec2 position = ImGui::GetCursorScreenPos();
        const bool pressed = ImGui::InvisibleButton("##chip", size);
        const bool hovered = ImGui::IsItemHovered();
        if (ImGui::IsItemActivated()) UiFeedback::Play(*shown ? UiFeedback::Sound::ToggleOff : UiFeedback::Sound::ToggleOn);
        if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (pressed) *shown = !*shown;

        const ImVec2 maximum(position.x + size.x, position.y + size.y);
        ImDrawList* draw = ImGui::GetWindowDrawList();
        constexpr float rounding = OverlayMenuTheme::Metrics::ControlRounding;
        draw->AddRectFilled(position, maximum, Faded(hovered ? Palette::FillHover : Palette::Fill), rounding);
        constexpr float dot = 4.0f;
        const ImVec2 center(position.x + ImGui::GetFontSize() * 0.85f, position.y + size.y * 0.5f);
        if (*shown) {
            draw->AddCircleFilled(center, dot, Faded(color), 16);
        } else {
            draw->AddCircle(center, dot - 0.5f, Faded(WithAlpha(color, 140)), 16, 1.2f);
        }
        const ImVec2 text(center.x + dot + ImGui::GetFontSize() * 0.45f, position.y + (size.y - ImGui::GetTextLineHeight()) * 0.5f);
        draw->AddText(text, Faded(*shown ? Palette::Text : Palette::TextFaint), label);
        ImGui::PopID();
    }

    // Chips wrap onto new lines as the width allows.
    void Legend() {
        HistorySeries& history = PerformanceProduct::state.history;
        const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
        const float spacing = ImGui::GetStyle().ItemSpacing.x;
        bool first = true;
        const auto place = [&](const char* label) {
            if (!first && ImGui::GetItemRectMax().x + spacing + ChipWidth(label) <= right) ImGui::SameLine();
            first = false;
        };
        for (const Series& series : kSeries) {
            place(series.label);
            SeriesChip(series.label, UiWidgets::ToneColor(series.tone), &(history.*series.shown));
        }
        place("Boost");
        SeriesChip("Boost", Accent(), &history.boost);
    }

    // Each match owns one column of the plot, in time order.
    struct MatchColumns {
        float left = 0.0f;
        float right = 0.0f;
        std::size_t count = 0;

        float Step() const {
            return count ? (right - left) / static_cast<float>(count) : 0.0f;
        }
        float X(const std::size_t index) const {
            return left + Step() * (static_cast<float>(index) + 0.5f);
        }
        // The column under `x`, or -1 outside the plot.
        int At(const float x) const {
            if (count == 0 || x < left || x >= right) return -1;
            return static_cast<int>(std::min<std::size_t>(count - 1, static_cast<std::size_t>((x - left) / Step())));
        }
    };

    double TrackCeiling(const Track track, const std::vector<const Series*>& lines, const std::vector<Record>& matches) {
        if (track == Track::Stability) return 100.0;
        double maximum = track == Track::Fps ? PerformanceProduct::state.targetFps : 0.0;
        for (const Series* series : lines) {
            for (const Record& match : matches)
                maximum = std::max(maximum, series->value(match));
        }
        return maximum > 0.0 ? maximum * 1.08 : 1.0;
    }

    // Lines of one unit, on a shared scale from zero to `ceiling`.
    void DrawTrack(ImDrawList* draw, const MatchColumns& columns, const float top, const float bottom, const char* label, const std::vector<const Series*>& lines, const std::vector<Record>& matches, const double ceiling, const int hovered, const bool targetLine) {
        const float smallSize = SmallFontSize();
        TextAt(draw, ImVec2(columns.left, top), label, Palette::TextFaint, true, smallSize);
        char scale[32];
        std::snprintf(scale, sizeof(scale), lines.front()->format, ceiling);
        TextAt(draw, ImVec2(columns.right - TextWidth(scale, false, smallSize), top), scale, Palette::TextFaint, false, smallSize);

        const float plotTop = top + smallSize + 6.0f;
        draw->AddLine(ImVec2(columns.left, bottom), ImVec2(columns.right, bottom), Faded(Palette::Border), 1.0f);
        const auto yOf = [&](const double value) { return bottom - static_cast<float>(std::clamp(value / ceiling, 0.0, 1.0)) * (bottom - plotTop); };
        if (targetLine) {
            const float targetY = yOf(PerformanceProduct::state.targetFps);
            draw->AddLine(ImVec2(columns.left, targetY), ImVec2(columns.right, targetY), Faded(WithAlpha(Accent(), 70)), 1.0f);
        }

        std::vector<ImVec2> points;
        points.reserve(matches.size());
        for (const Series* series : lines) {
            const ImU32 color = Faded(UiWidgets::ToneColor(series->tone));
            points.clear();
            for (std::size_t i = 0; i < matches.size(); ++i)
                points.emplace_back(columns.X(i), yOf(series->value(matches[i])));
            if (points.size() > 1) draw->AddPolyline(points.data(), static_cast<int>(points.size()), color, ImDrawFlags_None, kLineThickness);
            if (points.size() <= kDottedMatchLimit) {
                for (const ImVec2& point : points)
                    draw->AddCircleFilled(point, kDotRadius, color, 12);
            }
            if (hovered >= 0) draw->AddCircleFilled(points[static_cast<std::size_t>(hovered)], kDotRadius + 1.4f, color, 12);
        }
    }

    void DrawBoostStrip(ImDrawList* draw, const MatchColumns& columns, const float top, const float height, const std::vector<Record>& matches) {
        const float step = columns.Step();
        const float gap = step >= 4.0f ? 1.0f : 0.0f;
        for (std::size_t i = 0; i < matches.size(); ++i) {
            const float x = columns.left + step * static_cast<float>(i);
            draw->AddRectFilled(ImVec2(x + gap, top), ImVec2(std::max(x + gap + 1.0f, x + step - gap), top + height), Faded(ProfileColor(matches[i].boostProfile)), 1.0f);
        }
    }

    // Names each profile's colour under the strip.
    void DrawBoostKey(ImDrawList* draw, const ImVec2 position) {
        const float smallSize = SmallFontSize();
        float x = position.x;
        TextAt(draw, ImVec2(x, position.y), "Boost", Palette::TextFaint, true, smallSize);
        x += TextWidth("Boost", true, smallSize) + smallSize * 1.2f;
        for (const BoostProfile profile : kProfiles) {
            const float swatch = std::round(smallSize * 0.6f);
            const float y = position.y + std::round((smallSize - swatch) * 0.5f);
            draw->AddRectFilled(ImVec2(x, y), ImVec2(x + swatch, y + swatch), Faded(ProfileColor(profile)), 1.0f);
            x += swatch + smallSize * 0.4f;
            const char* name = ProfileName(profile);
            TextAt(draw, ImVec2(x, position.y), name, Palette::TextMuted, false, smallSize);
            x += TextWidth(name, false, smallSize) + smallSize;
        }
    }

    void DrawDateAxis(ImDrawList* draw, const MatchColumns& columns, const float y, const std::vector<Record>& matches) {
        const float smallSize = SmallFontSize();
        const float slot = TextWidth("00 Mmm", false, smallSize) * 1.6f;
        const std::size_t labels = std::clamp<std::size_t>(static_cast<std::size_t>((columns.right - columns.left) / slot), 1, matches.size());
        for (std::size_t k = 0; k < labels; ++k) {
            const std::size_t index = labels == 1 ? matches.size() - 1 : k * (matches.size() - 1) / (labels - 1);
            const std::string text = Date(matches[index].finishedAt, "%d %b");
            const float width = TextWidth(text.c_str(), false, smallSize);
            const float x = std::clamp(columns.X(index) - width * 0.5f, columns.left, columns.right - width);
            TextAt(draw, ImVec2(x, y), text.c_str(), Palette::TextFaint, false, smallSize);
        }
    }

    void MatchTooltip(const Record& r) {
        UiWidgets::BeginTooltip();
        ImGui::PushFont(OverlayMenuTheme::StrongFont(), 0.0f);
        ImGui::TextUnformatted(Date(r.finishedAt, "%d %b %Y, %H:%M").c_str());
        ImGui::PopFont();
        const ImVec4 muted = ImGui::ColorConvertU32ToFloat4(Palette::TextMuted);
        ImGui::TextColored(muted, "%s  /  %s  /  %s%s", r.map.empty() ? "Map unknown" : r.map.c_str(), r.champion.empty() ? "Champion unknown" : r.champion.c_str(), Duration(r.matchSeconds).c_str(), r.completed ? "" : "  /  Left early");
        ImGui::Text("Boost %s%s", ProfileName(r.boostProfile), r.boostChanged ? " (changed during the match)" : "");
        char highest[32] = "";
        if (r.highestFps > 0.0) std::snprintf(highest, sizeof(highest), "   Highest %.0f", r.highestFps);
        ImGui::Text("Average %.0f FPS%s   1%% low %.0f   0.1%% low %.0f", r.averageFps, highest, r.onePercentLow, r.pointOnePercentLow);
        ImGui::Text("Worst frame %.0f ms   %d hitches   Ping %.0f ms", r.worstFrameMs, r.hitch33Count, r.averagePingMs);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(Palette::TextFaint), "Click to show this match below.");
        UiWidgets::EndTooltip();
    }

    std::size_t SelectedIndex(const std::vector<Record>& matches) {
        for (std::size_t i = 0; i < matches.size(); ++i) {
            if (matches[i].finishedAt == g_selectedMatch) return i;
        }
        return matches.size() - 1;
    }

    // The tracks stack on a shared time axis, with the Boost strip and the
    // dates underneath. Pointing at a column shows that match, clicking it
    // chooses it for the detail card.
    void MatchGraph(const std::vector<Record>& matches) {
        const HistorySeries& history = PerformanceProduct::state.history;
        const float font = ImGui::GetFontSize();
        const float smallSize = SmallFontSize();

        struct ShownTrack {
            const TrackInfo* info;
            std::vector<const Series*> lines;
        };
        std::vector<ShownTrack> tracks;
        for (const TrackInfo& info : kTracks) {
            ShownTrack shown{&info, {}};
            for (const Series& series : kSeries) {
                if (series.track == info.track && history.*series.shown) shown.lines.push_back(&series);
            }
            if (!shown.lines.empty()) tracks.push_back(std::move(shown));
        }
        if (tracks.empty() && !history.boost) {
            UiWidgets::Notice(Tone::Neutral, "Nothing to show", "Turn on a line above.");
            return;
        }

        const float trackGap = std::round(font * 0.6f);
        const float stripHeight = 8.0f;
        const float keyHeight = smallSize + 6.0f;
        const float axisHeight = smallSize + 4.0f;
        float height = 0.0f;
        for (const ShownTrack& track : tracks)
            height += std::round(font * track.info->heightEm) + trackGap;
        if (history.boost) height += stripHeight + 6.0f + keyHeight;
        height += axisHeight;

        if (UiWidgets::BeginCard("historyGraph")) {
            const float width = std::max(1.0f, ImGui::GetContentRegionAvail().x);
            const ImVec2 origin = ImGui::GetCursorScreenPos();
            const bool clicked = ImGui::InvisibleButton("##plot", ImVec2(width, height));
            const MatchColumns columns{origin.x, origin.x + width, matches.size()};
            const int hovered = ImGui::IsItemHovered() ? columns.At(ImGui::GetMousePos().x) : -1;
            if (hovered >= 0) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (clicked && hovered >= 0) g_selectedMatch = matches[static_cast<std::size_t>(hovered)].finishedAt;

            ImDrawList* draw = ImGui::GetWindowDrawList();
            const float linesBottom = origin.y + height - axisHeight - (history.boost ? keyHeight + 6.0f : 0.0f);
            const float selectedX = columns.left + columns.Step() * static_cast<float>(SelectedIndex(matches));
            draw->AddRectFilled(ImVec2(selectedX, origin.y), ImVec2(selectedX + columns.Step(), linesBottom), Faded(WithAlpha(Accent(), 22)));

            float y = origin.y;
            for (const ShownTrack& track : tracks) {
                const float bottom = y + std::round(font * track.info->heightEm);
                DrawTrack(draw, columns, y, bottom, track.info->label, track.lines, matches, TrackCeiling(track.info->track, track.lines, matches), hovered, track.info->track == Track::Fps);
                y = bottom + trackGap;
            }
            if (history.boost) {
                DrawBoostStrip(draw, columns, y, stripHeight, matches);
                y += stripHeight + 6.0f;
                DrawBoostKey(draw, ImVec2(origin.x, y));
                y += keyHeight;
            }
            DrawDateAxis(draw, columns, y, matches);
            if (hovered >= 0) {
                const float x = columns.X(static_cast<std::size_t>(hovered));
                draw->AddLine(ImVec2(x, origin.y), ImVec2(x, linesBottom), Faded(WithAlpha(Palette::Text, 70)), 1.0f);
                MatchTooltip(matches[static_cast<std::size_t>(hovered)]);
            }
        }
        UiWidgets::EndCard();
    }

    // The Boost options a match ran with, as one sentence.
    std::string BoostSummary(const Record& r) {
        const PerformanceProduct::BoostSettings& b = r.boost;
        std::vector<std::string> parts;
        char text[64];
        if (b.dedicatedCore) {
            std::snprintf(text, sizeof(text), b.dedicatedCpu >= 0 ? "dedicated core on CPU %d" : "dedicated core", b.dedicatedCpu);
            parts.push_back(text);
        }
        if (b.dedicatedRenderCore) {
            std::snprintf(text, sizeof(text), b.dedicatedRenderCpu >= 0 ? "graphics core on CPU %d" : "graphics core", b.dedicatedRenderCpu);
            parts.push_back(text);
        }
        if (b.cacheCores) parts.push_back("game kept on the cores with extra cache");
        if (b.clearReservedCores) parts.push_back("other programs moved away");
        if (b.dedicatedCore && !b.avoidInterruptCores) parts.push_back("cores busy with devices allowed");
        if (b.hudRefresh != PerformanceProduct::UpdateRate::EveryFrame) parts.push_back(std::string("HUD ") + RateText(b.hudRefresh));
        if (b.hudAtScreenRate) parts.push_back("HUD redrawn once per screen refresh");
        if (b.reuseUnchangedHud) parts.push_back("unchanged HUD reused");
        if (b.reuseUnchangedHud && b.reuseHudPicture) parts.push_back("HUD picture reused");
        if (b.animationRate != PerformanceProduct::UpdateRate::EveryFrame) parts.push_back(std::string("other characters animate ") + RateText(b.animationRate));
        if (b.lightingRate != PerformanceProduct::UpdateRate::EveryFrame) parts.push_back(std::string("other characters' lighting ") + RateText(b.lightingRate));
        if (b.outOfSight) parts.push_back("things out of sight 30 times a second");
        if (b.ownHiddenBody) parts.push_back("own hidden body once per screen refresh");
        if (b.reuseBounds) parts.push_back("fewer size checks");
        if (b.ambientMapEffects) parts.push_back("decorative map effects 15 times a second");
        if (b.stripVisualClutter) parts.push_back("visual clutter stripped");
        if (b.skipDepthPrePass) parts.push_back("depth pre-pass skipped");
        switch (b.memoryCleanup) {
            case PerformanceProduct::MemoryCleanup::Rarely:
                parts.push_back("memory cleaned up every 5 minutes");
                break;
            case PerformanceProduct::MemoryCleanup::AfterMatch:
                parts.push_back("memory cleaned up after the match");
                break;
            case PerformanceProduct::MemoryCleanup::Smart:
                parts.push_back("memory cleaned up out of the fight");
                break;
            default:
                break;
        }
        if (b.fasterCleanup) parts.push_back("faster clean-up");
        if (b.fasterDecals) parts.push_back("faster decals");
        if (b.fastAllocator) parts.push_back("faster memory requests");
        if (b.keepTexturesLoaded) parts.push_back("textures kept loaded");
        if (b.gamePriority != PerformanceProduct::GamePriority::Default) parts.push_back(b.gamePriority == PerformanceProduct::GamePriority::High ? "high priority" : "above normal priority");
        if (b.fullSpeedInBackground) parts.push_back("full speed in the background");
        if (b.gameScheduling) parts.push_back("priority game scheduling");
        if (b.holdProcessor) parts.push_back("holds the CPU");
        if (b.backgroundUsageChecks) parts.push_back("usage checks in the background");
        if (b.fewerPopupChecks) parts.push_back("fewer typing pop-up checks");
        if (b.fewerMouseMessages) parts.push_back("fewer mouse messages");
        if (b.fewerBackgroundUpdates) parts.push_back("fewer background updates");
        if (b.fewerHelperJobs) parts.push_back("fewer helper-thread jobs");
        if (b.scriptCallCache) parts.push_back("faster script calls");
        if (b.scriptVariables) parts.push_back("faster script variables");
        if (b.fasterControllerPolling) parts.push_back("faster controller polling");
        if (b.fewerServerLookups) parts.push_back("fewer server lookups");
        if (b.fasterGpuSync) parts.push_back("faster graphics sync");
        if (b.d3d11StateCache) parts.push_back("DirectX 11 state cache");
        if (b.spinLocks) parts.push_back("faster thread locks");
        if (b.renderHandOff) parts.push_back("faster render hand-off");
        if (b.flipPresentation) parts.push_back("modern display mode");
        if (b.lowLatency) parts.push_back("low latency mode");
        if (b.asyncTick != PerformanceProduct::EngineSwitch::GameDefault) parts.push_back(b.asyncTick == PerformanceProduct::EngineSwitch::On ? "parallel game updates on" : "parallel game updates off");
        if (b.threadLag != PerformanceProduct::EngineSwitch::GameDefault) parts.push_back(b.threadLag == PerformanceProduct::EngineSwitch::On ? "drawing one frame behind on" : "drawing one frame behind off");
        if (b.fastEvents != PerformanceProduct::FastEvents::Off) {
            std::snprintf(text, sizeof(text), "fast wake-up for %s staying awake %.2f ms", b.fastEvents == PerformanceProduct::FastEvents::GameThread ? "the game thread" : "all threads", b.fastEventsAwakeMicroseconds / 1000.0);
            parts.push_back(text);
        }

        std::string summary = std::string("Boost ") + ProfileName(r.boostProfile) + ": ";
        if (parts.empty()) {
            summary += "the game ran as usual.";
        } else {
            for (std::size_t i = 0; i < parts.size(); ++i)
                summary += (i ? ", " : "") + parts[i];
            summary += ".";
        }
        if (r.boostChanged) summary += " Options changed during the match.";
        return summary;
    }

    // The match's date, with a button at the right that deletes the match
    // on a second click. Returns true once the delete is confirmed.
    bool MatchHeading(const Record& r) {
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float right = at.x + ImGui::GetContentRegionAvail().x;
        ImGui::AlignTextToFramePadding();
        ImGui::PushFont(OverlayMenuTheme::StrongFont(), 0.0f);
        ImGui::TextUnformatted(Date(r.finishedAt, "%d %b %Y, %H:%M").c_str());
        ImGui::PopFont();
        ImGui::SameLine();
        ImGui::SetCursorScreenPos(ImVec2(right - ImGui::GetFrameHeight(), at.y));

        const double now = ImGui::GetTime();
        if (g_armedDelete != 0 && now - g_armedDeleteAt > kDeleteConfirmSeconds) g_armedDelete = 0;
        const bool armed = g_armedDelete == r.finishedAt;
        if (!UiWidgets::IconButton("##deleteMatch", UiWidgets::Icon::Delete, armed ? "Click again to delete" : "Delete match", armed ? UiWidgets::ButtonKind::Danger : UiWidgets::ButtonKind::Secondary)) return false;
        if (!armed) {
            g_armedDelete = r.finishedAt;
            g_armedDeleteAt = now;
            return false;
        }
        g_armedDelete = 0;
        return true;
    }

    std::string SlowCauseText(const MatchHistory::SlowCause& cause) {
        using MatchHistory::SlowKind;
        if (cause.kind == SlowKind::CleanUp) return "Memory clean-up";
        std::string who = "The game";
        if (!cause.module.empty()) who = cause.module.substr(0, cause.module.rfind('.'));
        switch (cause.kind) {
            case SlowKind::WindowsInput:
                return who + " waiting on Windows input";
            case SlowKind::Waiting:
                return who + " waiting";
            case SlowKind::Files:
                return who + " using files";
            case SlowKind::WindowsMemory:
                return who + " getting memory from Windows";
            default:
                return who + " working";
        }
    }

    // The slow frames' count and cost, then the largest causes by their share
    // of that cost.
    std::string SlowFrameSummary(const MatchHistory::SlowFrames& slow) {
        constexpr std::size_t kShownCauses = 4;
        char text[96];
        std::snprintf(text, sizeof(text), "%d slow frames cost %.1f s", slow.count, slow.lostMs / 1000.0);
        std::string summary = text;
        for (std::size_t i = 0; i < slow.causes.size() && i < kShownCauses; ++i) {
            std::snprintf(text, sizeof(text), " %.0f%%", slow.causes[i].ms / slow.lostMs * 100.0);
            summary += "  /  " + SlowCauseText(slow.causes[i]) + text;
        }
        return summary;
    }

    void MatchSummary(const Record& r) {
        std::string detail = (r.map.empty() ? "Map unknown" : r.map) + "  /  " + (r.champion.empty() ? "Champion unknown" : r.champion) + "  /  " + Duration(r.matchSeconds);
        if (!r.completed) detail += "  /  Left early";
        UiWidgets::Caption(detail.c_str());
        char highest[32] = "";
        if (r.highestFps > 0.0) std::snprintf(highest, sizeof(highest), "  /  Highest %.0f", r.highestFps);
        char stats[256];
        std::snprintf(stats, sizeof(stats), "Average %.0f FPS%s  /  1%% low %.0f  /  0.1%% low %.0f  /  Worst frame %.0f ms  /  %d hitches  /  Ping %.0f ms  /  Memory %.1f GB peak", r.averageFps, highest, r.onePercentLow, r.pointOnePercentLow, r.worstFrameMs, r.hitch33Count, r.averagePingMs, r.peakMemoryMb / 1024.0);
        UiWidgets::Caption(stats);
        if (r.slowFrames.count > 0 && r.slowFrames.lostMs > 0.0) UiWidgets::Caption(SlowFrameSummary(r.slowFrames).c_str());
        UiWidgets::Caption(BoostSummary(r).c_str());
    }

    // The timeline of the match on show, read from its file when the choice
    // changes.
    Timeline g_timeline;
    std::int64_t g_timelineMatch = 0;
    bool g_timelineLoaded = false;

    // The part of the timeline on screen, in seconds; an empty range shows
    // the whole match.
    double g_zoomStart = 0.0;
    double g_zoomEnd = 0.0;
    // A left drag across the timeline picks the range to zoom into.
    bool g_selecting = false;
    float g_selectionStartX = 0.0f;

    constexpr double kMinimumZoomSeconds = 2.0;

    const Timeline* TimelineOf(const Record& r) {
        if (g_timelineMatch != r.finishedAt) {
            g_timelineMatch = r.finishedAt;
            g_timelineLoaded = MatchHistory::LoadTimeline(r, g_timeline);
            if (!g_timelineLoaded) g_timeline = {};
            g_zoomStart = 0.0;
            g_zoomEnd = 0.0;
            g_selecting = false;
        }
        return g_timelineLoaded ? &g_timeline : nullptr;
    }

    struct TimeAxis {
        float left;
        float right;
        double start;
        double end;

        float X(const double seconds) const {
            return left + static_cast<float>((seconds - start) / (end - start)) * (right - left);
        }
        double Seconds(const float x) const {
            return start + static_cast<double>((x - left) / (right - left)) * (end - start);
        }
    };

    // Keeps the zoom inside the match and no shorter than a few seconds.
    void SetZoom(const double start, const double end, const double total) {
        const double span = std::clamp(end - start, kMinimumZoomSeconds, total);
        if (span >= total) {
            g_zoomStart = 0.0;
            g_zoomEnd = 0.0;
            return;
        }
        g_zoomStart = std::clamp(start, 0.0, total - span);
        g_zoomEnd = g_zoomStart + span;
    }

    // The step between grid lines that gives about `lines` of them.
    double NiceStep(const double span, const int lines) {
        const double raw = std::max(span / lines, 1e-6);
        const double magnitude = std::pow(10.0, std::floor(std::log10(raw)));
        for (const double multiple : {1.0, 2.0, 2.5, 5.0, 10.0}) {
            if (multiple * magnitude >= raw) return multiple * magnitude;
        }
        return 10.0 * magnitude;
    }

    double TimeStep(const double span, const double lines) {
        static constexpr double kSteps[] = {0.5, 1.0, 2.0, 5.0, 10.0, 15.0, 30.0, 60.0, 120.0, 300.0, 600.0, 900.0, 1800.0, 3600.0};
        for (const double step : kSteps) {
            if (span / step <= lines) return step;
        }
        return 7200.0;
    }

    ImU32 EventColor(const Event& e) {
        switch (e.kind) {
            case EventKind::Hitch:
                return e.value >= 100.0f ? Palette::Danger : Palette::Warning;
            case EventKind::Background:
                return Palette::TextMuted;
            case EventKind::BoostChange:
                return Accent();
            case EventKind::Respawn:
                return Palette::Info;
            case EventKind::Kill:
                return e.value < 0.5f ? Accent() : e.value < 1.5f ? Palette::Success : Palette::Warning;
            case EventKind::Death:
                return Palette::Danger;
        }
        return Palette::TextMuted;
    }

    std::string EventText(const Event& e) {
        char text[64];
        switch (e.kind) {
            case EventKind::Hitch:
                std::snprintf(text, sizeof(text), "Hitch, a %.0f ms frame", e.value);
                return text;
            case EventKind::Background:
                std::snprintf(text, sizeof(text), "In the background for %.0f s", e.value);
                return text;
            case EventKind::BoostChange:
                return "Boost options changed";
            case EventKind::Respawn:
                return "Respawned";
            case EventKind::Kill:
            case EventKind::Death:
                if (StreamerMode::Enabled()) return e.kind == EventKind::Death ? "Died" : "Kill";
                return e.detail;
        }
        return {};
    }

    // Draws an event's mark with its bottom centre at `base`. A hitch is a
    // tick that grows with the frame time, a kill a triangle, a death a cross.
    void DrawEventMark(ImDrawList* draw, const Event& e, const ImVec2 base, const float size) {
        const ImU32 color = Faded(EventColor(e));
        const float half = size * 0.5f;
        switch (e.kind) {
            case EventKind::Hitch: {
                const float height = size * std::clamp(e.value / 100.0f, 0.35f, 1.0f);
                draw->AddLine(base, ImVec2(base.x, base.y - height), color, 1.5f);
                break;
            }
            case EventKind::Background:
                draw->AddRectFilled(ImVec2(base.x - 1.5f, base.y - size), ImVec2(base.x + 1.5f, base.y), color);
                break;
            case EventKind::BoostChange: {
                const ImVec2 center(base.x, base.y - half);
                const ImVec2 points[] = {ImVec2(center.x, center.y - half), ImVec2(center.x + half, center.y), ImVec2(center.x, center.y + half), ImVec2(center.x - half, center.y)};
                draw->AddConvexPolyFilled(points, 4, color);
                break;
            }
            case EventKind::Respawn:
                draw->AddCircleFilled(ImVec2(base.x, base.y - half), size * 0.4f, color, 12);
                break;
            case EventKind::Kill: {
                const ImVec2 points[] = {ImVec2(base.x, base.y - size), ImVec2(base.x + half, base.y), ImVec2(base.x - half, base.y)};
                draw->AddConvexPolyFilled(points, 3, color);
                break;
            }
            case EventKind::Death:
                draw->AddLine(ImVec2(base.x - half, base.y - size), ImVec2(base.x + half, base.y), color, 1.8f);
                draw->AddLine(ImVec2(base.x + half, base.y - size), ImVec2(base.x - half, base.y), color, 1.8f);
                break;
        }
    }

    // The key wraps onto more lines as the width needs and takes its own
    // space in the layout.
    void EventKey(const float markSize) {
        const float smallSize = SmallFontSize();
        struct Entry {
            Event sample;
            const char* name;
        };
        const Entry entries[] = {
            {{0.0f, EventKind::Kill, 0.0f, {}}, "Your kill"},
            {{0.0f, EventKind::Kill, 1.0f, {}}, "Enemy died"},
            {{0.0f, EventKind::Kill, 2.0f, {}}, "Ally died"},
            {{0.0f, EventKind::Death, 0.0f, {}}, "You died"},
            {{0.0f, EventKind::Hitch, 50.0f, {}}, "Hitch"},
            {{0.0f, EventKind::Respawn, 0.0f, {}}, "Respawned"},
            {{0.0f, EventKind::BoostChange, 0.0f, {}}, "Boost changed"},
            {{0.0f, EventKind::Background, 0.0f, {}}, "In the background"},
        };
        const float lineHeight = smallSize + 4.0f;
        const float width = std::max(1.0f, ImGui::GetContentRegionAvail().x);
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        ImDrawList* draw = ImGui::GetWindowDrawList();
        float x = origin.x;
        float y = origin.y;
        TextAt(draw, ImVec2(x, y), "Events", Palette::TextFaint, true, smallSize);
        x += TextWidth("Events", true, smallSize) + smallSize * 1.2f;
        for (const Entry& entry : entries) {
            const float entryWidth = markSize + smallSize * 0.4f + TextWidth(entry.name, false, smallSize);
            if (x > origin.x && x + entryWidth > origin.x + width) {
                x = origin.x;
                y += lineHeight;
            }
            DrawEventMark(draw, entry.sample, ImVec2(x + markSize * 0.5f, y + smallSize), markSize);
            x += markSize + smallSize * 0.4f;
            TextAt(draw, ImVec2(x, y), entry.name, Palette::TextMuted, false, smallSize);
            x += TextWidth(entry.name, false, smallSize) + smallSize;
        }
        ImGui::Dummy(ImVec2(width, y + lineHeight - origin.y));
    }

    // Header line of the timeline: its label, the range on screen, and a
    // button back to the whole match while zoomed in.
    void TimelineHeader(const double total) {
        const bool zoomed = g_zoomEnd > g_zoomStart;
        const float smallSize = SmallFontSize();
        const float frameHeight = ImGui::GetFrameHeight();
        const float width = ImGui::GetContentRegionAvail().x;
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImDrawList* draw = ImGui::GetWindowDrawList();
        const float textY = at.y + std::round((frameHeight - smallSize) * 0.5f);
        TextAt(draw, ImVec2(at.x, textY), "FPS over the match", Palette::TextFaint, true, smallSize);
        char range[64];
        if (zoomed) {
            std::snprintf(range, sizeof(range), "%s to %s of %s", Duration(g_zoomStart).c_str(), Duration(g_zoomEnd).c_str(), Duration(total).c_str());
        } else {
            std::snprintf(range, sizeof(range), "%s", Duration(total).c_str());
        }
        TextAt(draw, ImVec2(at.x + TextWidth("FPS over the match", true, smallSize) + smallSize, textY), range, Palette::TextMuted, false, smallSize);
        if (!zoomed) {
            ImGui::Dummy(ImVec2(width, frameHeight));
            return;
        }
        const ImVec2 buttonSize(ImGui::GetFontSize() * 5.5f, frameHeight);
        ImGui::SetCursorScreenPos(ImVec2(at.x + width - buttonSize.x, at.y));
        if (UiWidgets::Button("Show all", buttonSize)) {
            g_zoomStart = 0.0;
            g_zoomEnd = 0.0;
        }
    }

    // Reads the drag, wheel, and clicks on the timeline and moves the zoom.
    void TimelineInput(const TimeAxis& axis, const double total, const bool hovered, const bool active) {
        const ImGuiIO& io = ImGui::GetIO();
        const ImVec2 mouse = ImGui::GetMousePos();
        if (ImGui::IsItemActivated() && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            g_selecting = true;
            g_selectionStartX = mouse.x;
        }
        if (g_selecting && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            g_selecting = false;
            const float from = std::clamp(std::min(g_selectionStartX, mouse.x), axis.left, axis.right);
            const float to = std::clamp(std::max(g_selectionStartX, mouse.x), axis.left, axis.right);
            if (to - from >= 4.0f) SetZoom(axis.Seconds(from), axis.Seconds(to), total);
        }
        const bool zoomed = g_zoomEnd > g_zoomStart;
        if (active && zoomed && ImGui::IsMouseDown(ImGuiMouseButton_Right) && io.MouseDelta.x != 0.0f) {
            const double shift = -static_cast<double>(io.MouseDelta.x / (axis.right - axis.left)) * (axis.end - axis.start);
            SetZoom(axis.start + shift, axis.end + shift, total);
        }
        if (hovered && io.KeyCtrl && io.MouseWheel != 0.0f) {
            const double anchor = std::clamp(axis.Seconds(mouse.x), 0.0, total);
            const double span = std::clamp((axis.end - axis.start) * std::pow(0.8, static_cast<double>(io.MouseWheel)), kMinimumZoomSeconds, total);
            const double start = anchor - (anchor - axis.start) * span / (axis.end - axis.start);
            SetZoom(start, start + span, total);
        }
        if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            g_selecting = false;
            g_zoomStart = 0.0;
            g_zoomEnd = 0.0;
        }
    }

    // Stretches on screen, merged into groups once there are more of them
    // than pixels, so the graph stays quick on a long match.
    struct Column {
        float x = 0.0f;
        float mean = 0.0f;
        float low = 0.0f;
        float high = 0.0f;
        float worstMs = 0.0f;
    };

    std::vector<Column> MergeStretches(const Timeline& t, const TimeAxis& axis, const std::size_t first, const std::size_t last, const std::size_t per) {
        std::vector<Column> columns;
        columns.reserve((last - first) / per + 2);
        for (std::size_t i = first; i <= last; i += per) {
            const std::size_t end = std::min(last + 1, i + per);
            Column column;
            column.low = FLT_MAX;
            double sum = 0.0;
            for (std::size_t j = i; j < end; ++j) {
                const float fps = t.fps[j];
                sum += fps;
                column.low = std::min(column.low, fps);
                column.high = std::max(column.high, fps);
                column.worstMs = std::max(column.worstMs, t.worstMs[j]);
            }
            column.mean = static_cast<float>(sum / static_cast<double>(end - i));
            column.x = axis.X(static_cast<double>(i + end) * 0.5 * t.seconds);
            columns.push_back(column);
        }
        return columns;
    }

    // Average FPS of each stretch of the match with the slowest frame of the
    // stretch on the same scale, the events underneath, and a zoom that a
    // drag picks. Zoomed out, each pixel shows the spread of its stretches.
    void MatchTimeline(const Timeline& t) {
        const std::size_t count = t.fps.size();
        if (count < 2 || t.seconds <= 0.0) {
            UiWidgets::Caption("No timeline was saved for this match.");
            return;
        }
        const double bucket = t.seconds;
        const double total = static_cast<double>(count) * bucket;
        TimelineHeader(total);

        const float font = ImGui::GetFontSize();
        const float smallSize = SmallFontSize();
        const float axisWidth = std::round(TextWidth("0000", false, smallSize) + 8.0f);
        const float plotHeight = std::round(font * 15.0f);
        const float markSize = std::round(smallSize * 0.8f);
        const float eventsHeight = markSize + 6.0f;
        const float timeHeight = smallSize + 4.0f;
        const float width = std::max(axisWidth + 1.0f, ImGui::GetContentRegionAvail().x);
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        ImGui::InvisibleButton("##timeline", ImVec2(width, plotHeight + eventsHeight + timeHeight), ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
        const bool hovered = ImGui::IsItemHovered();
        const bool active = ImGui::IsItemActive();
        // Ctrl and the wheel zoom the timeline instead of scrolling the page.
        if (hovered && ImGui::GetIO().KeyCtrl) ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);

        const float plotLeft = origin.x + axisWidth;
        const float plotRight = origin.x + width;
        const float plotTop = origin.y;
        const float plotBottom = origin.y + plotHeight;
        const float stripBottom = plotBottom + eventsHeight;
        {
            const bool zoomed = g_zoomEnd > g_zoomStart;
            TimelineInput(TimeAxis{plotLeft, plotRight, zoomed ? g_zoomStart : 0.0, zoomed ? g_zoomEnd : total}, total, hovered, active);
        }
        const bool zoomed = g_zoomEnd > g_zoomStart;
        const TimeAxis axis{plotLeft, plotRight, zoomed ? g_zoomStart : 0.0, zoomed ? g_zoomEnd : total};
        const double span = axis.end - axis.start;

        const std::size_t first = static_cast<std::size_t>(std::clamp(std::floor(axis.start / bucket) - 1.0, 0.0, static_cast<double>(count - 1)));
        const std::size_t last = static_cast<std::size_t>(std::clamp(std::ceil(axis.end / bucket) + 1.0, 0.0, static_cast<double>(count - 1)));
        const std::size_t per = std::max<std::size_t>(1, static_cast<std::size_t>(std::ceil(static_cast<double>(last - first + 1) / static_cast<double>(plotRight - plotLeft))));
        const std::vector<Column> columns = MergeStretches(t, axis, first, last, per);
        const int targetFps = PerformanceProduct::state.targetFps;
        double ceiling = targetFps;
        for (const Column& column : columns)
            ceiling = std::max(ceiling, static_cast<double>(column.high));
        ceiling = ceiling > 0.0 ? ceiling * 1.08 : 1.0;
        const auto yOf = [&](const double value) { return plotBottom - static_cast<float>(std::clamp(value / ceiling, 0.0, 1.0)) * (plotBottom - plotTop); };

        ImDrawList* draw = ImGui::GetWindowDrawList();
        // Grid and axes.
        char label[32];
        const double fpsStep = NiceStep(ceiling, 4);
        for (double value = fpsStep; value < ceiling; value += fpsStep) {
            const float y = yOf(value);
            draw->AddLine(ImVec2(plotLeft, y), ImVec2(plotRight, y), Faded(Palette::Divider), 1.0f);
            std::snprintf(label, sizeof(label), "%.0f", value);
            TextAt(draw, ImVec2(plotLeft - 6.0f - TextWidth(label, false, smallSize), y - smallSize * 0.5f), label, Palette::TextFaint, false, smallSize);
        }
        draw->AddLine(ImVec2(plotLeft, plotBottom), ImVec2(plotRight, plotBottom), Faded(Palette::Border), 1.0f);
        const float timeY = stripBottom + 2.0f;
        const double timeStep = TimeStep(span, (plotRight - plotLeft) / (TextWidth("00:00.0", false, smallSize) * 1.8f));
        const bool tenths = timeStep < 1.0;
        for (double time = std::ceil(axis.start / timeStep) * timeStep; time <= axis.end; time += timeStep) {
            const float x = axis.X(time);
            draw->AddLine(ImVec2(x, plotTop), ImVec2(x, plotBottom), Faded(Palette::Divider), 1.0f);
            const std::string text = Duration(time, tenths);
            const float textWidth = TextWidth(text.c_str(), false, smallSize);
            TextAt(draw, ImVec2(std::clamp(x - textWidth * 0.5f, plotLeft, plotRight - textWidth), timeY), text.c_str(), Palette::TextFaint, false, smallSize);
        }

        // Lines.
        draw->PushClipRect(ImVec2(plotLeft, plotTop), ImVec2(plotRight, plotBottom), true);
        const float targetY = yOf(targetFps);
        draw->AddLine(ImVec2(plotLeft, targetY), ImVec2(plotRight, targetY), Faded(WithAlpha(Accent(), 70)), 1.0f);
        std::vector<ImVec2> points;
        points.reserve(columns.size());
        for (const Column& column : columns)
            points.emplace_back(column.x, yOf(column.worstMs > 0.0f ? 1000.0 / column.worstMs : 0.0));
        draw->AddPolyline(points.data(), static_cast<int>(points.size()), Faded(Palette::Warning), ImDrawFlags_None, 1.2f);
        points.clear();
        const ImU32 fill = Faded(WithAlpha(Accent(), 24));
        const ImU32 spread = Faded(WithAlpha(Accent(), 70));
        for (const Column& column : columns) {
            const ImVec2 point(column.x, yOf(column.mean));
            draw->AddLine(ImVec2(point.x, plotBottom), point, fill, 1.0f);
            if (per > 1) draw->AddLine(ImVec2(point.x, yOf(column.high)), ImVec2(point.x, yOf(column.low)), spread, 1.0f);
            points.push_back(point);
        }
        draw->AddPolyline(points.data(), static_cast<int>(points.size()), Faded(Accent()), ImDrawFlags_None, kLineThickness);
        for (const Event& e : t.events) {
            if (e.seconds < axis.start || e.seconds > axis.end) continue;
            if (e.kind != EventKind::Death && e.kind != EventKind::BoostChange && e.kind != EventKind::Respawn) continue;
            const float x = axis.X(e.seconds);
            draw->AddLine(ImVec2(x, plotTop), ImVec2(x, plotBottom), Faded(WithAlpha(EventColor(e), 70)), 1.0f);
        }
        draw->PopClipRect();

        // Events under the plot.
        draw->PushClipRect(ImVec2(plotLeft, plotBottom), ImVec2(plotRight, stripBottom), true);
        for (const Event& e : t.events) {
            if (e.seconds >= axis.start && e.seconds <= axis.end) DrawEventMark(draw, e, ImVec2(axis.X(e.seconds), stripBottom - 2.0f), markSize);
        }
        draw->PopClipRect();

        // The range being picked.
        const ImVec2 mouse = ImGui::GetMousePos();
        if (g_selecting && active) {
            const float from = std::clamp(std::min(g_selectionStartX, mouse.x), plotLeft, plotRight);
            const float to = std::clamp(std::max(g_selectionStartX, mouse.x), plotLeft, plotRight);
            draw->AddRectFilled(ImVec2(from, plotTop), ImVec2(to, plotBottom), Faded(WithAlpha(Accent(), 36)));
            draw->AddLine(ImVec2(from, plotTop), ImVec2(from, plotBottom), Faded(Accent()), 1.0f);
            draw->AddLine(ImVec2(to, plotTop), ImVec2(to, plotBottom), Faded(Accent()), 1.0f);
        }

        if (!hovered || mouse.x < plotLeft || mouse.x > plotRight) return;
        const double at = std::clamp(axis.Seconds(mouse.x), 0.0, total);
        const std::size_t index = std::min(count - 1, static_cast<std::size_t>(at / bucket));
        const std::size_t columnIndex = std::min(columns.size() - 1, (std::max(index, first) - first) / per);
        const Column& column = columns[columnIndex];
        draw->AddLine(ImVec2(column.x, plotTop), ImVec2(column.x, stripBottom), Faded(WithAlpha(Palette::Text, 70)), 1.0f);
        draw->AddCircleFilled(ImVec2(column.x, yOf(column.mean)), kDotRadius + 1.0f, Faded(Accent()), 12);
        UiWidgets::BeginTooltip();
        ImGui::PushFont(OverlayMenuTheme::StrongFont(), 0.0f);
        ImGui::TextUnformatted(Duration(static_cast<double>(index) * bucket, bucket < 1.0).c_str());
        ImGui::PopFont();
        if (per > 1) {
            ImGui::Text("Average %.0f FPS, from %.0f to %.0f", column.mean, column.low, column.high);
        } else {
            ImGui::Text("Average %.0f FPS", column.mean);
        }
        ImGui::Text("Slowest frame %.1f ms", column.worstMs);
        // Events within a few pixels of the pointer.
        const double reach = std::max(bucket * 0.5, span / (plotRight - plotLeft) * 3.0);
        int listed = 0;
        int more = 0;
        for (const Event& e : t.events) {
            if (std::fabs(e.seconds - at) > reach) continue;
            if (listed < 8) {
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(EventColor(e)), "%s", EventText(e).c_str());
                ++listed;
            } else {
                ++more;
            }
        }
        if (more) ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(Palette::TextMuted), "and %d more", more);
        UiWidgets::EndTooltip();
    }

    // Returns true when the player confirmed deleting the match.
    bool MatchDetail(const Record& r) {
        bool deleteMatch = false;
        if (UiWidgets::BeginCard("historyMatch")) {
            deleteMatch = MatchHeading(r);
            if (g_deleteFailed == r.finishedAt) UiWidgets::StatusLine(Tone::Danger, "Could not delete this match");
            MatchSummary(r);
            ImGui::Spacing();
            if (const Timeline* timeline = TimelineOf(r)) {
                MatchTimeline(*timeline);
                EventKey(std::round(SmallFontSize() * 0.8f));
            } else {
                UiWidgets::Caption("No timeline was saved for this match.");
            }
        }
        UiWidgets::EndCard();
        return deleteMatch;
    }

    // Shows the match that takes the deleted one's place in the graph, or
    // the newest when it was the newest.
    void DeleteMatch(const std::vector<Record>& matches, const std::size_t index) {
        const std::int64_t finishedAt = matches[index].finishedAt;
        if (!MatchHistory::Delete(matches[index])) {
            g_deleteFailed = finishedAt;
            return;
        }
        g_deleteFailed = 0;
        g_selectedMatch = index < matches.size() ? matches[index].finishedAt : 0;
    }

    void OpenFolder() {
        const std::filesystem::path directory = MatchHistory::Directory();
        if (directory.empty()) return;
        std::error_code error;
        std::filesystem::create_directories(directory, error);
        if (!error) ShellExecuteW(nullptr, L"open", directory.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    void MatchesToolbar(const std::vector<Record>& matches) {
        const float buttonWidth = ImGui::GetFontSize() * 6.5f;
        const ImVec2 buttonSize(buttonWidth, ImGui::GetFrameHeight());
        if (UiWidgets::Button("Open folder", buttonSize)) OpenFolder();
        ImGui::SameLine();
        if (UiWidgets::Button("Refresh", buttonSize)) MatchHistory::Reload();
        if (MatchHistory::Loading()) {
            UiWidgets::StatusLine(Tone::Neutral, "Reading saved matches", nullptr, true);
        } else if (!matches.empty()) {
            char text[96];
            std::snprintf(text, sizeof(text), "%zu %s since %s.", matches.size(), matches.size() == 1 ? "match" : "matches", Date(matches.front().finishedAt, "%d %b %Y").c_str());
            UiWidgets::Caption(text);
        }
        if (const std::size_t unreadable = MatchHistory::Unreadable()) {
            char text[64];
            std::snprintf(text, sizeof(text), "%zu %s could not be read.", unreadable, unreadable == 1 ? "file" : "files");
            UiWidgets::Caption(text);
        }
    }
} // namespace

namespace PerformanceHistoryUi {
    void Render() {
        UiWidgets::BeginSection("Saving");
        UiWidgets::SwitchRow("Save matches", &PerformanceProduct::state.saveMatches, "Short matches and the shooting range are skipped.");
        if (OverlayMenuTheme::BeginReveal("slowFrames", PerformanceProduct::state.saveMatches)) {
            UiWidgets::SwitchRow("Note what slows frames down", &PerformanceProduct::state.slowFrameCauses, "Saves what the game was busy with during each slow frame. Frames of usual length are left alone.");
            OverlayMenuTheme::EndReveal();
        }
        UiWidgets::EndSection();

        const std::vector<Record>& matches = MatchHistory::Matches();
        UiWidgets::SectionHeader("Matches");
        MatchesToolbar(matches);
        ImGui::Spacing();
        if (matches.empty()) {
            if (!MatchHistory::Loading()) UiWidgets::Notice(Tone::Neutral, "No saved matches yet", "Finished matches show up here.");
            return;
        }

        UiWidgets::SubHeader("Show");
        Legend();
        ImGui::Spacing();
        MatchGraph(matches);

        UiWidgets::SectionHeader("Match", "Drag across the graph to zoom in. Ctrl and scroll zooms at the pointer, the right button moves, and a double-click shows the whole match.");
        const std::size_t selected = SelectedIndex(matches);
        if (MatchDetail(matches[selected])) DeleteMatch(matches, selected);
    }
} // namespace PerformanceHistoryUi
