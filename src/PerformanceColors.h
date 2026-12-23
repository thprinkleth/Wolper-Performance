#pragma once

#include "ext/imgui/imgui.h"
#include "src/Overlay/OverlayMenuTheme.h"
#include "src/PerformanceState.h"

// What colours mean in this product, the same in the in-game panel, on the
// Boost view, and in the history: a number is good, middling, or bad, and
// each Boost profile has a colour of its own.
namespace PerformanceColors {
    namespace Palette = OverlayMenuTheme::Palette;

    inline ImU32 RateColor(const double value, const double target) {
        if (value <= 0.0) return Palette::TextMuted;
        if (value >= target) return Palette::Success;
        if (value >= target * 0.75) return Palette::Warning;
        return Palette::Danger;
    }

    inline ImU32 PingColor(const int ping) {
        if (ping <= 0) return Palette::TextMuted;
        if (ping < 60) return Palette::Success;
        if (ping < 120) return Palette::Warning;
        return Palette::Danger;
    }

    inline ImU32 HitchColor(const int hitches) {
        return hitches > 0 ? Palette::Warning : Palette::Text;
    }

    inline ImU32 ProfileColor(const PerformanceProduct::BoostProfile profile) {
        using PerformanceProduct::BoostProfile;
        switch (profile) {
            case BoostProfile::Minimal:
                return Palette::Hue::Sky;
            case BoostProfile::Recommended:
                return Palette::Hue::Green;
            case BoostProfile::Maximum:
                return Palette::Hue::Orange;
            case BoostProfile::Custom:
                return Palette::Hue::Violet;
            default:
                return Palette::Hue::Grey;
        }
    }
} // namespace PerformanceColors
