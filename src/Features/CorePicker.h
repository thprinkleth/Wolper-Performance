#pragma once

namespace CorePicker {
    // CPU tiles with live usage. A left click sets the game thread's CPU and,
    // when `renderCpu` is given, a right click sets the render thread's. A
    // CPU is -1 while it is picked automatically.
    void Render(int& gameCpu, int* renderCpu);
} // namespace CorePicker
