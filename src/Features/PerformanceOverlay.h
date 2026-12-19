#pragma once

bool ShouldRenderPerformanceOverlay();
void RenderPerformanceOverlay();

// Lets the player drag the panel to a custom spot. The caller closes the menu.
void BeginPerformancePanelMove();
bool IsPerformancePanelMoving();
// True once after each move, so its result gets saved.
bool ConsumePerformancePanelMoveEnded();
