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
#include "ext/imgui/imgui_internal.h"
#include "Features/MatchHistory.h"
#include "src/Game/MapNames.h"
#include "src/Overlay/ChampionPortraits.h"
#include "src/Overlay/MapTextures.h"
#include "src/Overlay/OverlayMenuTheme.h"
#include "src/Overlay/UiColor.h"
#include "src/Overlay/UiFeedback.h"
#include "src/Overlay/UiWidgets.h"
#include "src/PerformanceColors.h"
#include "src/PerformanceState.h"
#include "src/State/StreamerMode.h"

namespace {
    namespace Palette = OverlayMenuTheme::Palette;
    using MatchHistory::Event;
    using MatchHistory::EventKind;
    using MatchHistory::Record;
    using MatchHistory::Timeline;
    using PerformanceColors::ProfileColor;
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
    // Where the menu's font has its baseline, as a share of the line's height.
    constexpr float kBaseline = 0.79f;
    // The marks of a match's 1% and 0.1% low on its bar.
    constexpr ImU32 kLowMark = IM_COL32(255, 255, 255, 225);
    constexpr ImU32 kLowestMark = IM_COL32(255, 255, 255, 120);
    constexpr ImU32 kFpsColor = Palette::Hue::Green;
    constexpr ImU32 kSlowestColor = Palette::Hue::Coral;

    // The match the page shows, by finish time; zero shows the newest.
    std::int64_t g_selectedMatch = 0;
    // The match whose files could not be deleted, by finish time.
    std::int64_t g_deleteFailed = 0;

    ImU32 Faded(const ImU32 color) {
        return ScaleAlpha(color, ImGui::GetStyle().Alpha);
    }

    // A tint that shows a picture as bright as `strength` of itself.
    ImU32 PictureTint(const float strength) {
        const int level = static_cast<int>(std::round(255.0f * strength));
        return Faded(IM_COL32(level, level, level, 255));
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

    std::string BoostText(const BoostProfile profile) {
        return profile == BoostProfile::Off ? "Boost off" : std::string(ProfileName(profile)) + " boost";
    }

    // A number that differs between two matches finished on different days.
    int DayOf(const std::int64_t unix) {
        std::tm local{};
        return LocalTime(unix, local) ? local.tm_year * 400 + local.tm_yday : 0;
    }

    double HitchesPerMinute(const Record& r) {
        return r.seconds > 0.0 ? r.hitch33Count * 60.0 / r.seconds : 0.0;
    }

    // What the graph compares the matches by, in the order of HistoryMetric.
    struct Metric {
        const char* name;
        double (*value)(const Record&);
        // How the number is written, or null for a grouped whole number.
        const char* number;
        const char* unit;
        // The graph's scale carries the unit where the name does not say it.
        bool unitOnScale;
    };

    constexpr Metric kMetrics[] = {
        {"FPS", [](const Record& r) { return r.averageFps; }, nullptr, "FPS", false},          {"Worst frame", [](const Record& r) { return r.worstFrameMs; }, nullptr, "ms", true}, {"Hitches a minute", HitchesPerMinute, "%.1f", "a minute", false},
        {"Stability", [](const Record& r) { return r.stabilityPercent; }, nullptr, "%", true}, {"Ping", [](const Record& r) { return r.averagePingMs; }, nullptr, "ms", true},       {"Memory", [](const Record& r) { return r.peakMemoryMb / 1024.0; }, "%.1f", "GB", true},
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

    // ---- Layout ----------------------------------------------------------

    // How tall content that starts here can be for the page to end above the
    // dock without scrolling.
    float PageRoom() {
        const ImGuiStyle& style = ImGui::GetStyle();
        return std::max(0.0f, std::floor(ImGui::GetWindowHeight() - style.WindowPadding.y - OverlayMenuTheme::Metrics::PageBottomSpacing - style.ItemSpacing.y - ImGui::GetCursorPosY()));
    }

    // The columns the page has room for, four at most.
    struct Grid {
        int columns = 1;
        float column = 0.0f;
        float gap = 0.0f;
    };

    Grid PageGrid() {
        const float font = ImGui::GetFontSize();
        const float narrowest = font * 18.5f;
        const float available = ImGui::GetContentRegionAvail().x;
        Grid grid;
        grid.gap = std::round(font * 1.4f);
        grid.columns = std::clamp(static_cast<int>((available + grid.gap) / (narrowest + grid.gap)), 1, 4);
        grid.column = std::floor((available - grid.gap * static_cast<float>(grid.columns - 1)) / static_cast<float>(grid.columns));
        return grid;
    }

    // Lays out what is drawn while it exists in `width` from `position` on,
    // as if the page were that narrow, and leaves the cursor at `position`.
    class Region {
    public:
        Region(const ImVec2 position, const float width) : m_window(ImGui::GetCurrentWindow()), m_position(position), m_indent(m_window->DC.Indent.x), m_contentRight(m_window->ContentRegionRect.Max.x), m_workRight(m_window->WorkRect.Max.x) {
            m_window->DC.Indent.x = position.x - m_window->Pos.x - m_window->DC.ColumnsOffset.x;
            m_window->ContentRegionRect.Max.x = position.x + width;
            m_window->WorkRect.Max.x = position.x + width;
            ImGui::SetCursorScreenPos(position);
        }
        ~Region() {
            m_window->DC.Indent.x = m_indent;
            m_window->ContentRegionRect.Max.x = m_contentRight;
            m_window->WorkRect.Max.x = m_workRight;
            ImGui::SetCursorScreenPos(m_position);
        }
        Region(const Region&) = delete;
        Region& operator=(const Region&) = delete;

        // Where what is drawn so far ends on screen.
        float Bottom() const {
            return ImGui::GetCursorScreenPos().y - ImGui::GetStyle().ItemSpacing.y;
        }

    private:
        ImGuiWindow* m_window;
        ImVec2 m_position;
        float m_indent;
        float m_contentRight;
        float m_workRight;
    };

    void GroupTitle(const char* text) {
        UiWidgets::SubHeader(text);
        ImGui::Spacing();
    }

    // ---- Every match -----------------------------------------------------

    // Each match owns one column, oldest on the left. Those in view are a
    // stretch of all of them, and lie between two places while it glides.
    struct MatchColumns {
        float left = 0.0f;
        float right = 0.0f;
        float step = 0.0f;
        // The match at the left edge.
        float first = 0.0f;
        // Those at least partly in view.
        std::size_t begin = 0;
        std::size_t end = 0;

        float Left(const std::size_t match) const {
            return left + step * (static_cast<float>(match) - first);
        }
        // The match under `x`, or -1 outside them.
        int At(const float x) const {
            if (x < left || x >= right) return -1;
            const int match = static_cast<int>(std::floor(first + (x - left) / step));
            return match >= static_cast<int>(begin) && match < static_cast<int>(end) ? match : -1;
        }
    };

    // Matches newer than the last one in view: where the strip glides to and
    // where it is.
    float g_newerTarget = 0.0f;
    float g_newer = 0.0f;
    // How far back the strip was when a drag took hold of it.
    float g_dragFrom = 0.0f;
    bool g_dragged = false;

    std::size_t ShownCount(const std::size_t total) {
        const HistoryRange range = PerformanceProduct::state.historyRange;
        return range == HistoryRange::All ? total : std::min<std::size_t>(total, range == HistoryRange::Last30 ? 30 : 100);
    }

    // Moves the strip as little as it takes to have the whole match in view.
    void BringIntoView(const std::size_t match, const std::size_t total) {
        const float newer = static_cast<float>(total - 1 - match);
        g_newerTarget = std::clamp(g_newerTarget, std::max(0.0f, newer - static_cast<float>(ShownCount(total) - 1)), newer);
    }

    // The choice of what to compare on the left and of how many matches to
    // see at once on the right, or under it where they do not fit side by
    // side.
    void GraphChoices(const std::size_t total, const std::size_t selected) {
        PerformanceProduct::State& state = PerformanceProduct::state;
        UiWidgets::Segment metrics[IM_ARRAYSIZE(kMetrics)];
        for (int i = 0; i < IM_ARRAYSIZE(kMetrics); ++i)
            metrics[i].label = kMetrics[i].name;
        char all[24];
        std::snprintf(all, sizeof(all), "All %zu", total);
        const UiWidgets::Segment ranges[] = {{"30 matches"}, {"100 matches"}, {all}};

        const float available = ImGui::GetContentRegionAvail().x;
        const float left = ImGui::GetCursorPosX();
        const float metricWidth = UiWidgets::SegmentedWidth(metrics, IM_ARRAYSIZE(metrics));
        int metric = static_cast<int>(state.historyMetric);
        if (UiWidgets::Segmented("historyMetric", metrics, IM_ARRAYSIZE(metrics), &metric, std::min(metricWidth, available))) state.historyMetric = static_cast<HistoryMetric>(metric);
        if (total <= 30) return;
        const float rangeWidth = UiWidgets::SegmentedWidth(ranges, IM_ARRAYSIZE(ranges));
        if (metricWidth + ImGui::GetFontSize() + rangeWidth <= available) {
            ImGui::SameLine();
            ImGui::SetCursorPosX(left + available - rangeWidth);
        }
        int range = static_cast<int>(state.historyRange);
        if (!UiWidgets::Segmented("historyRange", ranges, IM_ARRAYSIZE(ranges), &range, std::min(rangeWidth, available))) return;
        state.historyRange = static_cast<HistoryRange>(range);
        BringIntoView(selected, total);
        g_newer = g_newerTarget;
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
            ImGui::Text("%s %s", metric.name, metric.unitOnScale ? MetricText(metric, metric.value(r)).c_str() : MetricNumber(metric, metric.value(r)).c_str());
        }
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(ProfileColor(r.boostProfile)), "%s", BoostText(r.boostProfile).c_str());
        UiWidgets::EndTooltip();
    }

