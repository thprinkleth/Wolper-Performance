#pragma once

#include <cstdint>

#include "src/Runtime/ProductExtension.h"

namespace PerformanceUi {
    std::uint32_t __cdecl RenderTab(ImGuiContext*, int, ImGuiMemAllocFunc, ImGuiMemFreeFunc, void*);
    void __cdecl RenderOverlay(ImGuiContext*, ImGuiMemAllocFunc, ImGuiMemFreeFunc, void*, bool);
    void __cdecl DrawGlyph(ImDrawList*, ImVec2, float, ImU32);
} // namespace PerformanceUi
