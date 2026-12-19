#include "CorePicker.h"
#include "CpuMonitor.h"
#include "DedicatedCore.h"

#include <algorithm>
#include <cfloat>
#include <climits>
#include <cmath>
#include <cstdio>
#include <vector>

#include "ext/imgui/imgui.h"
#include "src/Overlay/OverlayMenuTheme.h"
#include "src/Overlay/UiColor.h"
#include "src/Overlay/UiFeedback.h"
#include "src/Overlay/UiWidgets.h"

namespace {
    using CpuMonitor::Cpu;
    namespace Palette = OverlayMenuTheme::Palette;

    constexpr float kTilePadding = 7.f;
    constexpr float kSiblingGap = 3.f;
    constexpr float kCoreGap = 10.f;

    // A tag only appears when CPUs differ in that class.
    class CpuTags {
    public:
        explicit CpuTags(const std::vector<Cpu>& cpus) {
            for (const Cpu& cpu : cpus) {
                m_minEfficiency = (std::min)(m_minEfficiency, cpu.set.efficiencyClass);
                m_maxEfficiency = (std::max)(m_maxEfficiency, cpu.set.efficiencyClass);
                m_minScheduling = (std::min)(m_minScheduling, cpu.set.schedulingClass);
                m_maxScheduling = (std::max)(m_maxScheduling, cpu.set.schedulingClass);
                (cpu.set.extraCache ? m_withExtraCache : m_withoutExtraCache) = true;
            }
        }
        bool Any() const {
            return ExtraCacheDiffers() || m_minEfficiency < m_maxEfficiency || m_minScheduling < m_maxScheduling;
        }
        const char* For(const Cpu& cpu) const {
            if (cpu.set.efficiencyClass < m_maxEfficiency) return "E-core";
            if (ExtraCacheDiffers() && cpu.set.extraCache) return "Extra cache";
            if (m_minScheduling < m_maxScheduling && cpu.set.schedulingClass == m_maxScheduling) return "Fastest";
            return nullptr;
        }

    private:
        bool ExtraCacheDiffers() const {
            return m_withExtraCache && m_withoutExtraCache;
        }

        int m_minEfficiency = INT_MAX;
        int m_maxEfficiency = INT_MIN;
        int m_minScheduling = INT_MAX;
        int m_maxScheduling = INT_MIN;
        bool m_withExtraCache = false;
        bool m_withoutExtraCache = false;
    };

    float SmallFontSize() {
        return std::round(ImGui::GetFontSize() * 0.85f);
    }

    float TileHeight(const bool tagged) {
        return kTilePadding * 2.f + ImGui::GetFontSize() + 9.f + (tagged ? SmallFontSize() + 5.f : 0.f);
    }

    // Game and Render are those threads' CPUs; Reserved is another CPU on
    // one of their cores.
    enum class TileMark {
        None,
        Game,
        Render,
        Reserved
    };