    void OpenFolder() {
        const std::filesystem::path directory = MatchHistory::Directory();
        if (directory.empty()) return;
        std::error_code error;
        std::filesystem::create_directories(directory, error);
        if (!error) ShellExecuteW(nullptr, L"open", directory.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    void HistoryActions() {
        if (UiWidgets::SmallButton("Open folder")) OpenFolder();
        ImGui::SameLine();
        if (UiWidgets::SmallButton("Refresh")) MatchHistory::Reload();
    }

    void UnreadableNote() {
        const std::size_t unreadable = MatchHistory::Unreadable();
        if (unreadable == 0) return;
        char note[64];
        std::snprintf(note, sizeof(note), "%zu %s could not be read", unreadable, unreadable == 1 ? "file" : "files");
        UiWidgets::StatusLine(Tone::Warning, note);
    }

    // Names the colours of the Boost profiles the saved matches ran on and,
    // for FPS, the marks of the lows. What to do with the matches' files
    // stands at the line's end; names it leaves no room for go under it.
    void GraphKey(const std::vector<Record>& matches, const bool fps) {
        const float smallSize = SmallFontSize();
        const float gap = std::round(smallSize * 0.45f);
        const float between = std::round(smallSize * 1.2f);
        const float swatch = std::round(smallSize * 0.62f);
        const ImVec2 openSize = UiWidgets::SmallButtonSize("Open folder");
        const float lineHeight = openSize.y;
        const float buttonsWidth = openSize.x + ImGui::GetStyle().ItemSpacing.x + UiWidgets::SmallButtonSize("Refresh").x;
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        ImDrawList* draw = ImGui::GetWindowDrawList();

        float x = origin.x;
        float top = origin.y;
        const auto name = [&](const char* text, const ImU32 color, const float height) {
            const float textWidth = TextWidth(text, false, smallSize);
            const float right = origin.x + width - (top == origin.y ? buttonsWidth + between : 0.0f);
            if (x > origin.x && x + swatch + gap + textWidth > right) {
                x = origin.x;
                top += lineHeight;
            }
            const float middle = std::floor(top + lineHeight * 0.5f) + 1.0f;
            draw->AddRectFilled(ImVec2(x, middle - height * 0.5f), ImVec2(x + swatch, middle + height * 0.5f), Faded(color), std::min(2.0f, height * 0.25f));
            TextAt(draw, ImVec2(x + swatch + gap, top + std::floor((lineHeight - smallSize) * 0.5f)), text, Palette::TextMuted, false, smallSize);
            x += swatch + gap + textWidth + between;
        };
        for (const BoostProfile profile : kProfiles) {
            if (std::any_of(matches.begin(), matches.end(), [profile](const Record& r) { return r.boostProfile == profile; })) name(BoostText(profile).c_str(), ProfileColor(profile), swatch);
        }
        if (fps) {
            name("1% low", kLowMark, 2.0f);
            name("0.1% low", kLowestMark, 2.0f);
        }

        ImGui::SetCursorScreenPos(ImVec2(origin.x + width - buttonsWidth, origin.y));
        HistoryActions();
        ImGui::SetCursorScreenPos(origin);
        ImGui::Dummy(ImVec2(width, top + lineHeight - origin.y));
        UnreadableNote();
    }

    // The date under the first match of each day, where there is room. The
    // newest days get theirs first.
    void GraphDates(ImDrawList* draw, const std::vector<Record>& matches, const MatchColumns& columns, const float inset, const float y) {
        const float smallSize = SmallFontSize();
        float free = columns.right;
        for (std::size_t i = columns.end; i-- > columns.begin;) {
            const std::int64_t finishedAt = matches[i].finishedAt;
            if (i > columns.begin && DayOf(matches[i - 1].finishedAt) == DayOf(finishedAt)) continue;
            const std::string text = Date(finishedAt, "%d %b");
            const float x = std::max(columns.Left(i), columns.left) + inset;
            if (x + TextWidth(text.c_str(), false, smallSize) > free) continue;
            TextAt(draw, ImVec2(x, y), text.c_str(), Palette::TextFaint, false, smallSize);
            free = x - smallSize * 0.8f;
        }
    }

    // The champion's square picture, or an empty square while it loads and
    // for a champion the game has none of.
    void DrawPortrait(ImDrawList* draw, const ImVec2 minimum, const float size, const std::string& champion, const float rounding = 5.0f, const ImDrawFlags corners = ImDrawFlags_RoundCornersAll) {
        const ImVec2 maximum(minimum.x + size, minimum.y + size);
        const ImTextureID picture = ChampionPortraits::Get(champion);
        if (picture == ImTextureID_Invalid) {
            draw->AddRectFilled(minimum, maximum, Faded(Palette::Fill), rounding, corners);
        } else {
            draw->AddImageRounded(picture, minimum, maximum, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), Faded(IM_COL32_WHITE), rounding, corners);
        }
    }

    // How a match shows on the graph: filled with a picture of its map over
    // its champion's portrait, or, too narrow for those, as a plain bar in
    // the colour of its Boost profile.
    struct BarLook {
        bool pictured = false;
        float gap = 0.0f;
        // Between a pictured bar's portrait and the line of its profile.
        float lineGap = 0.0f;
        float lineHeight = 0.0f;

        float Portrait(const float step) const {
            return pictured ? step - gap : 0.0f;
        }
        // What stands under the bar.
        float Foot(const float step) const {
            return Portrait(step) + lineGap + lineHeight;
        }
    };

    BarLook LookOf(const float step) {
        const float font = ImGui::GetFontSize();
        BarLook look;
        look.pictured = step >= font * 1.5f;
        if (look.pictured) {
            look.gap = step >= font * 2.4f ? 6.0f : 4.0f;
            look.lineGap = 5.0f;
            look.lineHeight = 4.0f;
        } else {
            look.gap = step >= 8.0f ? 2.0f : step >= 4.0f ? 1.0f : 0.0f;
        }
        return look;
    }

    void PicturedBar(ImDrawList* draw, const Record& r, const BarLook& look, const ImVec2 minimum, const ImVec2 maximum, const bool chosen, const bool lit) {
        constexpr float kRounding = 5.0f;
        const float portrait = maximum.x - minimum.x;
        const float rounding = std::min(kRounding, (maximum.y - minimum.y) * 0.5f);
        if (const MapTextures::Picture picture = MapTextures::Get(r.map, MapTextures::Size::Small)) {
            ImVec2 uv0;
            ImVec2 uv1;
            MapTextures::Cover(picture, ImVec2(portrait, maximum.y - minimum.y), uv0, uv1);
            draw->AddImageRounded(picture.texture, minimum, maximum, uv0, uv1, PictureTint(chosen ? 1.0f : lit ? 0.85f : 0.62f), rounding, ImDrawFlags_RoundCornersTop);
        } else {
            draw->AddRectFilled(minimum, maximum, Faded(lit || chosen ? Palette::FillHover : Palette::Fill), rounding, ImDrawFlags_RoundCornersTop);
        }
        DrawPortrait(draw, ImVec2(minimum.x, maximum.y), portrait, r.champion, kRounding, ImDrawFlags_RoundCornersBottom);
        const float foot = maximum.y + portrait;
        const float line = foot + look.lineGap;
        draw->AddRectFilled(ImVec2(minimum.x, line), ImVec2(maximum.x, line + look.lineHeight), Faded(ProfileColor(r.boostProfile)), look.lineHeight * 0.5f);
        if (chosen) draw->AddRect(ImVec2(minimum.x - 3.0f, minimum.y - 3.0f), ImVec2(maximum.x + 3.0f, foot + 3.0f), Faded(Palette::Text), kRounding + 3.0f, ImDrawFlags_None, 2.0f);
    }

    void PlainBar(ImDrawList* draw, const Record& r, const ImVec2 minimum, const ImVec2 maximum, const float plotTop, const bool chosen, const bool lit) {
        // A band the height of the graph finds a match where the bars are
        // thin or short.
        if (chosen || lit) draw->AddRectFilled(ImVec2(minimum.x - 2.0f, plotTop), ImVec2(maximum.x + 2.0f, maximum.y), Faded(WithAlpha(Palette::Text, chosen ? 48 : 24)));
        const ImU32 color = chosen ? Palette::Text : ProfileColor(r.boostProfile);
        draw->AddRectFilled(minimum, maximum, Faded(chosen || lit ? color : WithAlpha(color, 200)), std::min(3.0f, (maximum.x - minimum.x) * 0.3f), ImDrawFlags_RoundCornersTop);
    }

    // Reads the wheel and drags over the strip, which move it to older and
    // newer matches, and glides it there.
    void MoveStrip(const bool hovered, const std::size_t total, const float step) {
        const float shown = static_cast<float>(ShownCount(total));
        const float furthest = static_cast<float>(total) - shown;
        const ImGuiIO& io = ImGui::GetIO();
        if (ImGui::IsItemActivated()) {
            g_dragged = false;
            g_dragFrom = g_newer;
        }
        if (ImGui::IsItemActive() && furthest > 0.0f && ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
            g_dragged = true;
            g_newer = g_newerTarget = std::clamp(g_dragFrom + ImGui::GetMouseDragDelta(ImGuiMouseButton_Left, 0.0f).x / step, 0.0f, furthest);
        }
        if (ImGui::IsItemDeactivated()) g_newerTarget = std::round(g_newerTarget);

        // On the newest match the wheel goes on scrolling a page that is
        // longer than the window; further back it brings the strip forward.
        const bool back = g_newerTarget > 0.0f;
        if (hovered && back) ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);
        if (hovered && io.MouseWheel != 0.0f && !io.KeyCtrl && (back || (io.MouseWheel > 0.0f && ImGui::GetScrollY() <= 0.0f))) g_newerTarget = std::round(g_newerTarget + io.MouseWheel * std::max(1.0f, std::round(shown * 0.1f)));

        g_newerTarget = std::clamp(g_newerTarget, 0.0f, furthest);
        g_newer += (g_newerTarget - g_newer) * UiColor::Clamp01(16.0f * OverlayMenuTheme::FrameDelta());
        if (OverlayMenuTheme::ReduceMotion() || std::fabs(g_newerTarget - g_newer) < 0.004f) g_newer = g_newerTarget;
        g_newer = std::clamp(g_newer, 0.0f, furthest);
    }

