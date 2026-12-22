#pragma once

#include "ext/imgui/imgui.h"
#include "PerformanceMonitor.h"
#include "src/PerformanceState.h"

bool ShouldRenderPerformanceOverlay();
void RenderPerformanceOverlay();

// The share of the screen's width and height a preset spot holds the panel at,
// anchored at the same share of the panel.
ImVec2 PerformancePanelAnchor(PerformanceProduct::Position position);

struct PerformancePanelRect {
    ImVec2 minimum;
    ImVec2 maximum;
};

// Draws the panel with these numbers at its place on a small screen, inside
// the current window. It is drawn larger than to scale, so it can be read, and
// smaller where it would not fit. It takes no input.
PerformancePanelRect RenderPerformancePanelPreview(const ImVec2& screenMinimum, const ImVec2& screenMaximum, const PerformanceMonitor::Snapshot& snapshot);

// Lets the player drag the panel to a custom spot. The caller closes the menu.
void BeginPerformancePanelMove();
bool IsPerformancePanelMoving();
// True once after each move, so its result gets saved.
bool ConsumePerformancePanelMoveEnded();
