#pragma once

#include "src/Runtime/ProductExtension.h"

// UE3's FD3D11DynamicRHI has no D3D11 state cache: it calls IASetIndexBuffer,
// IASetPrimitiveTopology, OMSetBlendState, OMSetDepthStencilState, RSSetState,
// PSSetSamplers, PSSetShaderResources, and VS/PSSetConstantBuffers redundantly
// on almost every draw call (including Scaleform UI), and copies + hashes
// 40-272 byte descriptors through TMap::Find on every state bind. This hooks
// both the immediate context's vtable and FD3D11DynamicRHI's FindOrCreate*
// state-object lookups while keeping rendered output bit-for-bit identical.
//
// Zero hooks are installed while off. Deferred contexts pass straight through.
namespace D3D11StateCache {
    enum class Status {
        Off,
        Active,
        Unsupported,
    };

    // Render thread, once per Present.
    void OnPresent(const ProductPresentFrame& frame, bool enabled);
    // Render thread, before SwapChain::ResizeBuffers.
    void OnResize();
    Status CurrentStatus();
} // namespace D3D11StateCache