    // Which part of all matches is in view, as a slim bar to drag.
    void StripPosition(const std::size_t total, const float left, const float width) {
        constexpr float kHeight = 5.0f;
        constexpr float kReach = 5.0f;
        static float grab = 0.0f;
        const float shown = static_cast<float>(ShownCount(total));
        const float furthest = static_cast<float>(total) - shown;
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        if (furthest <= 0.0f) {
            ImGui::Dummy(ImVec2(width, kHeight));
            return;
        }
        const float thumb = std::max(ImGui::GetFontSize() * 2.0f, width * shown / static_cast<float>(total));
        const float travel = width - thumb;
        ImGui::SetCursorScreenPos(ImVec2(left, origin.y - kReach));
        ImGui::InvisibleButton("##stripPosition", ImVec2(width, kHeight + kReach * 2.0f));
        const bool held = ImGui::IsItemActive();
        const bool hovered = ImGui::IsItemHovered();
        const float mouse = ImGui::GetMousePos().x;
        const auto thumbLeft = [&] { return left + travel * (1.0f - g_newer / furthest); };
        if (ImGui::IsItemActivated()) grab = mouse >= thumbLeft() && mouse <= thumbLeft() + thumb ? mouse - thumbLeft() : thumb * 0.5f;
        if (held && travel > 0.0f) g_newer = g_newerTarget = (1.0f - UiColor::Clamp01((mouse - grab - left) / travel)) * furthest;
        if (ImGui::IsItemDeactivated()) g_newerTarget = std::round(g_newerTarget);

        ImDrawList* draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(ImVec2(left, origin.y), ImVec2(left + width, origin.y + kHeight), Faded(WithAlpha(IM_COL32_WHITE, 14)), kHeight * 0.5f);
        draw->AddRectFilled(ImVec2(thumbLeft(), origin.y), ImVec2(thumbLeft() + thumb, origin.y + kHeight), Faded(WithAlpha(IM_COL32_WHITE, held ? 140 : hovered ? 107 : 71)), kHeight * 0.5f);
        ImGui::SetCursorScreenPos(origin);
        ImGui::Dummy(ImVec2(width, kHeight));
    }

