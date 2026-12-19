#pragma once

#include "src/Runtime/ProductExtension.h"

// Measures true GPU frame time on Direct3D 11 using a non-blocking ring of
// timestamp queries. Creates no queries and issues zero D3D11 calls while
// disabled.
namespace GpuTimer {
    // Presentation thread, once per Present.
    void OnPresent(const ProductPresentFrame& frame, bool enabled);
    // Presentation thread, before buffers are resized or destroyed.
    void OnResize();
    // Any thread. Latest smoothed GPU frame time in milliseconds, or 0 when
    // unavailable or disabled.
    double GpuTimeMs();
} // namespace GpuTimer