    // Returns the mouse button that clicked the tile, or -1. Right clicks
    // count only when `rightClicks` is set.
    int CpuTile(const Cpu& cpu, const char* tag, const TileMark mark, const ImVec2& size, const bool rightClicks) {
        const ImVec2 minimum = ImGui::GetCursorScreenPos();
        const ImVec2 maximum(minimum.x + size.x, minimum.y + size.y);
        ImGui::PushID(cpu.set.cpu);
        const bool clicked = ImGui::InvisibleButton("##cpu", size, ImGuiButtonFlags_MouseButtonLeft | (rightClicks ? ImGuiButtonFlags_MouseButtonRight : 0));
        ImGui::PopID();
        const bool hovered = ImGui::IsItemHovered();
        if (ImGui::IsItemActivated()) UiFeedback::Play(UiFeedback::Sound::Click);
        if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

        // GetColorU32 applies the style alpha, so tiles fade in with the page.
        // A picked CPU takes the accent ring of a chosen tile; another CPU on
        // a reserved core gets a fainter ring.
        const bool picked = mark == TileMark::Game || mark == TileMark::Render;
        const ImU32 accent = ImGui::ColorConvertFloat4ToU32(ImGui::GetStyleColorVec4(ImGuiCol_SliderGrab));
        const ImU32 fill = picked ? UiColor::Lerp(Palette::Fill, accent, 0.22f) : hovered ? Palette::FillHover : Palette::Fill;
        constexpr float rounding = OverlayMenuTheme::Metrics::ControlRounding + 1.0f;
        ImDrawList* draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(minimum, maximum, ImGui::GetColorU32(fill), rounding);
        if (picked || mark == TileMark::Reserved) draw->AddRect(ImVec2(minimum.x + 1.0f, minimum.y + 1.0f), ImVec2(maximum.x - 1.0f, maximum.y - 1.0f), ImGui::GetColorU32(ImGuiCol_SliderGrab, picked ? 1.0f : 0.45f), rounding - 1.0f, 0, picked ? 2.0f : 1.0f);

        ImFont* font = ImGui::GetFont();
        const float fontSize = ImGui::GetFontSize();
        const float smallSize = SmallFontSize();
        const float left = minimum.x + kTilePadding;
        const float right = maximum.x - kTilePadding;
        float y = minimum.y + kTilePadding;
        char label[16];
        std::snprintf(label, sizeof(label), "CPU %d", cpu.set.cpu);
        draw->AddText(picked ? OverlayMenuTheme::StrongFont() : font, fontSize, ImVec2(left, y), ImGui::GetColorU32(picked ? ImGuiCol_CheckMark : ImGuiCol_Text), label);
        char usage[8];
        std::snprintf(usage, sizeof(usage), "%.0f%%", cpu.usage * 100.f);
        const float usageWidth = font->CalcTextSizeA(smallSize, FLT_MAX, 0.f, usage).x;
        draw->AddText(font, smallSize, ImVec2(right - usageWidth, y + fontSize - smallSize), ImGui::GetColorU32(Palette::TextMuted), usage);

        // Usage bar; its amber start is time spent in interrupts and DPCs.
        y += fontSize + 5.f;
        const float barWidth = right - left;
        draw->AddRectFilled(ImVec2(left, y), ImVec2(right, y + 4.f), ImGui::GetColorU32(Palette::BoxBg), 2.f);
        draw->AddRectFilled(ImVec2(left, y), ImVec2(left + barWidth * UiColor::Clamp01(cpu.usage), y + 4.f), picked ? ImGui::GetColorU32(ImGuiCol_CheckMark) : ImGui::GetColorU32(Palette::TextMuted), 2.f);
        if (cpu.interrupts > 0.f) draw->AddRectFilled(ImVec2(left, y), ImVec2(left + barWidth * UiColor::Clamp01(cpu.interrupts), y + 4.f), ImGui::GetColorU32(Palette::Warning), 2.f);
        if (tag) draw->AddText(font, smallSize, ImVec2(left, y + 9.f), ImGui::GetColorU32(Palette::TextFaint), tag);

        if (!clicked) return -1;
        return ImGui::IsMouseReleased(ImGuiMouseButton_Right) ? ImGuiMouseButton_Right : ImGuiMouseButton_Left;
    }

    void TextLine(const ImU32 color, const char* text) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(color));
        ImGui::TextUnformatted(text);
        ImGui::PopStyleColor();
    }

    void CpuTooltip(const Cpu& cpu, const char* tag, const TileMark mark, const bool rightClicks) {
        UiWidgets::BeginTooltip();
        ImGui::Text("CPU %d, core %d", cpu.set.cpu, cpu.coreNumber);
        if (tag) {
            ImGui::SameLine();
            TextLine(Palette::TextFaint, tag);
        }
        char usage[64];
        std::snprintf(usage, sizeof(usage), "%.0f%% used, %.1f%% by hardware interrupts", cpu.usage * 100.f, cpu.interrupts * 100.f);
        TextLine(Palette::TextMuted, usage);
        ImGui::Spacing();
        if (cpu.processes.empty()) {
            TextLine(Palette::TextMuted, "No busy programs prefer this CPU.");
        } else {
            TextLine(Palette::TextMuted, "Programs that prefer this CPU");
            // Shares are right-aligned in a column before the names.
            const float column = ImGui::GetCursorPosX() + ImGui::GetFontSize() * 3.f;
            for (const auto& process : cpu.processes) {
                char share[16];
                std::snprintf(share, sizeof(share), "%.1f%%", process.share * 100.f);
                ImGui::SetCursorPosX(column - ImGui::CalcTextSize(share).x);
                TextLine(Palette::TextMuted, share);
                ImGui::SameLine(column + 10.f);
                ImGui::TextUnformatted(process.name.c_str());
            }
        }
        ImGui::Spacing();
        TextLine(Palette::TextMuted, mark == TileMark::Game ? "The game runs here." : mark == TileMark::Render ? "Graphics run here." : rightClicks ? "Left-click to run the game here, right-click for graphics." : "Click to run the game here.");
        UiWidgets::EndTooltip();
    }
} // namespace