    // One bar for each match, oldest on the left: as tall as the figure the
    // matches are compared by, which stands over it, and showing the map and
    // the champion. The FPS graph marks each match's lows on its bar.
    // Pointing at a bar names the match and clicking chooses it.
    void MatchGraph(const std::vector<Record>& matches, const std::size_t selected) {
        const Metric& metric = ShownMetric();
        const bool fps = PerformanceProduct::state.historyMetric == HistoryMetric::Fps;
        const float font = ImGui::GetFontSize();
        const float smallSize = SmallFontSize();
        const float barsHeight = std::round(std::clamp(PageRoom() * 0.18f, font * 6.0f, font * 12.0f));
        const std::size_t total = matches.size();
        GraphChoices(total, selected);
        ImGui::Spacing();

        const float width = ImGui::GetContentRegionAvail().x;
        const std::size_t shown = ShownCount(total);
        g_newer = std::clamp(g_newer, 0.0f, static_cast<float>(total - shown));
        MatchColumns columns;
        columns.first = static_cast<float>(total - shown) - g_newer;
        columns.begin = static_cast<std::size_t>(std::floor(columns.first));
        columns.end = std::min(total, static_cast<std::size_t>(std::ceil(columns.first + static_cast<float>(shown))));
        double highest = 0.0;
        for (std::size_t i = columns.begin; i < columns.end; ++i)
            highest = std::max(highest, metric.value(matches[i]));

        const auto scaleText = [&](const double value) { return metric.unitOnScale ? MetricText(metric, value) : MetricNumber(metric, value); };
        // A few matches keep bars of a sensible width at the left.
        const float widest = std::round(font * 4.0f);
        columns.step = std::min(width / static_cast<float>(shown), widest);
        // Each match's figure stands over its bar; where it doesn't fit, a
        // scale beside the bars says how tall they are.
        const bool numbered = LookOf(columns.step).pictured && TextWidth(scaleText(highest).c_str(), true, smallSize) + 2.0f <= columns.step;
        const bool percent = PerformanceProduct::state.historyMetric == HistoryMetric::Stability;
        ImGui::PushID(metric.name);
        const double ceiling = std::max(1e-3, static_cast<double>(OverlayMenuTheme::SlideAnimation(ImGui::GetID("ceiling"), static_cast<float>(percent ? 100.0 : highest > 0.0 ? highest * (numbered ? 1.0 : 1.06) : 1.0), 16.0f)));
        ImGui::PopID();
        const double gridStep = NiceStep(ceiling, 3);
        float scaleWidth = 0.0f;
        if (!numbered) {
            for (double value = gridStep; value < ceiling; value += gridStep)
                scaleWidth = std::max(scaleWidth, TextWidth(scaleText(value).c_str(), false, smallSize));
            scaleWidth = std::round(scaleWidth + 8.0f);
            columns.step = std::min((width - scaleWidth) / static_cast<float>(shown), widest);
        }

        const BarLook look = LookOf(columns.step);
        const float portrait = look.Portrait(columns.step);
        const float numberLine = smallSize + 6.0f;
        const float numbersHeight = numbered ? numberLine : 0.0f;
        const float footHeight = look.Foot(columns.step);
        // The graph is as tall for every number of matches, so the page under
        // it stays where it is.
        const float widestStep = std::min(width / static_cast<float>(std::min<std::size_t>(total, 30)), widest);
        const float plotHeight = std::round(barsHeight + numberLine + LookOf(widestStep).Foot(widestStep) - numbersHeight - footHeight);
        const float datesHeight = smallSize + 6.0f;
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const bool clicked = ImGui::InvisibleButton("##graph", ImVec2(width, numbersHeight + plotHeight + footHeight + datesHeight));
        const bool over = ImGui::IsItemHovered();
        columns.left = origin.x + scaleWidth;
        columns.right = std::min(origin.x + width, columns.left + columns.step * static_cast<float>(shown));
        MoveStrip(over, total, columns.step);
        const int hovered = over && !(g_dragged && ImGui::IsItemActive()) ? columns.At(ImGui::GetMousePos().x) : -1;
        if (hovered >= 0) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (clicked && hovered >= 0 && !g_dragged) {
            g_selectedMatch = matches[static_cast<std::size_t>(hovered)].finishedAt;
            BringIntoView(static_cast<std::size_t>(hovered), total);
            UiFeedback::Play(UiFeedback::Sound::Click);
        }

        ImDrawList* draw = ImGui::GetWindowDrawList();
        const float plotTop = origin.y + numbersHeight;
        const float plotBottom = plotTop + plotHeight;
        const auto yOf = [&](const double value) { return plotBottom - static_cast<float>(std::clamp(value / ceiling, 0.0, 1.0)) * plotHeight; };
        if (!numbered) {
            for (double value = gridStep; value < ceiling; value += gridStep) {
                const float y = yOf(value);
                draw->AddLine(ImVec2(columns.left, y), ImVec2(columns.right, y), Faded(Palette::Divider), 1.0f);
                const std::string label = scaleText(value);
                TextAt(draw, ImVec2(columns.left - 6.0f - TextWidth(label.c_str(), false, smallSize), y - smallSize * 0.5f), label.c_str(), Palette::TextFaint, false, smallSize);
            }
            if (!look.pictured) draw->AddLine(ImVec2(columns.left, plotBottom), ImVec2(columns.right, plotBottom), Faded(Palette::Border), 1.0f);
        }

        // Room for the outline of the chosen match at both ends.
        draw->PushClipRect(ImVec2(columns.left - 4.0f, origin.y - 4.0f), ImVec2(columns.right + 4.0f, plotBottom + footHeight + 1.0f), true);
        for (std::size_t i = columns.begin; i < columns.end; ++i) {
            const Record& r = matches[i];
            const bool chosen = i == selected;
            const bool lit = static_cast<int>(i) == hovered;
            const float x0 = look.pictured ? std::round(columns.Left(i) + look.gap * 0.5f) : columns.Left(i) + look.gap * 0.5f;
            const float x1 = look.pictured ? x0 + std::floor(portrait) : std::max(x0 + 1.0f, columns.Left(i + 1) - look.gap * 0.5f);
            const float top = std::min(std::round(yOf(metric.value(r))), plotBottom - 2.0f);
            if (look.pictured) {
                PicturedBar(draw, r, look, ImVec2(x0, top), ImVec2(x1, plotBottom), chosen, lit);
            } else {
                PlainBar(draw, r, ImVec2(x0, top), ImVec2(x1, plotBottom), plotTop, chosen, lit);
            }
            if (fps) {
                const float low = std::round(yOf(r.onePercentLow));
                const float lowest = std::round(yOf(r.pointOnePercentLow));
                const bool dark = chosen && !look.pictured;
                draw->AddRectFilled(ImVec2(x0, low - 1.0f), ImVec2(x1, low + 1.0f), Faded(dark ? Palette::WindowBg : kLowMark));
                draw->AddRectFilled(ImVec2(x0, lowest - 1.0f), ImVec2(x1, lowest + 1.0f), Faded(dark ? WithAlpha(Palette::WindowBg, 150) : kLowestMark));
            }
            if (!numbered) continue;
            const std::string number = scaleText(metric.value(r));
            const float numberLeft = std::round((x0 + x1 - TextWidth(number.c_str(), true, smallSize)) * 0.5f);
            TextAt(draw, ImVec2(numberLeft, top - smallSize - (chosen ? 6.0f : 3.0f)), number.c_str(), chosen || lit ? Palette::Text : Palette::TextMuted, true, smallSize);
        }
        draw->PopClipRect();
        GraphDates(draw, matches, columns, look.gap * 0.5f, plotBottom + footHeight + 4.0f);
        if (hovered >= 0) GraphTooltip(matches[static_cast<std::size_t>(hovered)], metric, fps);

        if (total > 30) StripPosition(total, columns.left, columns.right - columns.left);
        GraphKey(matches, fps);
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

    // Where the lines of the match's heading stand, from its top.
    struct HeadingLayout {
        float height;
        float valueSize;
        float valueTop;
        float namesTop;
        float dateTop;
    };

    HeadingLayout LayOutHeading() {
        const float font = ImGui::GetFontSize();
        const float gap = std::round(font * 0.25f);
        HeadingLayout layout{};
        layout.height = std::round(font * 6.0f);
        layout.valueSize = std::round(font * 2.5f);
        // The digits start an eighth of the line's height under its top.
        const float above = std::round(layout.valueSize * 0.12f);
        layout.valueTop = std::floor((layout.height - (layout.valueSize - above + gap + font + gap + SmallFontSize())) * 0.5f) - above;
        layout.namesTop = layout.valueTop + layout.valueSize + gap;
        layout.dateTop = layout.namesTop + font + gap;
        return layout;
    }

    // The match at a glance: its champion, its average FPS in the colour of
    // the Boost profile it ran on, its map, and when it was. Returns where its
    // widest line ends.
    float MatchHeading(const Record& r, const ImVec2 at, const float right) {
        const float font = ImGui::GetFontSize();
        const float smallSize = SmallFontSize();
        const HeadingLayout layout = LayOutHeading();
        const float unitSize = std::round(font * 1.15f);
        ImDrawList* draw = ImGui::GetWindowDrawList();
        DrawPortrait(draw, at, layout.height, r.champion, OverlayMenuTheme::Metrics::CardRounding);

        const std::string value = Grouped(r.averageFps);
        const std::string names = std::string(ChampionName(r)) + " on " + MapNames::Display(r.map);
        const std::string boost = BoostText(r.boostProfile);
        const std::string date = Date(r.finishedAt, "%d %b %Y, %H:%M");
        const ImU32 profile = ProfileColor(r.boostProfile);
        const float left = at.x + layout.height + std::round(font * 1.2f);
        const float dateLeft = left + TextWidth(boost.c_str(), true, smallSize) + smallSize;
        TextAt(draw, ImVec2(left, at.y + layout.valueTop), value.c_str(), profile, true, layout.valueSize);
        TextAt(draw, ImVec2(left + TextWidth(value.c_str(), true, layout.valueSize) + font * 0.35f, at.y + layout.valueTop + (layout.valueSize - unitSize) * kBaseline), "FPS", Palette::Text, true, unitSize);
        ClippedTextAt(draw, ImVec2(left, at.y + layout.namesTop), right, names.c_str(), Palette::Text, true);
        TextAt(draw, ImVec2(left, at.y + layout.dateTop), boost.c_str(), profile, true, smallSize);
        ClippedTextAt(draw, ImVec2(dateLeft, at.y + layout.dateTop), right, date.c_str(), Palette::TextMuted, false, smallSize);
        return std::max(left + TextWidth(names.c_str(), true), dateLeft + TextWidth(date.c_str(), false, smallSize));
    }

    // A picture of the map with a button in its corner that deletes the match
    // once held; an empty `size` leaves only the button, at the picture's
    // right end. Returns true when it was.
    bool MatchPicture(const Record& r, const ImVec2 minimum, const ImVec2 size) {
        constexpr float kRounding = OverlayMenuTheme::Metrics::CardRounding;
        const float button = ImGui::GetFrameHeight();
        const float inset = size.x > 0.0f ? std::round(ImGui::GetFontSize() * 0.4f) : 0.0f;
        const ImVec2 maximum(minimum.x + size.x, minimum.y + size.y);
        const ImVec2 corner(maximum.x - inset - button, minimum.y + inset);
        ImDrawList* draw = ImGui::GetWindowDrawList();
        if (size.x > 0.0f) {
            if (const MapTextures::Picture picture = MapTextures::Get(r.map, MapTextures::Size::Large)) {
                ImVec2 uv0;
                ImVec2 uv1;
                MapTextures::Cover(picture, size, uv0, uv1);
                draw->AddImageRounded(picture.texture, minimum, maximum, uv0, uv1, Faded(IM_COL32_WHITE), kRounding);
            } else {
                draw->AddRectFilled(minimum, maximum, Faded(Palette::BoxBg), kRounding);
            }
            draw->AddRectFilled(corner, ImVec2(corner.x + button, corner.y + button), Faded(WithAlpha(Palette::WindowBg, 205)), OverlayMenuTheme::Metrics::ControlRounding);
        }
        ImGui::SetCursorScreenPos(corner);
        return UiWidgets::HoldButton("##deleteMatch", UiWidgets::Icon::Delete, kDeleteHoldSeconds, "Hold to delete this match");
    }

    // One of the match's numbers, coloured where that says whether it is good.
    struct Figure {
        const char* label = nullptr;
        std::string value;
        ImU32 color = Palette::Text;
        std::string note;
    };

    std::vector<Figure> RateFigures(const Record& r) {
        const auto color = [&](const double fps) { return r.targetFps > 0 ? PerformanceColors::RateColor(fps, r.targetFps) : Palette::Text; };
        std::vector<Figure> figures{{"1% low", Grouped(r.onePercentLow), color(r.onePercentLow), {}}, {"0.1% low", Grouped(r.pointOnePercentLow), color(r.pointOnePercentLow), {}}};
        if (r.highestFps > 0.0) figures.push_back({"Highest FPS", Grouped(r.highestFps), color(r.highestFps), {}});
        return figures;
    }

    std::vector<Figure> OtherFigures(const Record& r) {
        std::vector<Figure> figures;
        const auto add = [&](const char* label, std::string value, const ImU32 color, std::string note = {}) { figures.push_back({label, std::move(value), color, std::move(note)}); };
        char text[48];
        std::snprintf(text, sizeof(text), "%.0f ms", r.worstFrameMs);
        // The cause is timed on the game thread and the figure at the screen,
        // so the two lengths agree only roughly.
        const MatchHistory::SlowCause& worst = r.slowFrames.worst;
        add("Worst frame", text, r.worstFrameMs >= 100.0 ? Palette::Danger : r.worstFrameMs > 33.4 ? Palette::Warning : Palette::Success, worst.ms >= r.worstFrameMs * 0.5 && worst.ms > 0.0 ? SlowCauseText(worst) : std::string());
        std::string hitchNote;
        if (r.hitch33Count > 0) {
            std::snprintf(text, sizeof(text), "%.1f a minute", HitchesPerMinute(r));
            hitchNote = text;
        }
        if (r.hitch100Count > 0) {
            std::snprintf(text, sizeof(text), ", %d over 100 ms", r.hitch100Count);
            hitchNote += text;
        }
        add("Hitches", std::to_string(r.hitch33Count), r.hitch33Count > 0 ? PerformanceColors::HitchColor(r.hitch33Count) : Palette::Success, std::move(hitchNote));
        std::string stabilityNote;
        if (r.targetFps > 0) {
            std::snprintf(text, sizeof(text), "at %d FPS or more", r.targetFps);
            stabilityNote = text;
        }
        std::snprintf(text, sizeof(text), "%.0f%%", r.stabilityPercent);
        add("Stability", text, r.targetFps > 0 ? PerformanceColors::RateColor(r.stabilityPercent, 95.0) : Palette::Text, std::move(stabilityNote));
        std::snprintf(text, sizeof(text), "%.0f ms", r.averagePingMs);
        add("Ping", text, PerformanceColors::PingColor(static_cast<int>(std::lround(r.averagePingMs))));
        std::snprintf(text, sizeof(text), "%.1f GB", r.peakMemoryMb / 1024.0);
        add("Peak memory", text, Palette::Text);
        add("Match length", Duration(r.matchSeconds), Palette::Text);
        return figures;
    }

    float FigureSize() {
        return std::round(ImGui::GetFontSize() * 1.45f);
    }

    // Large figures over their names, in `perRow` columns or, for zero, in as
    // few even rows as the width allows.
    void DrawFigures(const std::vector<Figure>& figures, int perRow = 0) {
        const int count = static_cast<int>(figures.size());
        const float font = ImGui::GetFontSize();
        const float smallSize = SmallFontSize();
        const float valueSize = FigureSize();
        const float width = ImGui::GetContentRegionAvail().x;
        if (perRow <= 0) {
            const float minimumCell = font * 6.8f;
            int rows = 1;
            while (rows<count&& static_cast<float>((count + rows - 1) / rows) * minimumCell> width)
                ++rows;
            perRow = (count + rows - 1) / rows;
        }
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
                const Figure& figure = figures[static_cast<std::size_t>(i)];
                ClippedTextAt(draw, ImVec2(x, y), cellRight, figure.value.c_str(), figure.color, true, valueSize);
                ClippedTextAt(draw, ImVec2(x, y + valueSize + 2.0f), cellRight, figure.label, Palette::TextMuted, false, smallSize);
                if (figure.note.empty()) continue;
                const char* note = figure.note.c_str();
                draw->AddText(ImGui::GetFont(), smallSize, ImVec2(x, y + valueSize + smallSize + 4.0f), Faded(Palette::TextFaint), note, nullptr, cellRight - x);
                notesHeight = std::max(notesHeight, ImGui::GetFont()->CalcTextSizeA(smallSize, FLT_MAX, cellRight - x, note).y + 2.0f);
            }
            y += valueSize + 2.0f + smallSize + notesHeight + rowGap;
        }
        ImGui::Dummy(ImVec2(width, y - rowGap - origin.y));
    }

    // Where the text after a cause's share and after a Boost label starts.
    float CauseIndent() {
        return std::round(ImGui::GetFontSize() * 3.5f);
    }

    // The colour a kind of cause has in every match.
    ImU32 CauseColor(const MatchHistory::SlowKind kind) {
        using MatchHistory::SlowKind;
        switch (kind) {
            case SlowKind::CleanUp:
                return Palette::Hue::Orange;
            case SlowKind::WindowsInput:
                return Palette::Hue::Pink;
            case SlowKind::Waiting:
                return Palette::Hue::Sky;
            case SlowKind::Files:
                return Palette::Hue::Teal;
            case SlowKind::WindowsMemory:
                return Palette::Hue::Yellow;
            default:
                return Palette::Hue::Violet;
        }
    }

    // The time the match's slow frames cost as a ring split by what caused
    // them, with the causes under it or, on a wide stretch, beside it.
    // Pointing at a part or its name puts its numbers in the middle.
    void SlowFrameCauses(const MatchHistory::SlowFrames& slow) {
        constexpr int kShownCauses = 5;
        constexpr double kSmallestShare = 0.01;
        // For a second cause of the same kind, in another module.
        constexpr ImU32 kSpareColors[] = {Palette::Hue::Coral, Palette::Hue::Green, Palette::Hue::Yellow, Palette::Hue::Teal, Palette::Hue::Pink, Palette::Hue::Orange, Palette::Hue::Sky, Palette::Hue::Violet};
        UiWidgets::RingShare shares[kShownCauses + 1];
        std::string labels[kShownCauses + 1];
        int count = 0;
        double listed = 0.0;
        const auto taken = [&](const ImU32 color) { return std::any_of(shares, shares + count, [color](const UiWidgets::RingShare& share) { return share.color == color; }); };
        for (const MatchHistory::SlowCause& cause : slow.causes) {
            if (count == kShownCauses || (count > 0 && cause.ms < slow.lostMs * kSmallestShare)) break;
            ImU32 color = CauseColor(cause.kind);
            if (taken(color)) color = *std::find_if_not(std::begin(kSpareColors), std::end(kSpareColors), taken);
            labels[count] = SlowCauseText(cause);
            shares[count] = {static_cast<float>(cause.ms), color};
            listed += cause.ms;
            ++count;
        }
        if (slow.lostMs - listed >= slow.lostMs * kSmallestShare) {
            labels[count] = "Everything else";
            shares[count] = {static_cast<float>(slow.lostMs - listed), Palette::Hue::Grey};
            ++count;
        }

        GroupTitle("What slowed frames down");
        const float font = ImGui::GetFontSize();
        const float smallSize = SmallFontSize();
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        const float radius = std::round(font * 4.7f);
        const float thickness = std::round(font * 1.25f);
        const float rowHeight = std::round(font * 1.45f);
        const float causesHeight = rowHeight * static_cast<float>(count);
        const bool beside = width >= font * 26.0f;
        const float causesLeft = beside ? origin.x + radius * 2.0f + font * 1.8f : origin.x;
        const float causesTop = beside ? origin.y + std::max(0.0f, std::round(radius - causesHeight * 0.5f)) : origin.y + radius * 2.0f + std::round(font * 0.8f);
        const float causesWidth = origin.x + width - causesLeft;
        const ImVec2 center(beside ? origin.x + radius : std::floor(origin.x + width * 0.5f), origin.y + radius);
        ImDrawList* draw = ImGui::GetWindowDrawList();

        ImGui::SetCursorScreenPos(ImVec2(center.x - radius, center.y - radius));
        ImGui::InvisibleButton("##slowRing", ImVec2(radius * 2.0f, radius * 2.0f));
        int lit = ImGui::IsItemHovered() ? UiWidgets::RingShareAt(ImGui::GetMousePos(), center, radius - thickness * 0.5f, thickness, shares, count) : -1;
        for (int i = 0; i < count; ++i) {
            ImGui::PushID(i);
            ImGui::SetCursorScreenPos(ImVec2(causesLeft, causesTop + rowHeight * static_cast<float>(i)));
            ImGui::InvisibleButton("##cause", ImVec2(std::max(1.0f, causesWidth), rowHeight));
            if (ImGui::IsItemHovered()) lit = i;
            ImGui::PopID();
        }

        const float swatch = std::round(smallSize * 0.62f);
        char text[48];
        for (int i = 0; i < count; ++i) {
            const float middle = causesTop + rowHeight * (static_cast<float>(i) + 0.5f);
            const float y = std::floor(middle - smallSize * 0.5f);
            const bool dimmed = lit >= 0 && lit != i;
            const auto shade = [dimmed](const ImU32 color) { return dimmed ? ScaleAlpha(color, 0.45f) : color; };
            const float swatchTop = std::floor(middle - swatch * 0.5f) + 1.0f;
            draw->AddRectFilled(ImVec2(causesLeft, swatchTop), ImVec2(causesLeft + swatch, swatchTop + swatch), Faded(shade(shares[i].color)), 2.0f);
            std::snprintf(text, sizeof(text), "%.0f%%", shares[i].amount / slow.lostMs * 100.0);
            TextAt(draw, ImVec2(causesLeft + swatch + font * 0.5f, y), text, shade(Palette::Text), true, smallSize);
            ClippedTextAt(draw, ImVec2(causesLeft + CauseIndent(), y), causesLeft + causesWidth, labels[i].c_str(), shade(Palette::TextMuted), false, smallSize);
        }

        UiWidgets::DrawRingShares(draw, center, radius - thickness * 0.5f, thickness, shares, count, lit);
        const float valueSize = std::round(font * 1.45f);
        const auto centered = [&](const char* line, const float y, const ImU32 color, const bool strong, const float size) { TextAt(draw, ImVec2(std::floor(center.x - TextWidth(line, strong, size) * 0.5f), y), line, color, strong, size); };
        const float top = std::floor(center.y - (valueSize + 2.0f + smallSize) * 0.5f);
        std::snprintf(text, sizeof(text), "%.1f s", (lit >= 0 ? shares[lit].amount : slow.lostMs) / 1000.0);
        centered(text, top, Palette::Text, true, valueSize);
        if (lit >= 0) {
            std::snprintf(text, sizeof(text), "%.0f%% of %.1f s", shares[lit].amount / slow.lostMs * 100.0, slow.lostMs / 1000.0);
        } else {
            std::snprintf(text, sizeof(text), "%s slow frame%s", Grouped(slow.count).c_str(), slow.count == 1 ? "" : "s");
        }
        centered(text, top + valueSize + 2.0f, Palette::TextMuted, false, smallSize);

        ImGui::SetCursorScreenPos(origin);
        ImGui::Dummy(ImVec2(width, std::max(origin.y + radius * 2.0f, causesTop + causesHeight) - origin.y));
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
        // Off where the match had nothing in common with a profile.
        BoostProfile closest = BoostProfile::Off;
        bool sameOptions = false;
        std::string added;
        std::string leftOut;
    };

    const BoostNote& BoostNoteOf(const Record& r) {
        static BoostNote note;
        if (note.match == r.finishedAt) return note;
        note = {};
        note.match = r.finishedAt;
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
        note.sameOptions = best.added.empty() && best.leftOut.empty();
        note.closest = closest;
        note.added = Listed(best.added);
        note.leftOut = Listed(best.leftOut);
        return note;
    }

    // A match that kept to one of the profiles has nothing more to say.
    bool HasBoostNote(const Record& r) {
        return r.boostProfile == BoostProfile::Custom || r.boostChanged;
    }

    // What a Custom match had on top of the profile it is closest to and left
    // out of it, and whether a match's options changed while it ran.
    void MatchBoost(const Record& r) {
        const BoostNote& note = BoostNoteOf(r);
        const bool custom = r.boostProfile == BoostProfile::Custom;
        const float smallSize = SmallFontSize();
        const float indent = CauseIndent();
        GroupTitle("Boost options");

        ImDrawList* draw = ImGui::GetWindowDrawList();
        const auto wrapped = [smallSize](const char* text, const ImU32 color) {
            ImGui::PushFont(nullptr, smallSize);
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(color));
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(text);
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
            ImGui::PopFont();
        };
        if (custom && note.closest != BoostProfile::Off) {
            const char* label = note.sameOptions ? "The same as " : "Closest to ";
            const ImVec2 line = ImGui::GetCursorScreenPos();
            TextAt(draw, line, label, Palette::TextMuted, false, smallSize);
            TextAt(draw, ImVec2(line.x + TextWidth(label, false, smallSize), line.y), ProfileName(note.closest), ProfileColor(note.closest), true, smallSize);
            ImGui::Dummy(ImVec2(1.0f, smallSize));
        }
        if (r.boostChanged) wrapped("Changed during the match", Palette::Warning);

        const auto names = [&](const char* label, const ImU32 color, const std::string& text) {
            if (text.empty()) return;
            const ImVec2 line = ImGui::GetCursorScreenPos();
            TextAt(draw, line, label, color, true, smallSize);
            ImGui::SetCursorScreenPos(ImVec2(line.x + indent, line.y));
            wrapped(text.c_str(), Palette::TextMuted);
        };
        names(note.closest == BoostProfile::Off ? "On" : "Added", Palette::Hue::Green, note.added);
        names("Left out", Palette::Hue::Coral, note.leftOut);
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
                return Palette::Hue::Violet;
            case EventKind::Respawn:
                return Palette::Hue::Teal;
            case EventKind::Kill:
                return e.value < 0.5f ? Palette::Hue::Sky : e.value < 1.5f ? Palette::Success : Palette::Warning;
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

    float TimelineMarkSize() {
        return std::round(SmallFontSize() * 0.8f);
    }

    // Your kills and deaths show whom you killed and who killed you, in
    // matches saved with that.
    bool HasPortrait(const Event& e) {
        return !e.champion.empty() && (e.kind == EventKind::Death || (e.kind == EventKind::Kill && e.value < 0.5f));
    }

    float EventPortraitSize() {
        return std::round(ImGui::GetFontSize() * 1.3f);
    }

    void DrawEventPortrait(ImDrawList* draw, const Event& e, const ImVec2 base) {
        constexpr float kFrame = 2.0f;
        const float size = EventPortraitSize();
        const ImVec2 minimum(std::round(base.x - size * 0.5f), base.y - size);
        draw->AddRectFilled(minimum, ImVec2(minimum.x + size, base.y), Faded(EventColor(e)), 4.0f);
        DrawPortrait(draw, ImVec2(minimum.x + kFrame, minimum.y + kFrame), size - kFrame * 2.0f, e.champion, 2.0f);
    }

    // Names the lines of the timeline and the marks this match has, over as
    // many lines as `width` needs. Returns the height it takes; without
    // `draw` it only measures that.
    float TimelineKey(ImDrawList* draw, const Timeline& timeline, const ImVec2 origin, const float width) {
        const float smallSize = SmallFontSize();
        const float markSize = TimelineMarkSize();
        struct Line {
            ImU32 color;
            const char* name;
        };
        const Line lines[] = {{kFpsColor, "Average FPS"}, {kSlowestColor, "Slowest frame"}};
        struct Entry {
            Event sample;
            const char* name;
        };
        const Entry entries[] = {
            {{0.0f, EventKind::Kill, 0.0f, {}, {}}, "Your kill"},
            {{0.0f, EventKind::Kill, 1.0f, {}, {}}, "Enemy died"},
            {{0.0f, EventKind::Kill, 2.0f, {}, {}}, "Ally died"},
            {{0.0f, EventKind::Death, 0.0f, {}, {}}, "You died"},
            {{0.0f, EventKind::Hitch, 50.0f, {}, {}}, "Hitch"},
            {{0.0f, EventKind::Respawn, 0.0f, {}, {}}, "Respawned"},
            {{0.0f, EventKind::BoostChange, 0.0f, {}, {}}, "Boost changed"},
            {{0.0f, EventKind::Background, 0.0f, {}, {}}, "In the background"},
        };
        const float lineHeight = smallSize + 4.0f;
        float x = origin.x;
        float y = origin.y;
        for (const Line& line : lines) {
            const float lineWidth = std::round(markSize * 1.4f);
            const float middle = y + std::round(smallSize * 0.55f);
            if (draw) draw->AddLine(ImVec2(x, middle), ImVec2(x + lineWidth, middle), Faded(line.color), kLineThickness);
            x += lineWidth + smallSize * 0.4f;
            if (draw) TextAt(draw, ImVec2(x, y), line.name, Palette::TextMuted, false, smallSize);
            x += TextWidth(line.name, false, smallSize) + smallSize;
        }
        for (const Entry& entry : entries) {
            const auto isEntry = [&](const Event& e) { return e.kind == entry.sample.kind && (e.kind != EventKind::Kill || e.value == entry.sample.value); };
            if (std::none_of(timeline.events.begin(), timeline.events.end(), isEntry)) continue;
            const float entryWidth = markSize + smallSize * 0.4f + TextWidth(entry.name, false, smallSize);
            if (x > origin.x && x + entryWidth > origin.x + width) {
                x = origin.x;
                y += lineHeight;
            }
            const auto pictured = [&](const Event& e) { return isEntry(e) && HasPortrait(e); };
            if (draw && std::any_of(timeline.events.begin(), timeline.events.end(), pictured)) {
                draw->AddRect(ImVec2(x + 1.0f, y + smallSize - markSize + 1.0f), ImVec2(x + markSize - 1.0f, y + smallSize - 1.0f), Faded(EventColor(entry.sample)), 2.0f, ImDrawFlags_None, 2.0f);
            } else if (draw) {
                DrawEventMark(draw, entry.sample, ImVec2(x + markSize * 0.5f, y + smallSize), markSize);
            }
            x += markSize + smallSize * 0.4f;
            if (draw) TextAt(draw, ImVec2(x, y), entry.name, Palette::TextMuted, false, smallSize);
            x += TextWidth(entry.name, false, smallSize) + smallSize;
        }
        return y + lineHeight - origin.y;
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

    // Fills the room between a line and `bottom`. Quads with smoothed edges
    // would leave a seam at every point of the line.
    void FillUnder(ImDrawList* draw, const std::vector<ImVec2>& points, const float bottom, const ImU32 color) {
        if (points.size() < 2) return;
        const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
        const int count = static_cast<int>(points.size());
        draw->PrimReserve((count - 1) * 6, count * 2);
        const unsigned int first = draw->_VtxCurrentIdx;
        for (const ImVec2& point : points) {
            draw->PrimWriteVtx(point, uv, color);
            draw->PrimWriteVtx(ImVec2(point.x, bottom), uv, color);
        }
        for (int i = 0; i + 1 < count; ++i) {
            const unsigned int left = first + static_cast<unsigned int>(i) * 2;
            for (const unsigned int corner : {0u, 1u, 3u, 0u, 3u, 2u})
                draw->PrimWriteIdx(static_cast<ImDrawIdx>(left + corner));
        }
    }

    // Average FPS of each stretch of the match with the slowest frame of the
    // stretch on the same scale, the events underneath, and a zoom that a
    // drag picks. Zoomed out, each pixel shows the spread of its stretches.
    // The plot takes what its header, its times, and its key leave of `height`,
    // and no less than fits a graph.
    void MatchTimeline(const Timeline& t, const float height) {
        const std::size_t count = t.fps.size();
        if (count < 2 || t.seconds <= 0.0) {
            UiWidgets::Caption("No timeline was saved for this match.");
            return;
        }
        const double bucket = t.seconds;
        const double total = static_cast<double>(count) * bucket;
        const float bottom = ImGui::GetCursorScreenPos().y + height;
        TimelineHeader(total);

        const float smallSize = SmallFontSize();
        const float axisWidth = std::round(TextWidth("0000", false, smallSize) + 8.0f);
        const float markSize = TimelineMarkSize();
        const float eventsHeight = (std::any_of(t.events.begin(), t.events.end(), HasPortrait) ? EventPortraitSize() : markSize) + 6.0f;
        const float timeHeight = smallSize + 4.0f;
        const float width = std::max(axisWidth + 1.0f, ImGui::GetContentRegionAvail().x);
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const float keyGap = std::round(smallSize * 0.5f);
        const float keyHeight = TimelineKey(nullptr, t, origin, width);
        const float plotHeight = std::max(ImGui::GetFontSize() * 6.5f, std::floor(bottom - origin.y - eventsHeight - timeHeight - keyGap - keyHeight));
        const float keyTop = origin.y + plotHeight + eventsHeight + timeHeight + keyGap;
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
        TimelineKey(ImGui::GetWindowDrawList(), t, ImVec2(origin.x, keyTop), width);
        ImGui::SetCursorScreenPos(origin);
        ImGui::Dummy(ImVec2(width, keyTop + keyHeight - origin.y));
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
        draw->AddLine(ImVec2(plotLeft, targetY), ImVec2(plotRight, targetY), Faded(WithAlpha(Palette::Text, 70)), 1.0f);
        std::vector<ImVec2> averages;
        std::vector<ImVec2> slowest;
        averages.reserve(columns.size());
        slowest.reserve(columns.size());
        for (const Column& column : columns) {
            averages.emplace_back(column.x, yOf(column.mean));
            slowest.emplace_back(column.x, yOf(column.worstMs > 0.0f ? 1000.0 / column.worstMs : 0.0));
        }
        FillUnder(draw, averages, plotBottom, Faded(WithAlpha(kFpsColor, 42)));
        FillUnder(draw, slowest, plotBottom, Faded(WithAlpha(kSlowestColor, 46)));
        draw->AddPolyline(slowest.data(), static_cast<int>(slowest.size()), Faded(kSlowestColor), ImDrawFlags_None, 1.2f);
        if (per > 1) {
            const ImU32 spread = Faded(WithAlpha(kFpsColor, 70));
            for (const Column& column : columns)
                draw->AddLine(ImVec2(column.x, yOf(column.high)), ImVec2(column.x, yOf(column.low)), spread, 1.0f);
        }
        draw->AddPolyline(averages.data(), static_cast<int>(averages.size()), Faded(kFpsColor), ImDrawFlags_None, kLineThickness);
        for (const Event& e : t.events) {
            if (e.seconds < axis.start || e.seconds > axis.end) continue;
            if (e.kind != EventKind::Death && e.kind != EventKind::BoostChange && e.kind != EventKind::Respawn) continue;
            const float x = axis.X(e.seconds);
            draw->AddLine(ImVec2(x, plotTop), ImVec2(x, plotBottom), Faded(WithAlpha(EventColor(e), 70)), 1.0f);
        }
        draw->PopClipRect();

        // Events under the plot.
        draw->PushClipRect(ImVec2(plotLeft, plotBottom), ImVec2(plotRight, stripBottom), true);
        for (const bool portraits : {false, true}) {
            for (const Event& e : t.events) {
                if (e.seconds < axis.start || e.seconds > axis.end || HasPortrait(e) != portraits) continue;
                const ImVec2 base(axis.X(e.seconds), stripBottom - 2.0f);
                if (portraits) {
                    DrawEventPortrait(draw, e, base);
                } else {
                    DrawEventMark(draw, e, base, markSize);
                }
            }
        }
        draw->PopClipRect();

        // The range being picked.
        const ImVec2 mouse = ImGui::GetMousePos();
        if (g_selecting && active) {
            const float from = std::clamp(std::min(g_selectionStartX, mouse.x), plotLeft, plotRight);
            const float to = std::clamp(std::max(g_selectionStartX, mouse.x), plotLeft, plotRight);
            draw->AddRectFilled(ImVec2(from, plotTop), ImVec2(to, plotBottom), Faded(WithAlpha(Palette::Text, 36)));
            draw->AddLine(ImVec2(from, plotTop), ImVec2(from, plotBottom), Faded(Palette::Text), 1.0f);
            draw->AddLine(ImVec2(to, plotTop), ImVec2(to, plotBottom), Faded(Palette::Text), 1.0f);
        }

        if (!hovered || mouse.x < plotLeft || mouse.x > plotRight) return;
        const double at = std::clamp(axis.Seconds(mouse.x), 0.0, total);
        const std::size_t index = std::min(count - 1, static_cast<std::size_t>(at / bucket));
        const std::size_t columnIndex = std::min(columns.size() - 1, (std::max(index, first) - first) / per);
        const Column& column = columns[columnIndex];
        draw->AddLine(ImVec2(column.x, plotTop), ImVec2(column.x, stripBottom), Faded(WithAlpha(Palette::Text, 70)), 1.0f);
        draw->AddCircleFilled(ImVec2(column.x, yOf(column.mean)), kDotRadius + 1.0f, Faded(kFpsColor), 12);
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

    bool HasSlowFrameCauses(const Record& r) {
        return r.slowFrames.count > 0 && r.slowFrames.lostMs > 0.0 && !r.slowFrames.causes.empty();
    }

    bool HasCauses(const Record& r) {
        return HasSlowFrameCauses(r) || HasBoostNote(r);
    }

    // What the chosen match's figures come from: its slow frames and the
    // options it ran with.
    void MatchCauses(const Record& r) {
        if (HasSlowFrameCauses(r)) SlowFrameCauses(r.slowFrames);
        if (HasBoostNote(r)) MatchBoost(r);
    }

    // The same in a column of its own, which scrolls where a long list of
    // options is taller than it.
    void CausesColumn(const Record& r, const ImVec2 size) {
        UiWidgets::PrepareSmoothScroll("historyCauses");
        if (ImGui::BeginChild("historyCauses", size, ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBackground)) {
            UiWidgets::FinishSmoothScroll();
            MatchCauses(r);
            UiWidgets::ScrollAffordance();
        } else {
            UiWidgets::FinishSmoothScroll();
        }
        ImGui::EndChild();
    }

    void TimelineBlock(const Record& r, const float bottom) {
        ImGui::Dummy(ImVec2(0.0f, std::round(ImGui::GetFontSize() * 0.4f)));
        if (const Timeline* timeline = TimelineOf(r)) {
            MatchTimeline(*timeline, bottom - ImGui::GetCursorScreenPos().y);
        } else {
            UiWidgets::Caption("No timeline was saved for this match.");
        }
    }

    void DeleteFailure(const Record& r) {
        if (g_deleteFailed == r.finishedAt) UiWidgets::StatusLine(Tone::Danger, "Could not delete this match");
    }

    // The match in two parts beside each other: what it is, its frame rates,
    // and its timeline, which fills what is left of `height`, and on the
    // right, `sideWidth` wide, its map over its other numbers. Returns true
    // when the player deleted the match.
    bool WideDetail(const Record& r, const float height, const float sideWidth, const float gap) {
        const float font = ImGui::GetFontSize();
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        const float mainWidth = width - sideWidth - gap;
        const HeadingLayout layout = LayOutHeading();

        float bottom = origin.y;
        {
            const Region main(origin, mainWidth);
            const std::vector<Figure> rates = RateFigures(r);
            const float ratesWidth = std::round(font * 6.4f) * static_cast<float>(rates.size());
            const float ratesLeft = origin.x + mainWidth - ratesWidth;
            MatchHeading(r, origin, ratesLeft - font);
            {
                const Region beside(ImVec2(ratesLeft, origin.y + layout.valueTop + std::round((layout.valueSize - FigureSize()) * kBaseline)), ratesWidth);
                DrawFigures(rates, static_cast<int>(rates.size()));
            }
            ImGui::SetCursorScreenPos(origin);
            ImGui::Dummy(ImVec2(mainWidth, layout.height));
            DeleteFailure(r);
            TimelineBlock(r, origin.y + height);
            bottom = main.Bottom();
        }

        const float sideLeft = origin.x + mainWidth + gap;
        const ImVec2 picture(sideWidth, std::round(std::min(sideWidth * 0.54f, height - font * 10.5f)));
        bool deleteMatch = false;
        {
            const Region side(ImVec2(sideLeft, origin.y), sideWidth);
            deleteMatch = MatchPicture(r, ImVec2(sideLeft, origin.y), picture);
            ImGui::SetCursorScreenPos(ImVec2(sideLeft, origin.y + picture.y + std::round(font * 0.9f)));
            DrawFigures(OtherFigures(r), 3);
            bottom = std::max(bottom, side.Bottom());
        }

        ImGui::SetCursorScreenPos(origin);
        ImGui::Dummy(ImVec2(width, bottom - origin.y));
        return deleteMatch;
    }

    // The same one under the other, with the map beside the match's names
    // where it fits.
    bool NarrowDetail(const Record& r, const float height) {
        const float font = ImGui::GetFontSize();
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        const HeadingLayout layout = LayOutHeading();
        const float right = origin.x + width;
        const float namesRight = MatchHeading(r, origin, right - ImGui::GetFrameHeight() - font * 0.5f);
        const float pictureLeft = std::max(namesRight + font * 1.6f, right - std::round(layout.height * 2.7f));
        const bool pictured = right - pictureLeft >= layout.height * 1.5f;
        const bool deleteMatch = MatchPicture(r, ImVec2(pictured ? pictureLeft : right, origin.y), pictured ? ImVec2(right - pictureLeft, layout.height) : ImVec2());
        ImGui::SetCursorScreenPos(origin);
        ImGui::Dummy(ImVec2(width, layout.height));
        DeleteFailure(r);

        ImGui::Dummy(ImVec2(0.0f, std::round(font * 0.4f)));
        std::vector<Figure> figures = RateFigures(r);
        for (Figure& figure : OtherFigures(r))
            figures.push_back(std::move(figure));
        DrawFigures(figures);
        TimelineBlock(r, origin.y + height);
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
        if (matches.empty()) return;
        const std::size_t next = std::min(index, matches.size() - 1);
        g_selectedMatch = matches[next].finishedAt;
        BringIntoView(next, matches.size());
    }

    void NoMatches() {
        if (MatchHistory::Loading()) {
            UiWidgets::StatusLine(Tone::Neutral, "Reading saved matches", nullptr, true);
            return;
        }
        UiWidgets::Notice(Tone::Neutral, "No saved matches yet", "Every match you finish shows up here. Short matches and the shooting range are skipped.");
        ImGui::Spacing();
        HistoryActions();
        UnreadableNote();
    }
} // namespace

namespace PerformanceHistoryUi {
    void Render() {
        // The view holds no settings for the search to find.
        if (UiWidgets::ReadingForSearch()) return;

        const std::vector<Record>& matches = MatchHistory::Matches();
        if (matches.empty()) {
            NoMatches();
            return;
        }

        const std::size_t selected = SelectedIndex(matches);
        MatchGraph(matches, selected);
        const float font = ImGui::GetFontSize();
        ImGui::Dummy(ImVec2(0.0f, std::round(font * 0.2f)));

        // The chosen match and beside it what its figures come from, which
        // goes under it on a page of fewer than three columns.
        const Grid grid = PageGrid();
        const Record& r = matches[selected];
        const float width = ImGui::GetContentRegionAvail().x;
        const bool causes = HasCauses(r);
        const bool causesBeside = causes && grid.columns >= 3;
        const float detailWidth = causesBeside ? width - grid.column - grid.gap : width;

        // Both end above the dock. The heights come from the page alone: one
        // read back from what was drawn is a frame old, and a graph that
        // fills the rest would chase it.
        const float room = std::max(font * 20.0f, PageRoom());
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        float bottom = origin.y + room;
        bool deleteMatch = false;
        {
            const Region detail(origin, detailWidth);
            deleteMatch = grid.columns == 4 ? WideDetail(r, room, grid.column, grid.gap) : NarrowDetail(r, room);
            if (causes && !causesBeside) {
                ImGui::Dummy(ImVec2(0.0f, std::round(font * 0.6f)));
                MatchCauses(r);
            }
            bottom = std::max(bottom, detail.Bottom());
        }
        if (causesBeside) {
            ImGui::SetCursorScreenPos(ImVec2(origin.x + detailWidth + grid.gap, origin.y));
            CausesColumn(r, ImVec2(grid.column, bottom - origin.y));
        }
        ImGui::SetCursorScreenPos(origin);
        ImGui::Dummy(ImVec2(width, bottom - origin.y));
        if (deleteMatch) DeleteMatch(matches, selected);
    }
} // namespace PerformanceHistoryUi
