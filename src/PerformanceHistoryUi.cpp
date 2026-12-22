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
#include "src/Game/MapNames.h"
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
    using PerformanceProduct::BoostSettings;
    using PerformanceProduct::HistoryMetric;
    using PerformanceProduct::HistoryRange;
    using UiColor::ScaleAlpha;
    using UiColor::WithAlpha;
    using UiWidgets::Tone;

    constexpr float kLineThickness = 1.6f;
    constexpr float kDotRadius = 2.6f;
    constexpr float kDeleteHoldSeconds = 0.5f;

    // The match the page shows, by finish time; zero shows the newest.
    std::int64_t g_selectedMatch = 0;
    // The match whose files could not be deleted, by finish time.
    std::int64_t g_deleteFailed = 0;
    // The match under the pointer in the graph or the list, which the other
    // one lights up a frame later.
    std::int64_t g_hoveredMatch = 0;
    std::int64_t g_nextHoveredMatch = 0;
    // The list scrolls to a match chosen in the graph.
    bool g_scrollListToSelected = false;

    ImU32 Faded(const ImU32 color) {
        return ScaleAlpha(color, ImGui::GetStyle().Alpha);
    }

    ImU32 Accent() {
        return UiWidgets::ToneColor(Tone::Accent);
    }

    float SmallFontSize() {
        return std::round(ImGui::GetFontSize() * 0.86f);
    }

    float TextWidth(const char* text, const bool strong = false, const float size = 0.0f) {
        ImFont* font = strong ? OverlayMenuTheme::StrongFont() : ImGui::GetFont();
        return font->CalcTextSizeA(size > 0.0f ? size : ImGui::GetFontSize(), FLT_MAX, 0.0f, text).x;
    }

    void TextAt(ImDrawList* draw, const ImVec2 position, const char* text, const ImU32 color, const bool strong = false, const float size = 0.0f) {
        ImFont* font = strong ? OverlayMenuTheme::StrongFont() : ImGui::GetFont();
        draw->AddText(font, size > 0.0f ? size : ImGui::GetFontSize(), position, Faded(color), text);
    }

    // Text cut off at `right`.
    void ClippedTextAt(ImDrawList* draw, const ImVec2 position, const float right, const char* text, const ImU32 color, const bool strong = false, const float size = 0.0f) {
        if (right <= position.x) return;
        draw->PushClipRect(ImVec2(position.x, position.y - 2.0f), ImVec2(right, position.y + ImGui::GetFontSize() * 1.5f), true);
        TextAt(draw, position, text, color, strong, size);
        draw->PopClipRect();
    }

    bool LocalTime(const std::int64_t unix, std::tm& local) {
        const std::time_t time = static_cast<std::time_t>(unix);
        return unix > 0 && localtime_s(&local, &time) == 0;
    }

    std::string Date(const std::int64_t unix, const char* format) {
        std::tm local{};
        char buffer[48];
        if (!LocalTime(unix, local) || !std::strftime(buffer, sizeof(buffer), format, &local)) return "Date unknown";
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

    // A whole number with its thousands set apart: 1,642.
    std::string Grouped(const double value) {
        std::string digits = std::to_string(static_cast<long long>(std::llround(std::clamp(value, 0.0, 1e12))));
        for (int at = static_cast<int>(digits.size()) - 3; at > 0; at -= 3)
            digits.insert(static_cast<std::size_t>(at), ",");
        return digits;
    }

    const char* ChampionName(const Record& r) {
        return r.champion.empty() ? "Champion unknown" : r.champion.c_str();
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

    // Profiles brighten with what they change; Custom is grey beside them.
    ImU32 ProfileColor(const BoostProfile profile) {
        switch (profile) {
            case BoostProfile::Minimal:
                return WithAlpha(Accent(), 90);
            case BoostProfile::Recommended:
                return WithAlpha(Accent(), 150);
            case BoostProfile::Maximum:
                return Accent();
            case BoostProfile::Custom:
                return Palette::TextMuted;
            default:
                return Palette::Raised;
        }
    }

    // A number that differs between two matches finished on different days.
    int DayOf(const std::int64_t unix) {
        std::tm local{};
        return LocalTime(unix, local) ? local.tm_year * 400 + local.tm_yday : 0;
    }

    double HitchesPerMinute(const Record& r) {
        return r.seconds > 0.0 ? r.hitch33Count * 60.0 / r.seconds : 0.0;
    }

    // What the graph and the list compare the matches by, in the order of
    // HistoryMetric.
    struct Metric {
        const char* tab;
        const char* title;
        double (*value)(const Record&);
        // How the number is written, or null for a grouped whole number.
        const char* number;
        const char* unit;
        // The graph's scale carries the unit where the title does not name it.
        bool unitOnScale;
    };

    constexpr Metric kMetrics[] = {
        {"FPS", "FPS of each match", [](const Record& r) { return r.averageFps; }, nullptr, "FPS", false},
        {"Worst frame", "Worst frame of each match", [](const Record& r) { return r.worstFrameMs; }, nullptr, "ms", true},
        {"Hitches", "Hitches a minute in each match", HitchesPerMinute, "%.1f", "a minute", false},
        {"Stability", "Stability of each match", [](const Record& r) { return r.stabilityPercent; }, nullptr, "%", true},
        {"Ping", "Average ping of each match", [](const Record& r) { return r.averagePingMs; }, nullptr, "ms", true},
        {"Memory", "Peak memory of each match", [](const Record& r) { return r.peakMemoryMb / 1024.0; }, "%.1f", "GB", true},
    };

    const Metric& ShownMetric() {
        return kMetrics[std::clamp(static_cast<int>(PerformanceProduct::state.historyMetric), 0, static_cast<int>(IM_ARRAYSIZE(kMetrics)) - 1)];
    }

    std::string MetricNumber(const Metric& metric, const double value) {
        if (!metric.number) return Grouped(value);
        char text[32];
        std::snprintf(text, sizeof(text), metric.number, value);
        return text;
    }

    std::string MetricText(const Metric& metric, const double value) {
        return MetricNumber(metric, value) + (metric.unit[0] == '%' ? "" : " ") + metric.unit;
    }

    std::size_t SelectedIndex(const std::vector<Record>& matches) {
        for (std::size_t i = 0; i < matches.size(); ++i) {
            if (matches[i].finishedAt == g_selectedMatch) return i;
        }
        return matches.size() - 1;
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

    // ---- Every match ----------------------------------------------------

    // Each match on the graph owns one column, in time order.
    struct MatchColumns {
        float left = 0.0f;
        float step = 0.0f;
        std::size_t first = 0;
        std::size_t count = 0;

        float Left(const std::size_t column) const {
            return left + step * static_cast<float>(column);
        }
        // The column under `x`, or -1 outside them.
        int At(const float x) const {
            if (count == 0 || x < left || x >= left + step * static_cast<float>(count)) return -1;
            return static_cast<int>(std::min<std::size_t>(count - 1, static_cast<std::size_t>((x - left) / step)));
        }
    };

    // Matches newer than the last one on the graph, which stays on the newest
    // until an older match is chosen.
    std::size_t g_graphNewer = 0;

    // The stretch of matches the graph shows: the newest of the chosen range,
    // moved back as far as it takes to hold the chosen match.
    void ShownStretch(const std::size_t total, const std::size_t selected, std::size_t& first, std::size_t& count) {
        const HistoryRange range = PerformanceProduct::state.historyRange;
        count = range == HistoryRange::All ? total : std::min<std::size_t>(total, range == HistoryRange::Last30 ? 30 : 100);
        g_graphNewer = std::min(g_graphNewer, total - count);
        const std::size_t last = total - 1 - g_graphNewer;
        if (selected > last) {
            g_graphNewer = total - 1 - selected;
        } else if (selected + count <= last) {
            g_graphNewer = total - count - selected;
        }
        first = total - g_graphNewer - count;
    }

    // The choice of what to compare on the left and of how many matches on
    // the right.
    void GraphChoices(const std::size_t total) {
        PerformanceProduct::State& state = PerformanceProduct::state;
        UiWidgets::Segment metrics[IM_ARRAYSIZE(kMetrics)];
        for (int i = 0; i < IM_ARRAYSIZE(kMetrics); ++i)
            metrics[i].label = kMetrics[i].tab;
        static constexpr UiWidgets::Segment kRanges[] = {{"Last 30"}, {"Last 100"}, {"All"}};

        const float available = ImGui::GetContentRegionAvail().x;
        const float gap = ImGui::GetFontSize();
        const bool ranged = total > 30;
        const float rangeWidth = ranged ? UiWidgets::SegmentedWidth(kRanges, IM_ARRAYSIZE(kRanges)) : 0.0f;
        const float metricWidth = UiWidgets::SegmentedWidth(metrics, IM_ARRAYSIZE(metrics));
        const float beside = available - (ranged ? rangeWidth + gap : 0.0f);

        const float left = ImGui::GetCursorPosX();
        int metric = static_cast<int>(state.historyMetric);
        if (UiWidgets::Segmented("historyMetric", metrics, IM_ARRAYSIZE(metrics), &metric, std::min(metricWidth, beside))) state.historyMetric = static_cast<HistoryMetric>(metric);
        if (!ranged) return;
        ImGui::SameLine();
        ImGui::SetCursorPosX(left + available - rangeWidth);
        int range = static_cast<int>(state.historyRange);
        if (UiWidgets::Segmented("historyRange", kRanges, IM_ARRAYSIZE(kRanges), &range, rangeWidth)) state.historyRange = static_cast<HistoryRange>(range);
    }

    void GraphTooltip(const Record& r, const Metric& metric, const bool fps) {
        UiWidgets::BeginTooltip();
        ImGui::PushFont(OverlayMenuTheme::StrongFont(), 0.0f);
        ImGui::TextUnformatted(Date(r.finishedAt, "%d %b %Y, %H:%M").c_str());
        ImGui::PopFont();
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(Palette::TextMuted), "%s on %s", ChampionName(r), MapNames::Display(r.map).c_str());
        if (fps) {
            ImGui::Text("Average %s FPS", Grouped(r.averageFps).c_str());
            ImGui::Text("1%% low %s", Grouped(r.onePercentLow).c_str());
            ImGui::Text("0.1%% low %s", Grouped(r.pointOnePercentLow).c_str());
        } else {
            ImGui::Text("%s %s", metric.tab, MetricText(metric, metric.value(r)).c_str());
        }
        UiWidgets::EndTooltip();
    }

    // The Boost profiles of the matches on the graph.
    struct ShownProfiles {
        bool present[IM_ARRAYSIZE(kProfiles)] = {};
        // More than one, so each match is marked with its own.
        bool mixed = false;
    };

    ShownProfiles ProfilesOn(const std::vector<Record>& matches, const MatchColumns& columns) {
        ShownProfiles shown;
        int count = 0;
        for (std::size_t i = 0; i < columns.count; ++i) {
            for (int p = 0; p < IM_ARRAYSIZE(kProfiles); ++p) {
                if (matches[columns.first + i].boostProfile != kProfiles[p] || shown.present[p]) continue;
                shown.present[p] = true;
                ++count;
            }
        }
        shown.mixed = count > 1;
        return shown;
    }

    // Names the marks of the FPS graph, then the Boost profiles of the
    // matches on it, on a second line when one is too short.
    void GraphKey(const ShownProfiles& profiles, const bool fps) {
        const float smallSize = SmallFontSize();
        const float gap = std::round(smallSize * 0.45f);
        const float between = smallSize * 1.1f;
        const float swatch = std::round(smallSize * 0.6f);
        const float profileSwatch = profiles.mixed ? swatch + gap : 0.0f;

        float boostWidth = TextWidth("Boost", true, smallSize) + between;
        for (int p = 0; p < IM_ARRAYSIZE(kProfiles); ++p) {
            if (profiles.present[p]) boostWidth += profileSwatch + TextWidth(ProfileName(kProfiles[p]), false, smallSize) + between;
        }
        boostWidth -= between;

        struct Mark {
            const char* name;
            ImU32 color;
            bool bar;
        };
        const Mark marks[] = {{"Average", Palette::Raised, true}, {"1% low", Palette::Text, false}, {"0.1% low", Palette::TextMuted, false}};
        float marksWidth = 0.0f;
        if (fps) {
            for (const Mark& mark : marks)
                marksWidth += swatch + gap + TextWidth(mark.name, false, smallSize) + between;
        }

        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        const float lineHeight = smallSize + 4.0f;
        ImDrawList* draw = ImGui::GetWindowDrawList();
        float x = origin.x;
        float y = origin.y;
        if (fps) {
            for (const Mark& mark : marks) {
                const float middle = y + smallSize * 0.5f;
                if (mark.bar) {
                    draw->AddRectFilled(ImVec2(x, middle - swatch * 0.5f), ImVec2(x + swatch, middle + swatch * 0.5f), Faded(mark.color), 1.0f);
                } else {
                    draw->AddRectFilled(ImVec2(x, middle - 1.0f), ImVec2(x + swatch, middle + 1.0f), Faded(mark.color));
                }
                x += swatch + gap;
                TextAt(draw, ImVec2(x, y), mark.name, Palette::TextMuted, false, smallSize);
                x += TextWidth(mark.name, false, smallSize) + between;
            }
        }
        if (marksWidth + boostWidth > width) {
            y += lineHeight;
            x = origin.x;
        } else {
            x = origin.x + width - boostWidth;
        }
        TextAt(draw, ImVec2(x, y), "Boost", Palette::TextFaint, true, smallSize);
        x += TextWidth("Boost", true, smallSize) + between;
        for (int p = 0; p < IM_ARRAYSIZE(kProfiles); ++p) {
            if (!profiles.present[p]) continue;
            if (profiles.mixed) {
                const float top = y + std::round((smallSize - swatch) * 0.5f);
                draw->AddRectFilled(ImVec2(x, top), ImVec2(x + swatch, top + swatch), Faded(ProfileColor(kProfiles[p])), 1.0f);
                x += profileSwatch;
            }
            TextAt(draw, ImVec2(x, y), ProfileName(kProfiles[p]), Palette::TextMuted, false, smallSize);
            x += TextWidth(ProfileName(kProfiles[p]), false, smallSize) + between;
        }
        ImGui::Dummy(ImVec2(width, y + lineHeight - origin.y));
    }

    // A tick where each day starts, and the date beside it where there is
    // room. The newest days get theirs first.
    void GraphDates(ImDrawList* draw, const std::vector<Record>& matches, const MatchColumns& columns, const float top, const float y) {
        const float smallSize = SmallFontSize();
        float free = columns.Left(columns.count);
        for (std::size_t i = columns.count; i-- > 0;) {
            const std::int64_t finishedAt = matches[columns.first + i].finishedAt;
            if (i > 0 && DayOf(matches[columns.first + i - 1].finishedAt) == DayOf(finishedAt)) continue;
            const std::string text = Date(finishedAt, "%d %b");
            const float x = columns.Left(i);
            const float textLeft = x + (i > 0 ? 5.0f : 0.0f);
            const bool labelled = textLeft + TextWidth(text.c_str(), false, smallSize) <= free;
            if (i > 0) draw->AddLine(ImVec2(x, top), ImVec2(x, labelled ? y + smallSize : y - 2.0f), Faded(Palette::Border), 1.0f);
            if (!labelled) continue;
            TextAt(draw, ImVec2(textLeft, y), text.c_str(), Palette::TextFaint, false, smallSize);
            free = x - smallSize * 0.6f;
        }
    }

    // One bar for each match, oldest on the left, with its date underneath
    // and, where the matches ran on different Boost profiles, a mark of its
    // own. The FPS graph marks each match's lows on its bar. Pointing at a
    // bar names the match and clicking chooses it.
    void MatchGraph(const std::vector<Record>& matches, const std::size_t selected) {
        const Metric& metric = ShownMetric();
        const bool fps = PerformanceProduct::state.historyMetric == HistoryMetric::Fps;
        UiWidgets::SectionHeader(metric.title);
        if (UiWidgets::BeginCard("historyGraph")) {
            GraphChoices(matches.size());
            ImGui::Spacing();

            MatchColumns columns;
            ShownStretch(matches.size(), selected, columns.first, columns.count);
            double ceiling = 0.0;
            for (std::size_t i = 0; i < columns.count; ++i)
                ceiling = std::max(ceiling, metric.value(matches[columns.first + i]));
            ceiling = PerformanceProduct::state.historyMetric == HistoryMetric::Stability ? 100.0 : ceiling > 0.0 ? ceiling * 1.08 : 1.0;

            const float font = ImGui::GetFontSize();
            const float smallSize = SmallFontSize();
            const double gridStep = NiceStep(ceiling, 3);
            const auto scaleText = [&](const double value) { return metric.unitOnScale ? MetricText(metric, value) : MetricNumber(metric, value); };
            float scaleWidth = 0.0f;
            for (double value = gridStep; value < ceiling; value += gridStep)
                scaleWidth = std::max(scaleWidth, TextWidth(scaleText(value).c_str(), false, smallSize));
            scaleWidth = std::round(scaleWidth + 8.0f);

            const ShownProfiles profiles = ProfilesOn(matches, columns);
            const float plotHeight = std::round(font * 9.0f);
            const float stripGap = profiles.mixed ? 5.0f : 0.0f;
            const float stripHeight = profiles.mixed ? 6.0f : 0.0f;
            const float datesHeight = smallSize + 6.0f;
            const float width = std::max(scaleWidth + 1.0f, ImGui::GetContentRegionAvail().x);
            const ImVec2 origin = ImGui::GetCursorScreenPos();
            const bool clicked = ImGui::InvisibleButton("##graph", ImVec2(width, plotHeight + stripGap + stripHeight + datesHeight));
            const float plotRight = origin.x + width;
            const float plotBottom = origin.y + plotHeight;
            columns.left = origin.x + scaleWidth;
            // A few matches keep bars of a sensible width at the left.
            columns.step = std::min((plotRight - columns.left) / static_cast<float>(columns.count), std::round(font * 2.6f));
            const int hovered = ImGui::IsItemHovered() ? columns.At(ImGui::GetMousePos().x) : -1;
            if (hovered >= 0) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                g_nextHoveredMatch = matches[columns.first + static_cast<std::size_t>(hovered)].finishedAt;
            }
            if (clicked && hovered >= 0) {
                g_selectedMatch = g_nextHoveredMatch;
                g_scrollListToSelected = true;
                UiFeedback::Play(UiFeedback::Sound::Click);
            }

            ImDrawList* draw = ImGui::GetWindowDrawList();
            const auto yOf = [&](const double value) { return plotBottom - static_cast<float>(std::clamp(value / ceiling, 0.0, 1.0)) * (plotBottom - origin.y); };
            for (double value = gridStep; value < ceiling; value += gridStep) {
                const float y = yOf(value);
                draw->AddLine(ImVec2(columns.left, y), ImVec2(plotRight, y), Faded(Palette::Divider), 1.0f);
                const std::string label = scaleText(value);
                TextAt(draw, ImVec2(columns.left - 6.0f - TextWidth(label.c_str(), false, smallSize), y - smallSize * 0.5f), label.c_str(), Palette::TextFaint, false, smallSize);
            }
            draw->AddLine(ImVec2(columns.left, plotBottom), ImVec2(plotRight, plotBottom), Faded(Palette::Border), 1.0f);

            const float gap = columns.step >= 8.0f ? 2.0f : columns.step >= 4.0f ? 1.0f : 0.0f;
            for (std::size_t i = 0; i < columns.count; ++i) {
                const Record& r = matches[columns.first + i];
                const bool chosen = columns.first + i == selected;
                const bool lit = static_cast<int>(i) == hovered || g_hoveredMatch == r.finishedAt;
                const float x0 = columns.Left(i) + gap * 0.5f;
                const float x1 = std::max(x0 + 1.0f, columns.Left(i + 1) - gap * 0.5f);
                // A band the height of the graph finds the chosen match where the bars are thin or short.
                if (chosen) {
                    const float middle = (x0 + x1) * 0.5f;
                    const float half = std::max(columns.step * 0.5f, 2.0f);
                    draw->AddRectFilled(ImVec2(middle - half, origin.y), ImVec2(middle + half, plotBottom), Faded(WithAlpha(Accent(), 34)));
                } else if (lit) {
                    draw->AddRectFilled(ImVec2(columns.Left(i), origin.y), ImVec2(columns.Left(i + 1), plotBottom), Faded(WithAlpha(Palette::Text, 12)));
                }
                const float top = std::min(yOf(metric.value(r)), plotBottom - 1.0f);
                draw->AddRectFilled(ImVec2(x0, top), ImVec2(x1, plotBottom), Faded(chosen ? Accent() : lit ? Palette::TextFaint : Palette::Raised), std::min(3.0f, (x1 - x0) * 0.5f), ImDrawFlags_RoundCornersTop);
                if (fps) {
                    const float low = yOf(r.onePercentLow);
                    const float lowest = yOf(r.pointOnePercentLow);
                    draw->AddRectFilled(ImVec2(x0, low - 1.0f), ImVec2(x1, low + 1.0f), Faded(chosen ? Palette::OnAccent : Palette::Text));
                    draw->AddRectFilled(ImVec2(x0, lowest - 1.0f), ImVec2(x1, lowest + 1.0f), Faded(chosen ? WithAlpha(Palette::OnAccent, 150) : Palette::TextMuted));
                }
                if (!profiles.mixed) continue;
                const float stripTop = plotBottom + stripGap;
                draw->AddRectFilled(ImVec2(x0, stripTop), ImVec2(x1, stripTop + stripHeight), Faded(ProfileColor(r.boostProfile)), 1.0f);
            }
            GraphDates(draw, matches, columns, plotBottom + 1.0f, plotBottom + stripGap + stripHeight + 4.0f);
            if (hovered >= 0) GraphTooltip(matches[columns.first + static_cast<std::size_t>(hovered)], metric, fps);

            GraphKey(profiles, fps);
        }
        UiWidgets::EndCard();
    }

    // ---- The list of matches ---------------------------------------------

    struct ListItem {
        // The match's place in the saved matches, or -1 for the heading of
        // the day the rows under it were played on.
        int match = -1;
        std::int64_t finishedAt = 0;
        int headingsAbove = 0;
        int rowsAbove = 0;
    };

    // Newest first, under a heading for each day. Rebuilt when matches come
    // or go.
    const std::vector<ListItem>& ListItems(const std::vector<Record>& matches) {
        static std::vector<ListItem> items;
        static std::size_t count = 0;
        static std::int64_t newest = 0;
        static std::int64_t oldest = 0;
        if (count == matches.size() && newest == matches.back().finishedAt && oldest == matches.front().finishedAt) return items;
        count = matches.size();
        newest = matches.back().finishedAt;
        oldest = matches.front().finishedAt;

        items.clear();
        items.reserve(matches.size() + matches.size() / 3 + 1);
        int headings = 0;
        int rows = 0;
        int lastDay = -1;
        for (std::size_t i = matches.size(); i-- > 0;) {
            const int day = DayOf(matches[i].finishedAt);
            if (day != lastDay) {
                lastDay = day;
                items.push_back({-1, matches[i].finishedAt, headings++, rows});
            }
            items.push_back({static_cast<int>(i), matches[i].finishedAt, headings, rows++});
        }
        return items;
    }

    // "Tue 22 Dec", with the year for a day of another year.
    std::string DayHeading(const std::int64_t unix, const int thisYear) {
        std::tm local{};
        if (!LocalTime(unix, local)) return "Date unknown";
        return Date(unix, local.tm_year == thisYear ? "%a %d %b" : "%a %d %b %Y");
    }

    // Each match as a row with its time, champion, map, and the figure the
    // graph compares. Only the rows in view are drawn.
    void MatchList(const std::vector<Record>& matches, const std::size_t selected, const ImVec2 size) {
        UiWidgets::PrepareSmoothScroll("historyList");
        const bool open = UiWidgets::BeginCard("historyList", size, 0, ImGuiWindowFlags_NoScrollbar);
        UiWidgets::FinishSmoothScroll();
        if (open) {
            const Metric& metric = ShownMetric();
            const std::vector<ListItem>& items = ListItems(matches);
            const float font = ImGui::GetFontSize();
            const float smallSize = SmallFontSize();
            const float rowHeight = std::round(font * 2.7f);
            const float headingHeight = std::round(font * 1.9f);
            // Rows light up a little past the text on both sides.
            constexpr float inset = 8.0f;
            const ImVec2 origin = ImGui::GetCursorScreenPos();
            const float width = ImGui::GetContentRegionAvail().x;
            const float viewTop = ImGui::GetWindowPos().y;
            const float viewBottom = viewTop + ImGui::GetWindowSize().y;
            const auto topOf = [&](const ListItem& item) { return static_cast<float>(item.headingsAbove) * headingHeight + static_cast<float>(item.rowsAbove) * rowHeight; };

            if (g_scrollListToSelected) {
                g_scrollListToSelected = false;
                for (const ListItem& item : items) {
                    if (item.match != static_cast<int>(selected)) continue;
                    ImGui::SetScrollY(std::max(0.0f, topOf(item) - (ImGui::GetWindowSize().y - rowHeight) * 0.4f));
                    break;
                }
            }

            std::tm now{};
            const int thisYear = LocalTime(static_cast<std::int64_t>(std::time(nullptr)), now) ? now.tm_year : 0;
            const float timeWidth = TextWidth("00:00", false, smallSize) + std::round(font * 0.75f);
            const float unitWidth = TextWidth(metric.unit, false, smallSize);
            const float lineTop = std::round((rowHeight - (font + 2.0f + smallSize)) * 0.5f);
            ImDrawList* draw = ImGui::GetWindowDrawList();
            for (const ListItem& item : items) {
                const float y = origin.y + topOf(item);
                const float height = item.match < 0 ? headingHeight : rowHeight;
                if (y + height < viewTop) continue;
                if (y > viewBottom) break;
                if (item.match < 0) {
                    TextAt(draw, ImVec2(origin.x, y + headingHeight - smallSize - 5.0f), DayHeading(item.finishedAt, thisYear).c_str(), Palette::TextFaint, true, smallSize);
                    continue;
                }

                const Record& r = matches[static_cast<std::size_t>(item.match)];
                ImGui::SetCursorScreenPos(ImVec2(origin.x - inset, y));
                ImGui::PushID(item.match);
                const bool clicked = ImGui::InvisibleButton("##match", ImVec2(width + inset * 2.0f, rowHeight));
                ImGui::PopID();
                const bool hovered = ImGui::IsItemHovered();
                if (ImGui::IsItemActivated()) UiFeedback::Play(UiFeedback::Sound::Click);
                if (hovered) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    g_nextHoveredMatch = r.finishedAt;
                }
                if (clicked) g_selectedMatch = r.finishedAt;

                const bool chosen = item.match == static_cast<int>(selected);
                if (chosen || hovered || g_hoveredMatch == r.finishedAt) draw->AddRectFilled(ImVec2(origin.x - inset, y + 1.0f), ImVec2(origin.x + width + inset, y + rowHeight - 1.0f), Faded(chosen ? Palette::Fill : Palette::BoxHover), OverlayMenuTheme::Metrics::ControlRounding);

                const std::string number = MetricNumber(metric, metric.value(r));
                const float numberLeft = origin.x + width - unitWidth - std::round(smallSize * 0.35f) - TextWidth(number.c_str(), true);
                TextAt(draw, ImVec2(numberLeft, y + std::round((rowHeight - font) * 0.5f)), number.c_str(), Palette::Text, true);
                TextAt(draw, ImVec2(origin.x + width - unitWidth, y + std::round((rowHeight - font) * 0.5f) + (font - smallSize) * 0.6f), metric.unit, Palette::TextMuted, false, smallSize);

                const float textLeft = origin.x + timeWidth;
                const float textRight = numberLeft - font * 0.6f;
                TextAt(draw, ImVec2(origin.x, y + lineTop + (font - smallSize) * 0.6f), Date(r.finishedAt, "%H:%M").c_str(), Palette::TextFaint, false, smallSize);
                ClippedTextAt(draw, ImVec2(textLeft, y + lineTop), textRight, ChampionName(r), Palette::Text, true);
                ClippedTextAt(draw, ImVec2(textLeft, y + lineTop + font + 2.0f), textRight, MapNames::Display(r.map).c_str(), Palette::TextMuted, false, smallSize);
            }
            ImGui::SetCursorScreenPos(origin);
            ImGui::Dummy(ImVec2(width, items.empty() ? 0.0f : topOf(items.back()) + rowHeight));
            UiWidgets::ScrollAffordance(0.0f, Palette::BoxBg);
        }
        UiWidgets::EndCard();
    }

    void OpenFolder() {
        const std::filesystem::path directory = MatchHistory::Directory();
        if (directory.empty()) return;
        std::error_code error;
        std::filesystem::create_directories(directory, error);
        if (!error) ShellExecuteW(nullptr, L"open", directory.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    void ListActions() {
        if (UiWidgets::SmallButton("Open folder")) OpenFolder();
        ImGui::SameLine();
        if (UiWidgets::SmallButton("Refresh")) MatchHistory::Reload();
        if (const std::size_t unreadable = MatchHistory::Unreadable()) {
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(Palette::TextMuted), "%zu %s could not be read", unreadable, unreadable == 1 ? "file" : "files");
        }
    }

    // ---- The chosen match ------------------------------------------------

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

    // The champion and map with the date under them, and a button at the
    // right that deletes the match once held. Returns true when it was.
    bool MatchHeading(const Record& r) {
        const float font = ImGui::GetFontSize();
        const float smallSize = SmallFontSize();
        const float titleSize = std::round(font * 1.2f);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        const float button = ImGui::GetFrameHeight();
        const float right = at.x + width - button - font * 0.6f;
        ImDrawList* draw = ImGui::GetWindowDrawList();

        ClippedTextAt(draw, at, right, ChampionName(r), Palette::Text, true, titleSize);
        const float nameWidth = TextWidth(ChampionName(r), true, titleSize);
        const std::string map = "on " + MapNames::Display(r.map);
        ClippedTextAt(draw, ImVec2(at.x + nameWidth + titleSize * 0.35f, at.y + (titleSize - font) * 0.8f), right, map.c_str(), Palette::TextMuted);

        const float factsY = at.y + titleSize + 4.0f;
        const float between = smallSize * 1.3f;
        float x = at.x;
        const auto fact = [&](const std::string& text) {
            ClippedTextAt(draw, ImVec2(x, factsY), right, text.c_str(), Palette::TextMuted, false, smallSize);
            x += TextWidth(text.c_str(), false, smallSize) + between;
        };
        fact(Date(r.finishedAt, "%d %b %Y, %H:%M"));
        fact("Lasted " + Duration(r.matchSeconds));

        ImGui::SetCursorScreenPos(ImVec2(at.x + width - button, at.y));
        const bool deleted = UiWidgets::HoldButton("##deleteMatch", UiWidgets::Icon::Delete, kDeleteHoldSeconds, "Hold to delete this match");
        ImGui::SetCursorScreenPos(at);
        ImGui::Dummy(ImVec2(width, std::max(button, titleSize + 4.0f + smallSize)));
        return deleted;
    }

    struct Figure {
        const char* label = nullptr;
        std::string value;
        std::string note;
    };

    // The match's numbers as large figures over their names, in as few even
    // rows as the width allows.
    void MatchFigures(const Record& r) {
        Figure figures[9];
        int count = 0;
        const auto add = [&](const char* label, std::string value, std::string note = {}) { figures[count++] = {label, std::move(value), std::move(note)}; };
        char text[48];
        add("Average FPS", Grouped(r.averageFps));
        add("1% low", Grouped(r.onePercentLow));
        add("0.1% low", Grouped(r.pointOnePercentLow));
        if (r.highestFps > 0.0) add("Highest FPS", Grouped(r.highestFps));
        std::snprintf(text, sizeof(text), "%.0f ms", r.worstFrameMs);
        // The cause is timed on the game thread and the figure at the screen,
        // so the two lengths agree only roughly.
        const MatchHistory::SlowCause& worst = r.slowFrames.worst;
        add("Worst frame", text, worst.ms >= r.worstFrameMs * 0.5 && worst.ms > 0.0 ? SlowCauseText(worst) : std::string());
        std::string hitchNote;
        if (r.hitch33Count > 0) {
            std::snprintf(text, sizeof(text), "%.1f a minute", HitchesPerMinute(r));
            hitchNote = text;
        }
        if (r.hitch100Count > 0) {
            std::snprintf(text, sizeof(text), ", %d over 100 ms", r.hitch100Count);
            hitchNote += text;
        }
        add("Hitches", std::to_string(r.hitch33Count), std::move(hitchNote));
        std::string stabilityNote;
        if (r.targetFps > 0) {
            std::snprintf(text, sizeof(text), "at %d FPS or more", r.targetFps);
            stabilityNote = text;
        }
        std::snprintf(text, sizeof(text), "%.0f%%", r.stabilityPercent);
        add("Stability", text, std::move(stabilityNote));
        std::snprintf(text, sizeof(text), "%.0f ms", r.averagePingMs);
        add("Ping", text);
        std::snprintf(text, sizeof(text), "%.1f GB", r.peakMemoryMb / 1024.0);
        add("Peak memory", text);

        const float font = ImGui::GetFontSize();
        const float smallSize = SmallFontSize();
        const float valueSize = std::round(font * 1.45f);
        const float width = ImGui::GetContentRegionAvail().x;
        const float minimumCell = font * 7.2f;
        int rows = 1;
        while (rows<count&& static_cast<float>((count + rows - 1) / rows) * minimumCell> width)
            ++rows;
        const int perRow = (count + rows - 1) / rows;
        const float cell = std::floor(width / static_cast<float>(perRow));
        const float rowGap = std::round(font * 0.9f);

        const ImVec2 origin = ImGui::GetCursorScreenPos();
        ImDrawList* draw = ImGui::GetWindowDrawList();
        float y = origin.y;
        for (int first = 0; first < count; first += perRow) {
            const int end = std::min(count, first + perRow);
            float notesHeight = 0.0f;
            for (int i = first; i < end; ++i) {
                const float x = origin.x + cell * static_cast<float>(i - first);
                const float cellRight = x + cell - font * 0.6f;
                ClippedTextAt(draw, ImVec2(x, y), cellRight, figures[i].value.c_str(), Palette::Text, true, valueSize);
                ClippedTextAt(draw, ImVec2(x, y + valueSize + 2.0f), cellRight, figures[i].label, Palette::TextMuted, false, smallSize);
                if (figures[i].note.empty()) continue;
                const char* note = figures[i].note.c_str();
                draw->AddText(ImGui::GetFont(), smallSize, ImVec2(x, y + valueSize + smallSize + 4.0f), Faded(Palette::TextFaint), note, nullptr, cellRight - x);
                notesHeight = std::max(notesHeight, ImGui::GetFont()->CalcTextSizeA(smallSize, FLT_MAX, cellRight - x, note).y + 2.0f);
            }
            y += valueSize + 2.0f + smallSize + notesHeight + rowGap;
        }
        ImGui::Dummy(ImVec2(width, y - rowGap - origin.y));
    }

    // The largest causes of the match's slow frames, each as a bar of its
    // share of the time they cost.
    void SlowFrameCauses(const MatchHistory::SlowFrames& slow) {
        constexpr std::size_t kShownCauses = 5;
        constexpr double kSmallestShare = 0.01;
        const float font = ImGui::GetFontSize();
        const float smallSize = SmallFontSize();
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        ImDrawList* draw = ImGui::GetWindowDrawList();

        TextAt(draw, origin, "What slowed frames down", Palette::TextMuted, true, smallSize);
        char total[64];
        std::snprintf(total, sizeof(total), "%s slow frames cost %.1f s", Grouped(slow.count).c_str(), slow.lostMs / 1000.0);
        TextAt(draw, ImVec2(origin.x + width - TextWidth(total, false, smallSize), origin.y), total, Palette::TextFaint, false, smallSize);

        std::string labels[kShownCauses];
        std::size_t count = 0;
        float labelWidth = 0.0f;
        for (; count < slow.causes.size() && count < kShownCauses; ++count) {
            if (count > 0 && slow.causes[count].ms < slow.lostMs * kSmallestShare) break;
            labels[count] = SlowCauseText(slow.causes[count]);
            labelWidth = std::max(labelWidth, TextWidth(labels[count].c_str(), false, smallSize));
        }
        labelWidth = std::min(labelWidth, width * 0.5f);
        const float rowHeight = std::round(font * 1.45f);
        const float barLeft = origin.x + labelWidth + font;
        const float shareWidth = TextWidth("100%", false, smallSize) + 8.0f;
        const float barRoom = std::max(1.0f, origin.x + width - shareWidth - barLeft);
        const double largest = count > 0 ? slow.causes[0].ms : 1.0;
        float y = origin.y + smallSize + std::round(font * 0.45f);
        for (std::size_t i = 0; i < count; ++i) {
            const float middle = y + rowHeight * 0.5f;
            ClippedTextAt(draw, ImVec2(origin.x, middle - smallSize * 0.5f), origin.x + labelWidth, labels[i].c_str(), Palette::Text, false, smallSize);
            const float length = std::max(2.0f, barRoom * static_cast<float>(slow.causes[i].ms / largest));
            draw->AddRectFilled(ImVec2(barLeft, middle - 3.0f), ImVec2(barLeft + length, middle + 3.0f), Faded(Palette::Raised), 3.0f);
            char share[16];
            std::snprintf(share, sizeof(share), "%.0f%%", slow.causes[i].ms / slow.lostMs * 100.0);
            TextAt(draw, ImVec2(barLeft + length + 8.0f, middle - smallSize * 0.5f), share, Palette::TextMuted, false, smallSize);
            y += rowHeight;
        }
        ImGui::Dummy(ImVec2(width, y - origin.y));
    }

    const char* RateName(const PerformanceProduct::UpdateRate rate) {
        switch (rate) {
            case PerformanceProduct::UpdateRate::Monitor:
                return "Monitor";
            case PerformanceProduct::UpdateRate::Half:
                return "Half";
            case PerformanceProduct::UpdateRate::Quarter:
                return "Quarter";
            default:
                return "Instant";
        }
    }

    // A Boost option that is on, under the name the Boost view gives it, and
    // the choice made for it where it has more than on and off.
    struct BoostOption {
        const char* label;
        std::string value;
    };

    std::vector<BoostOption> BoostOptions(const BoostSettings& b) {
        using namespace PerformanceProduct;
        std::vector<BoostOption> on;
        const auto flag = [&](const bool set, const char* label) {
            if (set) on.push_back({label, {}});
        };
        const auto choice = [&](const bool set, const char* label, std::string value) {
            if (set) on.push_back({label, std::move(value)});
        };
        const auto rate = [&](const UpdateRate value, const char* label) { choice(value != UpdateRate::EveryFrame, label, RateName(value)); };
        char text[48];

        std::snprintf(text, sizeof(text), "CPU %d", b.dedicatedCpu);
        choice(b.dedicatedCore, "Dedicated CPU core", b.dedicatedCpu >= 0 ? text : "");
        std::snprintf(text, sizeof(text), "CPU %d", b.dedicatedRenderCpu);
        choice(b.dedicatedRenderCore, "Second core for graphics", b.dedicatedRenderCpu >= 0 ? text : "");
        flag(b.cacheCores, "Game on the cores with extra cache");
        flag(b.clearReservedCores, "Move other programs away");
        flag(b.dedicatedCore && b.avoidInterruptCores, "Avoid cores busy with devices");
        rate(b.hudRefresh, "HUD refresh rate");
        flag(b.hudAtScreenRate, "HUD once per screen refresh");
        flag(b.reuseUnchangedHud, "Skip unchanged HUD frames");
        flag(b.reuseUnchangedHud && b.reuseHudPicture, "Reuse the HUD picture");
        rate(b.animationRate, "Other characters' animation");
        rate(b.lightingRate, "Other characters' lighting");
        flag(b.outOfSight, "Slower when out of sight");
        flag(b.ownHiddenBody, "Slower hidden body");
        flag(b.reuseBounds, "Fewer size checks");
        flag(b.stripVisualClutter, "Strip visual clutter");
        flag(b.skipDepthPrePass, "Skip depth pre-pass");
        flag(b.ambientMapEffects, "Slower map effects");
        flag(b.fasterDecals, "Faster decals");
        choice(b.memoryCleanup != MemoryCleanup::GameDefault, "Memory clean-up", b.memoryCleanup == MemoryCleanup::Rarely ? "Rarely" : b.memoryCleanup == MemoryCleanup::Smart ? "Smart" : "After the match");
        flag(b.fasterCleanup, "Shorter clean-up pauses");
        flag(b.fastAllocator, "Faster memory requests");
        flag(b.keepTexturesLoaded, "Keep textures loaded");
        choice(b.gamePriority != GamePriority::Default, "Game priority", b.gamePriority == GamePriority::High ? "High" : "Above normal");
        flag(b.fullSpeedInBackground, "Full speed in the background");
        flag(b.gameScheduling, "Priority game scheduling");
        flag(b.holdProcessor, "Hold the CPU");
        flag(b.backgroundUsageChecks, "Usage checks in the background");
        flag(b.fewerPopupChecks, "Fewer typing pop-up checks");
        flag(b.fewerMouseMessages, "Fewer mouse messages while you aim");
        flag(b.fewerBackgroundUpdates, "Fewer background updates");
        flag(b.fewerHelperJobs, "Fewer helper-thread jobs");
        flag(b.scriptCallCache, "Faster script calls");
        flag(b.scriptVariables, "Faster script variables");
        flag(b.fasterControllerPolling, "Faster controller polling");
        flag(b.fewerServerLookups, "Fewer server lookups");
        flag(b.fasterGpuSync, "Faster graphics sync");
        flag(b.d3d11StateCache, "DirectX 11 state cache");
        flag(b.spinLocks, "Faster thread locks");
        flag(b.renderHandOff, "Faster render hand-off");
        choice(b.asyncTick != EngineSwitch::GameDefault, "Parallel game updates", b.asyncTick == EngineSwitch::On ? "On" : "Off");
        choice(b.threadLag != EngineSwitch::GameDefault, "Draw one frame behind", b.threadLag == EngineSwitch::On ? "On" : "Off");
        std::snprintf(text, sizeof(text), "%s, awake %.2f ms", b.fastEvents == FastEvents::GameThread ? "Game thread" : "All threads", b.fastEventsAwakeMicroseconds / 1000.0);
        choice(b.fastEvents != FastEvents::Off, "Fast thread wake-up", text);
        flag(b.flipPresentation, "Modern display mode");
        flag(b.lowLatency, "Low latency mode");
        return on;
    }

    // Labels are BoostOptions' own literals, so one option has one pointer.
    const BoostOption* Find(const std::vector<BoostOption>& options, const char* label) {
        for (const BoostOption& option : options) {
            if (option.label == label) return &option;
        }
        return nullptr;
    }

    // What a match's own Boost options have that `profile` has not, by name,
    // and what they leave out of it.
    struct BoostDifference {
        std::vector<std::string> added;
        std::vector<std::string> leftOut;
    };

    BoostDifference Difference(const std::vector<BoostOption>& options, const std::vector<BoostOption>& profile) {
        BoostDifference difference;
        for (const BoostOption& option : options) {
            const BoostOption* same = Find(profile, option.label);
            if (same && same->value == option.value) continue;
            difference.added.push_back(option.value.empty() ? std::string(option.label) : std::string(option.label) + " (" + option.value + ")");
        }
        for (const BoostOption& option : profile) {
            if (!Find(options, option.label)) difference.leftOut.push_back(option.label);
        }
        return difference;
    }

    std::string Listed(const std::vector<std::string>& names) {
        constexpr std::size_t kListed = 12;
        std::string text;
        for (std::size_t i = 0; i < names.size() && i < kListed; ++i)
            text += (i ? ", " : "") + names[i];
        if (names.size() > kListed) text += " and " + std::to_string(names.size() - kListed) + " more";
        return text;
    }

    // What the Boost lines of a match say, worked out when the match is
    // chosen: a Custom match is told by the profile it is closest to.
    struct BoostNote {
        std::int64_t match = 0;
        std::string closest;
        std::string added;
        std::string leftOut;
    };

    const BoostNote& BoostNoteOf(const Record& r) {
        static BoostNote note;
        if (note.match == r.finishedAt) return note;
        note = {r.finishedAt, {}, {}, {}};
        if (r.boostProfile != BoostProfile::Custom) return note;

        const std::vector<BoostOption> options = BoostOptions(r.boost);
        BoostDifference best;
        for (const BoostOption& option : options)
            best.added.push_back(option.value.empty() ? std::string(option.label) : std::string(option.label) + " (" + option.value + ")");
        BoostProfile closest = BoostProfile::Off;
        for (const BoostProfile profile : {BoostProfile::Recommended, BoostProfile::Maximum, BoostProfile::Minimal}) {
            BoostDifference difference = Difference(options, BoostOptions(PerformanceProduct::BoostPreset(profile)));
            if (difference.added.size() + difference.leftOut.size() >= best.added.size() + best.leftOut.size()) continue;
            best = std::move(difference);
            closest = profile;
        }
        if (closest != BoostProfile::Off) note.closest = std::string(best.added.empty() && best.leftOut.empty() ? "the same options as " : "closest to ") + ProfileName(closest);
        note.added = Listed(best.added);
        note.leftOut = Listed(best.leftOut);
        return note;
    }

    // The profile the match ran on. A Custom match names the profile it is
    // closest to and only what it has on top of it and leaves out of it.
    void MatchBoost(const Record& r) {
        const BoostNote& note = BoostNoteOf(r);
        const float font = ImGui::GetFontSize();
        const float smallSize = SmallFontSize();
        UiWidgets::SubHeader("Boost");
        ImGui::Dummy(ImVec2(0.0f, std::round(font * 0.2f)));

        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        ImDrawList* draw = ImGui::GetWindowDrawList();
        const char* name = ProfileName(r.boostProfile);
        TextAt(draw, at, name, Palette::Text, true);
        std::string beside = note.closest;
        if (r.boostChanged) beside += beside.empty() ? "options changed during the match" : ", options changed during the match";
        ClippedTextAt(draw, ImVec2(at.x + TextWidth(name, true) + font * 0.6f, at.y + (font - smallSize) * 0.6f), at.x + width, beside.c_str(), Palette::TextMuted, false, smallSize);
        ImGui::Dummy(ImVec2(width, font));

        const char* addedLabel = note.closest.empty() ? "On" : "Added";
        const float labelWidth = std::max(TextWidth(addedLabel, false, smallSize), TextWidth("Left out", false, smallSize)) + font;
        const auto names = [&](const char* label, const std::string& text) {
            if (text.empty()) return;
            const ImVec2 line = ImGui::GetCursorScreenPos();
            TextAt(draw, line, label, Palette::TextFaint, false, smallSize);
            ImGui::SetCursorScreenPos(ImVec2(line.x + labelWidth, line.y));
            ImGui::PushFont(nullptr, smallSize);
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(Palette::TextMuted));
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(text.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
            ImGui::PopFont();
        };
        names(addedLabel, note.added);
        names("Left out", note.leftOut);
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

    // Names the lines and marks of the timeline. It wraps onto more lines as
    // the width needs and takes its own space in the layout.
    void TimelineKey(const float markSize) {
        const float smallSize = SmallFontSize();
        struct Line {
            ImU32 color;
            const char* name;
        };
        const Line lines[] = {{Accent(), "Average FPS"}, {Palette::Warning, "Slowest frame"}};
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
        for (const Line& line : lines) {
            const float lineWidth = std::round(markSize * 1.4f);
            const float middle = y + std::round(smallSize * 0.55f);
            draw->AddLine(ImVec2(x, middle), ImVec2(x + lineWidth, middle), Faded(line.color), kLineThickness);
            x += lineWidth + smallSize * 0.4f;
            TextAt(draw, ImVec2(x, y), line.name, Palette::TextMuted, false, smallSize);
            x += TextWidth(line.name, false, smallSize) + smallSize;
        }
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

    // Header line of the timeline: its name with how to zoom behind a "?",
    // the range on screen, and a button back to the whole match while zoomed
    // in.
    void TimelineHeader(const double total) {
        const bool zoomed = g_zoomEnd > g_zoomStart;
        const float smallSize = SmallFontSize();
        const float frameHeight = ImGui::GetFrameHeight();
        const float width = ImGui::GetContentRegionAvail().x;
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImDrawList* draw = ImGui::GetWindowDrawList();
        const float textY = at.y + std::round((frameHeight - smallSize) * 0.5f);
        constexpr char kName[] = "FPS over the match";
        TextAt(draw, ImVec2(at.x, textY), kName, Palette::TextMuted, true, smallSize);
        ImGui::Dummy(ImVec2(TextWidth(kName, true, smallSize), frameHeight));
        UiWidgets::HelpMarker("Drag across the graph to zoom in. Ctrl and scroll zooms at the pointer, the right button moves, and a double-click shows the whole match.");
        char range[64];
        if (zoomed) {
            std::snprintf(range, sizeof(range), "%s to %s of %s", Duration(g_zoomStart).c_str(), Duration(g_zoomEnd).c_str(), Duration(total).c_str());
            TextAt(draw, ImVec2(ImGui::GetItemRectMax().x + smallSize * 0.8f, textY), range, Palette::TextFaint, false, smallSize);
            const ImVec2 buttonSize(ImGui::GetFontSize() * 5.5f, frameHeight);
            ImGui::SameLine();
            ImGui::SetCursorScreenPos(ImVec2(at.x + width - buttonSize.x, at.y));
            if (UiWidgets::Button("Show all", buttonSize)) {
                g_zoomStart = 0.0;
                g_zoomEnd = 0.0;
            }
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
        const float plotHeight = std::round(font * 12.0f);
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

    // Returns true when the player deleted the match.
    bool MatchDetail(const Record& r) {
        bool deleteMatch = false;
        if (UiWidgets::BeginCard("historyMatch")) {
            const float blockGap = std::round(ImGui::GetFontSize() * 1.1f);
            deleteMatch = MatchHeading(r);
            if (g_deleteFailed == r.finishedAt) UiWidgets::StatusLine(Tone::Danger, "Could not delete this match");
            ImGui::Dummy(ImVec2(0.0f, blockGap * 0.6f));
            MatchFigures(r);
            ImGui::Dummy(ImVec2(0.0f, blockGap * 0.6f));
            if (const Timeline* timeline = TimelineOf(r)) {
                MatchTimeline(*timeline);
                TimelineKey(std::round(SmallFontSize() * 0.8f));
            } else {
                UiWidgets::Caption("No timeline was saved for this match.");
            }
            if (r.slowFrames.count > 0 && r.slowFrames.lostMs > 0.0 && !r.slowFrames.causes.empty()) {
                ImGui::Dummy(ImVec2(0.0f, blockGap));
                SlowFrameCauses(r.slowFrames);
            }
            ImGui::Dummy(ImVec2(0.0f, blockGap));
            MatchBoost(r);
        }
        UiWidgets::EndCard();
        return deleteMatch;
    }

    // Shows the match that takes the deleted one's place, or the newest when
    // it was the newest.
    void DeleteMatch(const std::vector<Record>& matches, const std::size_t index) {
        const std::int64_t finishedAt = matches[index].finishedAt;
        if (!MatchHistory::Delete(matches[index])) {
            g_deleteFailed = finishedAt;
            return;
        }
        g_deleteFailed = 0;
        g_selectedMatch = index < matches.size() ? matches[index].finishedAt : 0;
    }

    const char* ListTitle(const std::size_t count, char* buffer, const std::size_t size) {
        std::snprintf(buffer, size, "%zu saved %s", count, count == 1 ? "match" : "matches");
        return buffer;
    }
} // namespace

namespace PerformanceHistoryUi {
    void Render() {
        // The view holds no settings for the search to find.
        if (UiWidgets::ReadingForSearch()) return;
        g_hoveredMatch = g_nextHoveredMatch;
        g_nextHoveredMatch = 0;

        const std::vector<Record>& matches = MatchHistory::Matches();
        if (matches.empty()) {
            ImGui::Spacing();
            if (MatchHistory::Loading()) {
                UiWidgets::StatusLine(Tone::Neutral, "Reading saved matches", nullptr, true);
            } else {
                UiWidgets::Notice(Tone::Neutral, "No saved matches yet", "Every match you finish shows up here. Short matches and the shooting range are skipped.");
                ImGui::Spacing();
                ListActions();
            }
            return;
        }

        const std::size_t selected = SelectedIndex(matches);
        MatchGraph(matches, selected);

        // The list is as tall as the chosen match beside it was last frame, and
        // no taller than fits the page with its heading and buttons, so the
        // whole of it can be on screen while it scrolls.
        static float detailHeight = 0.0f;
        static float actionsHeight = 0.0f;
        const float font = ImGui::GetFontSize();
        const float listWidth = std::clamp(std::round(ImGui::GetContentRegionAvail().x * 0.3f), font * 16.0f, font * 21.0f);
        const float fitting = ImGui::GetWindowSize().y - font * 8.0f;
        char title[48];
        ImGui::BeginGroup();
        UiWidgets::SectionHeader(ListTitle(matches.size(), title, sizeof(title)));
        MatchList(matches, selected, ImVec2(listWidth, std::max(font * 12.0f, std::min(detailHeight > 0.0f ? detailHeight : font * 34.0f, fitting) - actionsHeight)));
        const float actionsTop = ImGui::GetCursorPosY();
        ListActions();
        actionsHeight = ImGui::GetCursorPosY() - actionsTop;
        ImGui::EndGroup();
        ImGui::SameLine(0.0f, std::round(font * 0.9f));
        ImGui::BeginGroup();
        UiWidgets::SectionHeader("Chosen match");
        const bool deleteMatch = MatchDetail(matches[selected]);
        detailHeight = ImGui::GetItemRectSize().y;
        ImGui::EndGroup();
        if (deleteMatch) DeleteMatch(matches, selected);
    }
} // namespace PerformanceHistoryUi