namespace CorePicker {
    void Render(int& gameCpu, int* renderCpu) {
        const bool active = DedicatedCore::CurrentStatus() == DedicatedCore::Status::Active;
        const int gameAt = active ? DedicatedCore::ReservedCpu() : -1;
        const int renderAt = DedicatedCore::RenderStatus() == DedicatedCore::Status::Active ? DedicatedCore::RenderCpu() : -1;
        const bool rightClicks = renderCpu != nullptr;

        if ((gameCpu >= 0 || (renderCpu && *renderCpu >= 0)) && UiWidgets::SmallButton("Pick automatically")) {
            gameCpu = -1;
            if (renderCpu) *renderCpu = -1;
        }

        const auto snapshot = CpuMonitor::Watch({DedicatedCore::GameThread(), gameAt}, {DedicatedCore::RenderThread(), renderAt});
        if (!snapshot) {
            UiWidgets::StatusLine(UiWidgets::Tone::Neutral, "Measuring CPU usage", nullptr, true);
            return;
        }
        const std::vector<Cpu>& cpus = snapshot->cpus;

        int gameCore = -1;
        int renderCore = -1;
        for (const Cpu& cpu : cpus) {
            if (cpu.set.cpu == gameAt) gameCore = cpu.coreNumber;
            if (cpu.set.cpu == renderAt) renderCore = cpu.coreNumber;
        }
        const CpuTags tags(cpus);
        // A reserved CPU names its thread on the tag line.
        const ImVec2 tileSize(ImGui::GetFontSize() * 5.5f, TileHeight(tags.Any() || gameAt >= 0));
        const float right = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;

        ImGui::PushID("CpuPicker");
        for (std::size_t index = 0; index < cpus.size(); ++index) {
            const Cpu& cpu = cpus[index];
            if (index > 0 && cpus[index - 1].coreNumber == cpu.coreNumber) {
                ImGui::SameLine(0.f, kSiblingGap);
            } else if (index > 0) {
                // A core's CPUs stay on one line.
                std::size_t siblings = 1;
                while (index + siblings < cpus.size() && cpus[index + siblings].coreNumber == cpu.coreNumber)
                    ++siblings;
                const float width = static_cast<float>(siblings) * (tileSize.x + kSiblingGap) - kSiblingGap;
                if (ImGui::GetItemRectMax().x + kCoreGap + width <= right) ImGui::SameLine(0.f, kCoreGap);
            }
            const TileMark mark = cpu.set.cpu == gameAt ? TileMark::Game : cpu.set.cpu == renderAt ? TileMark::Render : cpu.coreNumber == gameCore || cpu.coreNumber == renderCore ? TileMark::Reserved : TileMark::None;
            const char* tag = mark == TileMark::Game ? "Game" : mark == TileMark::Render ? "Graphics" : tags.For(cpu);
            const int button = CpuTile(cpu, tag, mark, tileSize, rightClicks);
            if (button == ImGuiMouseButton_Left) gameCpu = cpu.set.cpu;
            if (button == ImGuiMouseButton_Right) *renderCpu = cpu.set.cpu;
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) CpuTooltip(cpu, tag, mark, rightClicks);
        }
        ImGui::PopID();
    }
} // namespace CorePicker
