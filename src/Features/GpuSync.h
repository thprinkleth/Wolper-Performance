#pragma once

#include <cstdint>

// Optimizes Paladins's D3D11 GPU query wait loops:
// 1. Patches FD3D11DynamicRHI::GetQueryData's occlusion-query spin loop to
//    pass D3D11_ASYNC_GETDATA_DONOTFLUSH instead of flushing on every poll.
// 2. Replaces FD3D11EventQuery::WaitForCompletion's tight flush-spin with a
//    single flush followed by D3D11_ASYNC_GETDATA_DONOTFLUSH + pause polling.
namespace GpuSync {
    enum class Status {
        Off,
        Active,
        Partial,
        Unsupported,
    };

    // Game thread, once per frame. `measureFrameWait` times the render
    // thread's wait for the GPU at the end of each frame.
    void Update(bool enabled, bool measureFrameWait);
    Status CurrentStatus();
    // Any thread. How long the render thread last waited for the GPU, in
    // performance-counter ticks, or 0 if it has not waited since the last
    // call.
    std::int64_t TakeFrameWaitTicks();
} // namespace GpuSync
