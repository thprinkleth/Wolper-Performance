#include "D3D11StateCache.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <d3d11.h>
#include <intrin.h>
#include <wrl/client.h>

#include "src/Hooks/DetourTransaction.h"
#include "src/Platform/ModuleScanner.h"

namespace {
    using D3D11StateCache::Status;

    // ID3D11DeviceContext vtable slot indices (verified against Windows SDK d3d11.h).
    constexpr int kSlotVSSetConstantBuffers = 7;
    constexpr int kSlotPSSetShaderResources = 8;
    constexpr int kSlotPSSetShader = 9;
    constexpr int kSlotPSSetSamplers = 10;
    constexpr int kSlotVSSetShader = 11;
    constexpr int kSlotPSSetConstantBuffers = 16;
    constexpr int kSlotIASetInputLayout = 17;
    constexpr int kSlotIASetVertexBuffers = 18;
    constexpr int kSlotIASetIndexBuffer = 19;
    constexpr int kSlotGSSetShader = 23;
    constexpr int kSlotIASetPrimitiveTopology = 24;
    constexpr int kSlotVSSetShaderResources = 25;
    constexpr int kSlotVSSetSamplers = 26;
    constexpr int kSlotOMSetRenderTargets = 33;
    constexpr int kSlotOMSetRenderTargetsAndUAVs = 34;
    constexpr int kSlotOMSetBlendState = 35;
    constexpr int kSlotOMSetDepthStencilState = 36;
    constexpr int kSlotRSSetState = 43;
    constexpr int kSlotRSSetViewports = 44;
    constexpr int kSlotRSSetScissorRects = 45;
    constexpr int kSlotExecuteCommandList = 58;
    constexpr int kSlotHSSetShader = 60;
    constexpr int kSlotDSSetShader = 64;
    constexpr int kSlotCSSetUnorderedAccessViews = 68;
    constexpr int kSlotClearState = 110;

    constexpr UINT kMaxConstantBuffers = D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;  // 14
    constexpr UINT kMaxSamplers = D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT;                     // 16
    constexpr UINT kMaxShaderResources = 32;                                                 // UE3 uses 0..15; 32 fits in a uint32_t mask
    constexpr UINT kMaxVertexBuffers = 16;                                                   // UE3 uses 0..15
    constexpr UINT kMaxViewports = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE; // 16
    constexpr UINT kMaxRenderTargets = D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT;               // 8

    using VSSetConstantBuffersFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*);
    using PSSetShaderResourcesFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*);
    using PSSetShaderFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11PixelShader*, ID3D11ClassInstance* const*, UINT);
    using PSSetSamplersFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11SamplerState* const*);
    using VSSetShaderFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11VertexShader*, ID3D11ClassInstance* const*, UINT);
    using PSSetConstantBuffersFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*);
    using IASetInputLayoutFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11InputLayout*);
    using IASetVertexBuffersFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*);
    using IASetIndexBufferFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, DXGI_FORMAT, UINT);
    using GSSetShaderFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11GeometryShader*, ID3D11ClassInstance* const*, UINT);
    using IASetPrimitiveTopologyFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, D3D11_PRIMITIVE_TOPOLOGY);
    using VSSetShaderResourcesFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*);
    using VSSetSamplersFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11SamplerState* const*);
    using OMSetRenderTargetsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
    using OMSetRenderTargetsAndUAVsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*, UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*);
    using OMSetBlendStateFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11BlendState*, const FLOAT[4], UINT);
    using OMSetDepthStencilStateFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11DepthStencilState*, UINT);
    using RSSetStateFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11RasterizerState*);
    using RSSetViewportsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);
    using RSSetScissorRectsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_RECT*);
    using ExecuteCommandListFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
    using HSSetShaderFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11HullShader*, ID3D11ClassInstance* const*, UINT);
    using DSSetShaderFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11DomainShader*, ID3D11ClassInstance* const*, UINT);
    using CSSetUnorderedAccessViewsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*);
    using ClearStateFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*);

    VSSetConstantBuffersFn g_origVSSetConstantBuffers = nullptr;
    PSSetShaderResourcesFn g_origPSSetShaderResources = nullptr;
    PSSetShaderFn g_origPSSetShader = nullptr;
    PSSetSamplersFn g_origPSSetSamplers = nullptr;
    VSSetShaderFn g_origVSSetShader = nullptr;
    PSSetConstantBuffersFn g_origPSSetConstantBuffers = nullptr;
    IASetInputLayoutFn g_origIASetInputLayout = nullptr;
    IASetVertexBuffersFn g_origIASetVertexBuffers = nullptr;
    IASetIndexBufferFn g_origIASetIndexBuffer = nullptr;
    GSSetShaderFn g_origGSSetShader = nullptr;
    IASetPrimitiveTopologyFn g_origIASetPrimitiveTopology = nullptr;
    VSSetShaderResourcesFn g_origVSSetShaderResources = nullptr;
    VSSetSamplersFn g_origVSSetSamplers = nullptr;
    OMSetRenderTargetsFn g_origOMSetRenderTargets = nullptr;
    OMSetRenderTargetsAndUAVsFn g_origOMSetRenderTargetsAndUAVs = nullptr;
    OMSetBlendStateFn g_origOMSetBlendState = nullptr;
    OMSetDepthStencilStateFn g_origOMSetDepthStencilState = nullptr;
    RSSetStateFn g_origRSSetState = nullptr;
    RSSetViewportsFn g_origRSSetViewports = nullptr;
    RSSetScissorRectsFn g_origRSSetScissorRects = nullptr;
    ExecuteCommandListFn g_origExecuteCommandList = nullptr;
    HSSetShaderFn g_origHSSetShader = nullptr;
    DSSetShaderFn g_origDSSetShader = nullptr;
    CSSetUnorderedAccessViewsFn g_origCSSetUnorderedAccessViews = nullptr;
    ClearStateFn g_origClearState = nullptr;

    // Accessed exclusively on the render thread when ctx == g_context.
    // D3D11's immediate context holds a live COM reference on every bound
    // object until it is unbound, so pointer equality is ABA-safe while bound.
    struct Cache {
        bool topologyValid = false;
        D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;

        bool inputLayoutValid = false;
        ID3D11InputLayout* inputLayout = nullptr;

        bool indexBufferValid = false;
        ID3D11Buffer* indexBuffer = nullptr;
        DXGI_FORMAT indexFormat = DXGI_FORMAT_UNKNOWN;
        UINT indexOffset = 0;

        std::uint16_t vbValid = 0;
        ID3D11Buffer* vbBuffers[kMaxVertexBuffers]{};
        UINT vbStrides[kMaxVertexBuffers]{};
        UINT vbOffsets[kMaxVertexBuffers]{};

        bool vsValid = false;
        ID3D11VertexShader* vs = nullptr;
        bool psValid = false;
        ID3D11PixelShader* ps = nullptr;
        bool gsValid = false;
        ID3D11GeometryShader* gs = nullptr;
        bool hsValid = false;
        ID3D11HullShader* hs = nullptr;
        bool dsValid = false;
        ID3D11DomainShader* ds = nullptr;

        bool rasterizerValid = false;
        ID3D11RasterizerState* rasterizer = nullptr;

        bool depthStencilValid = false;
        ID3D11DepthStencilState* depthStencil = nullptr;
        UINT stencilRef = 0;

        bool blendValid = false;
        ID3D11BlendState* blend = nullptr;
        FLOAT blendFactor[4]{1.0f, 1.0f, 1.0f, 1.0f};
        UINT sampleMask = 0xFFFFFFFFu;

        std::uint16_t vsCbValid = 0;
        ID3D11Buffer* vsCb[kMaxConstantBuffers]{};
        std::uint16_t psCbValid = 0;
        ID3D11Buffer* psCb[kMaxConstantBuffers]{};

        std::uint16_t vsSamplerValid = 0;
        ID3D11SamplerState* vsSamplers[kMaxSamplers]{};
        std::uint16_t psSamplerValid = 0;
        ID3D11SamplerState* psSamplers[kMaxSamplers]{};

        std::uint32_t vsSrvValid = 0;
        ID3D11ShaderResourceView* vsSrvs[kMaxShaderResources]{};
        std::uint32_t psSrvValid = 0;
        ID3D11ShaderResourceView* psSrvs[kMaxShaderResources]{};

        bool viewportsValid = false;
        UINT viewportCount = 0;
        D3D11_VIEWPORT viewports[kMaxViewports]{};

        bool scissorsValid = false;
        UINT scissorCount = 0;
        D3D11_RECT scissors[kMaxViewports]{};

        bool rtvValid = false;
        UINT rtvCount = 0;
        ID3D11RenderTargetView* rtvs[kMaxRenderTargets]{};
        ID3D11DepthStencilView* dsv = nullptr;

        void InvalidateAll() {
            topologyValid = false;
            inputLayoutValid = false;
            indexBufferValid = false;
            vbValid = 0;
            vsValid = false;
            psValid = false;
            gsValid = false;
            hsValid = false;
            dsValid = false;
            rasterizerValid = false;
            depthStencilValid = false;
            blendValid = false;
            vsCbValid = 0;
            psCbValid = 0;
            vsSamplerValid = 0;
            psSamplerValid = 0;
            vsSrvValid = 0;
            psSrvValid = 0;
            viewportsValid = false;
            scissorsValid = false;
            rtvValid = false;
        }

        void InvalidateSrvs() {
            vsSrvValid = 0;
            psSrvValid = 0;
        }
    };

    Cache g_cache;
    void* g_deviceKey = nullptr;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> g_contextRef;
    std::atomic<ID3D11DeviceContext*> g_context{nullptr};
    std::atomic<bool> g_active{false};
    std::atomic<Status> g_status{Status::Off};
    bool g_lookupDone = false;
    bool g_hooked = false;

    bool ShouldCache(ID3D11DeviceContext* ctx) {
        return g_active.load(std::memory_order_relaxed) && ctx == g_context.load(std::memory_order_relaxed);
    }

    // Returns true when all requested slots are already bound to identical
    // objects; otherwise updates the cache and returns false.
    template<typename T, typename MaskT, UINT Capacity>
    bool MatchesSlotArray(MaskT& validMask, T* (&cached)[Capacity], const UINT startSlot, const UINT count, T* const* objects) {
        if (count == 0) return true;
        if (!objects) {
            for (UINT i = 0; i < count && startSlot + i < Capacity; ++i)
                validMask &= ~static_cast<MaskT>(MaskT{1} << (startSlot + i));
            return false;
        }
        if (startSlot + count <= Capacity) {
            bool same = true;
            for (UINT i = 0; i < count; ++i) {
                const UINT slot = startSlot + i;
                const MaskT bit = static_cast<MaskT>(MaskT{1} << slot);
                if ((validMask & bit) == 0 || cached[slot] != objects[i]) {
                    same = false;
                    break;
                }
            }
            if (same) return true;
            for (UINT i = 0; i < count; ++i) {
                const UINT slot = startSlot + i;
                cached[slot] = objects[i];
                validMask |= static_cast<MaskT>(MaskT{1} << slot);
            }
            return false;
        }
        for (UINT i = 0; i < count && startSlot + i < Capacity; ++i) {
            const UINT slot = startSlot + i;
            cached[slot] = objects[i];
            validMask |= static_cast<MaskT>(MaskT{1} << slot);
        }
        return false;
    }

    void STDMETHODCALLTYPE HookedIASetPrimitiveTopology(ID3D11DeviceContext* ctx, const D3D11_PRIMITIVE_TOPOLOGY topology) {
        if (ShouldCache(ctx)) {
            if (g_cache.topologyValid && g_cache.topology == topology) return;
            g_cache.topology = topology;
            g_cache.topologyValid = true;
        }
        g_origIASetPrimitiveTopology(ctx, topology);
    }

    void STDMETHODCALLTYPE HookedIASetInputLayout(ID3D11DeviceContext* ctx, ID3D11InputLayout* layout) {
        if (ShouldCache(ctx)) {
            if (g_cache.inputLayoutValid && g_cache.inputLayout == layout) return;
            g_cache.inputLayout = layout;
            g_cache.inputLayoutValid = true;
        }
        g_origIASetInputLayout(ctx, layout);
    }

    void STDMETHODCALLTYPE HookedIASetIndexBuffer(ID3D11DeviceContext* ctx, ID3D11Buffer* buffer, const DXGI_FORMAT format, const UINT offset) {
        if (ShouldCache(ctx)) {
            if (g_cache.indexBufferValid && g_cache.indexBuffer == buffer && g_cache.indexFormat == format && g_cache.indexOffset == offset) return;
            g_cache.indexBuffer = buffer;
            g_cache.indexFormat = format;
            g_cache.indexOffset = offset;
            g_cache.indexBufferValid = true;
        }
        g_origIASetIndexBuffer(ctx, buffer, format, offset);
    }

    void STDMETHODCALLTYPE HookedIASetVertexBuffers(ID3D11DeviceContext* ctx, const UINT startSlot, const UINT count, ID3D11Buffer* const* buffers, const UINT* strides, const UINT* offsets) {
        if (ShouldCache(ctx)) {
            if (count == 0) return;
            if (!buffers || !strides || !offsets) {
                for (UINT i = 0; i < count && startSlot + i < kMaxVertexBuffers; ++i)
                    g_cache.vbValid &= ~static_cast<std::uint16_t>(1u << (startSlot + i));
            } else if (startSlot + count <= kMaxVertexBuffers) {
                bool same = true;
                for (UINT i = 0; i < count; ++i) {
                    const UINT slot = startSlot + i;
                    const std::uint16_t bit = static_cast<std::uint16_t>(1u << slot);
                    if ((g_cache.vbValid & bit) == 0 || g_cache.vbBuffers[slot] != buffers[i] || g_cache.vbStrides[slot] != strides[i] || g_cache.vbOffsets[slot] != offsets[i]) {
                        same = false;
                        break;
                    }
                }
                if (same) return;
                for (UINT i = 0; i < count; ++i) {
                    const UINT slot = startSlot + i;
                    g_cache.vbBuffers[slot] = buffers[i];
                    g_cache.vbStrides[slot] = strides[i];
                    g_cache.vbOffsets[slot] = offsets[i];
                    g_cache.vbValid |= static_cast<std::uint16_t>(1u << slot);
                }
            } else {
                for (UINT i = 0; i < count && startSlot + i < kMaxVertexBuffers; ++i) {
                    const UINT slot = startSlot + i;
                    g_cache.vbBuffers[slot] = buffers[i];
                    g_cache.vbStrides[slot] = strides[i];
                    g_cache.vbOffsets[slot] = offsets[i];
                    g_cache.vbValid |= static_cast<std::uint16_t>(1u << slot);
                }
            }
        }
        g_origIASetVertexBuffers(ctx, startSlot, count, buffers, strides, offsets);
    }

    void STDMETHODCALLTYPE HookedVSSetShader(ID3D11DeviceContext* ctx, ID3D11VertexShader* shader, ID3D11ClassInstance* const* instances, const UINT instanceCount) {
        if (ShouldCache(ctx)) {
            if (instanceCount == 0) {
                if (g_cache.vsValid && g_cache.vs == shader) return;
                g_cache.vs = shader;
                g_cache.vsValid = true;
            } else {
                g_cache.vsValid = false;
            }
        }
        g_origVSSetShader(ctx, shader, instances, instanceCount);
    }

    void STDMETHODCALLTYPE HookedPSSetShader(ID3D11DeviceContext* ctx, ID3D11PixelShader* shader, ID3D11ClassInstance* const* instances, const UINT instanceCount) {
        if (ShouldCache(ctx)) {
            if (instanceCount == 0) {
                if (g_cache.psValid && g_cache.ps == shader) return;
                g_cache.ps = shader;
                g_cache.psValid = true;
            } else {
                g_cache.psValid = false;
            }
        }
        g_origPSSetShader(ctx, shader, instances, instanceCount);
    }

    void STDMETHODCALLTYPE HookedGSSetShader(ID3D11DeviceContext* ctx, ID3D11GeometryShader* shader, ID3D11ClassInstance* const* instances, const UINT instanceCount) {
        if (ShouldCache(ctx)) {
            if (instanceCount == 0) {
                if (g_cache.gsValid && g_cache.gs == shader) return;
                g_cache.gs = shader;
                g_cache.gsValid = true;
            } else {
                g_cache.gsValid = false;
            }
        }
        g_origGSSetShader(ctx, shader, instances, instanceCount);
    }

    void STDMETHODCALLTYPE HookedHSSetShader(ID3D11DeviceContext* ctx, ID3D11HullShader* shader, ID3D11ClassInstance* const* instances, const UINT instanceCount) {
        if (ShouldCache(ctx)) {
            if (instanceCount == 0) {
                if (g_cache.hsValid && g_cache.hs == shader) return;
                g_cache.hs = shader;
                g_cache.hsValid = true;
            } else {
                g_cache.hsValid = false;
            }
        }
        g_origHSSetShader(ctx, shader, instances, instanceCount);
    }

    void STDMETHODCALLTYPE HookedDSSetShader(ID3D11DeviceContext* ctx, ID3D11DomainShader* shader, ID3D11ClassInstance* const* instances, const UINT instanceCount) {
        if (ShouldCache(ctx)) {
            if (instanceCount == 0) {
                if (g_cache.dsValid && g_cache.ds == shader) return;
                g_cache.ds = shader;
                g_cache.dsValid = true;
            } else {
                g_cache.dsValid = false;
            }
        }
        g_origDSSetShader(ctx, shader, instances, instanceCount);
    }

    void STDMETHODCALLTYPE HookedRSSetState(ID3D11DeviceContext* ctx, ID3D11RasterizerState* state) {
        if (ShouldCache(ctx)) {
            if (g_cache.rasterizerValid && g_cache.rasterizer == state) return;
            g_cache.rasterizer = state;
            g_cache.rasterizerValid = true;
        }
        g_origRSSetState(ctx, state);
    }

    void STDMETHODCALLTYPE HookedOMSetDepthStencilState(ID3D11DeviceContext* ctx, ID3D11DepthStencilState* state, const UINT stencilRef) {
        if (ShouldCache(ctx)) {
            if (g_cache.depthStencilValid && g_cache.depthStencil == state && g_cache.stencilRef == stencilRef) return;
            g_cache.depthStencil = state;
            g_cache.stencilRef = stencilRef;
            g_cache.depthStencilValid = true;
        }
        g_origOMSetDepthStencilState(ctx, state, stencilRef);
    }

    void STDMETHODCALLTYPE HookedOMSetBlendState(ID3D11DeviceContext* ctx, ID3D11BlendState* state, const FLOAT blendFactor[4], const UINT sampleMask) {
        if (ShouldCache(ctx)) {
            static constexpr FLOAT kDefaultFactor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
            const FLOAT* factor = blendFactor ? blendFactor : kDefaultFactor;
            if (g_cache.blendValid && g_cache.blend == state && g_cache.sampleMask == sampleMask && std::memcmp(g_cache.blendFactor, factor, sizeof(kDefaultFactor)) == 0) return;
            g_cache.blend = state;
            std::memcpy(g_cache.blendFactor, factor, sizeof(kDefaultFactor));
            g_cache.sampleMask = sampleMask;
            g_cache.blendValid = true;
        }
        g_origOMSetBlendState(ctx, state, blendFactor, sampleMask);
    }

    void STDMETHODCALLTYPE HookedVSSetConstantBuffers(ID3D11DeviceContext* ctx, const UINT startSlot, const UINT count, ID3D11Buffer* const* buffers) {
        if (ShouldCache(ctx) && MatchesSlotArray(g_cache.vsCbValid, g_cache.vsCb, startSlot, count, buffers)) return;
        g_origVSSetConstantBuffers(ctx, startSlot, count, buffers);
    }

    void STDMETHODCALLTYPE HookedPSSetConstantBuffers(ID3D11DeviceContext* ctx, const UINT startSlot, const UINT count, ID3D11Buffer* const* buffers) {
        if (ShouldCache(ctx) && MatchesSlotArray(g_cache.psCbValid, g_cache.psCb, startSlot, count, buffers)) return;
        g_origPSSetConstantBuffers(ctx, startSlot, count, buffers);
    }

    void STDMETHODCALLTYPE HookedVSSetSamplers(ID3D11DeviceContext* ctx, const UINT startSlot, const UINT count, ID3D11SamplerState* const* samplers) {
        if (ShouldCache(ctx) && MatchesSlotArray(g_cache.vsSamplerValid, g_cache.vsSamplers, startSlot, count, samplers)) return;
        g_origVSSetSamplers(ctx, startSlot, count, samplers);
    }

    void STDMETHODCALLTYPE HookedPSSetSamplers(ID3D11DeviceContext* ctx, const UINT startSlot, const UINT count, ID3D11SamplerState* const* samplers) {
        if (ShouldCache(ctx) && MatchesSlotArray(g_cache.psSamplerValid, g_cache.psSamplers, startSlot, count, samplers)) return;
        g_origPSSetSamplers(ctx, startSlot, count, samplers);
    }

    void STDMETHODCALLTYPE HookedVSSetShaderResources(ID3D11DeviceContext* ctx, const UINT startSlot, const UINT count, ID3D11ShaderResourceView* const* views) {
        if (ShouldCache(ctx) && MatchesSlotArray(g_cache.vsSrvValid, g_cache.vsSrvs, startSlot, count, views)) return;
        g_origVSSetShaderResources(ctx, startSlot, count, views);
    }

    void STDMETHODCALLTYPE HookedPSSetShaderResources(ID3D11DeviceContext* ctx, const UINT startSlot, const UINT count, ID3D11ShaderResourceView* const* views) {
        if (ShouldCache(ctx) && MatchesSlotArray(g_cache.psSrvValid, g_cache.psSrvs, startSlot, count, views)) return;
        g_origPSSetShaderResources(ctx, startSlot, count, views);
    }

    void STDMETHODCALLTYPE HookedRSSetViewports(ID3D11DeviceContext* ctx, const UINT count, const D3D11_VIEWPORT* viewports) {
        if (ShouldCache(ctx)) {
            if (count == 0) {
                if (g_cache.viewportsValid && g_cache.viewportCount == 0) return;
                g_cache.viewportCount = 0;
                g_cache.viewportsValid = true;
            } else if (viewports && count <= kMaxViewports) {
                const std::size_t bytes = sizeof(D3D11_VIEWPORT) * count;
                if (g_cache.viewportsValid && g_cache.viewportCount == count && std::memcmp(g_cache.viewports, viewports, bytes) == 0) return;
                std::memcpy(g_cache.viewports, viewports, bytes);
                g_cache.viewportCount = count;
                g_cache.viewportsValid = true;
            } else {
                g_cache.viewportsValid = false;
            }
        }
        g_origRSSetViewports(ctx, count, viewports);
    }

    void STDMETHODCALLTYPE HookedRSSetScissorRects(ID3D11DeviceContext* ctx, const UINT count, const D3D11_RECT* rects) {
        if (ShouldCache(ctx)) {
            if (count == 0) {
                if (g_cache.scissorsValid && g_cache.scissorCount == 0) return;
                g_cache.scissorCount = 0;
                g_cache.scissorsValid = true;
            } else if (rects && count <= kMaxViewports) {
                const std::size_t bytes = sizeof(D3D11_RECT) * count;
                if (g_cache.scissorsValid && g_cache.scissorCount == count && std::memcmp(g_cache.scissors, rects, bytes) == 0) return;
                std::memcpy(g_cache.scissors, rects, bytes);
                g_cache.scissorCount = count;
                g_cache.scissorsValid = true;
            } else {
                g_cache.scissorsValid = false;
            }
        }
        g_origRSSetScissorRects(ctx, count, rects);
    }

    // Binding an RTV, DSV, or UAV causes D3D11 to automatically unbind any
    // conflicting SRV slot, so clear cached SRV validity whenever the targets
    // actually change.
    void STDMETHODCALLTYPE HookedOMSetRenderTargets(ID3D11DeviceContext* ctx, const UINT count, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
        if (ShouldCache(ctx)) {
            if (count <= kMaxRenderTargets && (count == 0 || rtvs)) {
                const std::size_t bytes = sizeof(ID3D11RenderTargetView*) * count;
                if (g_cache.rtvValid && g_cache.rtvCount == count && g_cache.dsv == dsv && (count == 0 || std::memcmp(g_cache.rtvs, rtvs, bytes) == 0)) return;
                if (count > 0) std::memcpy(g_cache.rtvs, rtvs, bytes);
                g_cache.rtvCount = count;
                g_cache.dsv = dsv;
                g_cache.rtvValid = true;
            } else {
                g_cache.rtvValid = false;
            }
            g_cache.InvalidateSrvs();
        }
        g_origOMSetRenderTargets(ctx, count, rtvs, dsv);
    }

    void STDMETHODCALLTYPE HookedOMSetRenderTargetsAndUAVs(ID3D11DeviceContext* ctx, const UINT numRtvs, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv, const UINT uavStart, const UINT numUavs, ID3D11UnorderedAccessView* const* uavs, const UINT* initialCounts) {
        if (ShouldCache(ctx)) {
            g_cache.rtvValid = false;
            g_cache.InvalidateSrvs();
        }
        g_origOMSetRenderTargetsAndUAVs(ctx, numRtvs, rtvs, dsv, uavStart, numUavs, uavs, initialCounts);
    }

    void STDMETHODCALLTYPE HookedCSSetUnorderedAccessViews(ID3D11DeviceContext* ctx, const UINT startSlot, const UINT numUavs, ID3D11UnorderedAccessView* const* uavs, const UINT* initialCounts) {
        if (ShouldCache(ctx)) g_cache.InvalidateSrvs();
        g_origCSSetUnorderedAccessViews(ctx, startSlot, numUavs, uavs, initialCounts);
    }

    void STDMETHODCALLTYPE HookedExecuteCommandList(ID3D11DeviceContext* ctx, ID3D11CommandList* list, const BOOL restoreContextState) {
        if (ShouldCache(ctx) && !restoreContextState) g_cache.InvalidateAll();
        g_origExecuteCommandList(ctx, list, restoreContextState);
    }

    void STDMETHODCALLTYPE HookedClearState(ID3D11DeviceContext* ctx) {
        if (ShouldCache(ctx)) g_cache.InvalidateAll();
        g_origClearState(ctx);
    }

    // ==================== RHI state-object fast path ====================
    // Before calling ID3D11DeviceContext, FD3D11DynamicRHI copies 40-272 byte
    // descriptor structs onto the stack, hashes them, and probes TMap::Find
    // (plus a TLS lookup) on every state bind. These thread-local 2-way flat
    // caches resolve repeated lookups in-place without copying descriptors;
    // returned ID3D11*State* objects live for the lifetime of the D3D11 device.
    constexpr char kFindSamplerPattern[] = "40 55 56 57 41 56 41 57 48 8D 6C 24 C9 48 81 EC 90 00 00 00 48 C7 45 EF FE FF FF FF 48 89 9C 24 D0 00 00 00 48 8B 05 ? ? ? ? 48 33 C4 48 89 45 2F 4C 8B F1 48 85 D2";
    constexpr char kFindBlendPattern[] = "48 8B C4 55 57 41 55 41 56 41 57 48 8D A8 58 FE FF FF 48 81 EC 80 02 00 00 48 C7 44 24 48 FE FF FF FF 48 89 58 18 48 89 70 20 48 8B 05 ? ? ? ? 48 33 C4 48 89 85 70";
    constexpr char kFindDepthStencilPattern[] = "40 55 56 57 41 56 41 57 48 8D 6C 24 F0 48 81 EC 10 01 00 00 48 C7 44 24 48 FE FF FF FF 48 89 9C 24 58 01 00 00 48 8B 05 ? ? ? ? 48 33 C4 48 89 45 00 49 8B D8 48 8B";
    constexpr char kFindRasterizerPattern[] = "40 55 56 57 41 54 41 55 41 56 41 57 48 8D 6C 24 D9 48 81 EC C0 00 00 00 48 C7 45 AF FE FF FF FF 48 89 9C 24 18 01 00 00 48 8B 05 ? ? ? ? 48 33 C4 48 89 45 17 45 8B";
    constexpr std::size_t kDepthBiasInstOffset = 0xA8; // movss xmm1, dword ptr [rip + disp32]

    constexpr std::size_t kSamplerDescBytes = 0x34;
    constexpr std::size_t kBlendDescBytes = 0x108;
    constexpr std::size_t kDepthStencilPartBytes = 0x34;
    constexpr std::size_t kRasterizerDescBytes = 0x28;

    using FindSamplerFn = ID3D11SamplerState* (*)(void* rhi, const void* samplerDesc);
    using FindBlendFn = ID3D11BlendState* (*)(void* rhi, const void* blendDesc, const std::uint64_t* colorWriteMasks);
    using FindDepthStencilFn = ID3D11DepthStencilState* (*)(void* rhi, const void* depthDesc, const void* stencilDesc);
    using FindRasterizerFn = ID3D11RasterizerState* (*)(void* rhi, const void* rasterDesc, std::uint32_t scissorEnable, std::uint32_t multisampleEnable);

    FindSamplerFn g_origFindSampler = nullptr;
    FindBlendFn g_origFindBlend = nullptr;
    FindDepthStencilFn g_origFindDepthStencil = nullptr;
    FindRasterizerFn g_origFindRasterizer = nullptr;
    const volatile std::uint32_t* g_depthBiasBits = nullptr;
    std::atomic<std::uint32_t> g_rhiGeneration{1};

    template<typename T>
    T* RipTarget(BYTE* instruction, const std::size_t length) {
        return reinterpret_cast<T*>(instruction + length + *reinterpret_cast<const std::int32_t*>(instruction + length - 4));
    }

    std::uint64_t HashMix(std::uint64_t hash, const std::uint64_t value) {
        hash ^= value;
        hash *= 0xBF58476D1CE4E5B9ull;
        return hash ^ (hash >> 31);
    }

    std::uint64_t HashBytes(const void* data, const std::size_t size, std::uint64_t seed) {
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        std::size_t offset = 0;
        for (; offset + 8 <= size; offset += 8) {
            std::uint64_t word = 0;
            std::memcpy(&word, bytes + offset, sizeof(word));
            seed = HashMix(seed, word);
        }
        if (offset < size) {
            std::uint64_t tail = 0;
            std::memcpy(&tail, bytes + offset, size - offset);
            seed = HashMix(seed, tail);
        }
        return seed;
    }

    template<typename Entry, std::size_t Sets>
    struct RhiFlatCache {
        static_assert((Sets & (Sets - 1)) == 0);
        struct Set {
            Entry ways[2]{};
            std::uint8_t nextReplace = 0;
        };

        std::uint32_t generation = 0;
        Set sets[Sets]{};

        void SyncGeneration() {
            const std::uint32_t current = g_rhiGeneration.load(std::memory_order_relaxed);
            if (generation == current) return;
            generation = current;
            for (auto& set : sets) {
                set.ways[0].value = nullptr;
                set.ways[1].value = nullptr;
                set.nextReplace = 0;
            }
        }

        Set& Bucket(const std::uint64_t hash) {
            return sets[hash & (Sets - 1)];
        }
    };

    struct SamplerEntry {
        std::uint64_t hash = 0;
        void* rhi = nullptr;
        std::uint8_t desc[kSamplerDescBytes]{};
        ID3D11SamplerState* value = nullptr;
    };

    struct BlendEntry {
        std::uint64_t hash = 0;
        void* rhi = nullptr;
        std::uint64_t colorWriteMasks = 0;
        std::uint8_t desc[kBlendDescBytes]{};
        ID3D11BlendState* value = nullptr;
    };

    struct DepthStencilEntry {
        std::uint64_t hash = 0;
        void* rhi = nullptr;
        std::uint8_t depthDesc[kDepthStencilPartBytes]{};
        std::uint8_t stencilDesc[kDepthStencilPartBytes]{};
        ID3D11DepthStencilState* value = nullptr;
    };

    struct RasterizerEntry {
        std::uint64_t hash = 0;
        void* rhi = nullptr;
        std::uint32_t scissorEnable = 0;
        std::uint32_t multisampleEnable = 0;
        std::uint32_t depthBiasBits = 0;
        std::uint8_t desc[kRasterizerDescBytes]{};
        ID3D11RasterizerState* value = nullptr;
    };

    thread_local RhiFlatCache<SamplerEntry, 64> t_samplerCache;
    thread_local RhiFlatCache<BlendEntry, 32> t_blendCache;
    thread_local RhiFlatCache<DepthStencilEntry, 32> t_depthStencilCache;
    thread_local RhiFlatCache<RasterizerEntry, 32> t_rasterizerCache;

    ID3D11SamplerState* HookedFindSampler(void* rhi, const void* samplerDesc) {
        if (!g_active.load(std::memory_order_relaxed) || !rhi || reinterpret_cast<std::uintptr_t>(samplerDesc) <= 0x14) {
            return g_origFindSampler(rhi, samplerDesc);
        }
        t_samplerCache.SyncGeneration();
        const std::uint64_t hash = HashBytes(samplerDesc, kSamplerDescBytes, HashMix(0x9E3779B97F4A7C15ull, reinterpret_cast<std::uintptr_t>(rhi)));
        auto& set = t_samplerCache.Bucket(hash);
        for (const auto& way : set.ways) {
            if (way.value && way.hash == hash && way.rhi == rhi && std::memcmp(way.desc, samplerDesc, kSamplerDescBytes) == 0) return way.value;
        }
        ID3D11SamplerState* const created = g_origFindSampler(rhi, samplerDesc);
        if (created) {
            const std::uint8_t slot = !set.ways[0].value ? 0 : !set.ways[1].value ? 1 : set.nextReplace;
            auto& entry = set.ways[slot];
            entry.hash = hash;
            entry.rhi = rhi;
            std::memcpy(entry.desc, samplerDesc, kSamplerDescBytes);
            entry.value = created;
            set.nextReplace = static_cast<std::uint8_t>(slot ^ 1u);
        }
        return created;
    }

    ID3D11BlendState* HookedFindBlend(void* rhi, const void* blendDesc, const std::uint64_t* colorWriteMasks) {
        if (!g_active.load(std::memory_order_relaxed) || !rhi || !blendDesc || !colorWriteMasks) {
            return g_origFindBlend(rhi, blendDesc, colorWriteMasks);
        }
        t_blendCache.SyncGeneration();
        const std::uint64_t masks = *colorWriteMasks;
        const std::uint64_t hash = HashBytes(blendDesc, kBlendDescBytes, HashMix(HashMix(0x9E3779B97F4A7C15ull, reinterpret_cast<std::uintptr_t>(rhi)), masks));
        auto& set = t_blendCache.Bucket(hash);
        for (const auto& way : set.ways) {
            if (way.value && way.hash == hash && way.rhi == rhi && way.colorWriteMasks == masks && std::memcmp(way.desc, blendDesc, kBlendDescBytes) == 0) return way.value;
        }
        ID3D11BlendState* const created = g_origFindBlend(rhi, blendDesc, colorWriteMasks);
        if (created) {
            const std::uint8_t slot = !set.ways[0].value ? 0 : !set.ways[1].value ? 1 : set.nextReplace;
            auto& entry = set.ways[slot];
            entry.hash = hash;
            entry.rhi = rhi;
            entry.colorWriteMasks = masks;
            std::memcpy(entry.desc, blendDesc, kBlendDescBytes);
            entry.value = created;
            set.nextReplace = static_cast<std::uint8_t>(slot ^ 1u);
        }
        return created;
    }

    ID3D11DepthStencilState* HookedFindDepthStencil(void* rhi, const void* depthDesc, const void* stencilDesc) {
        if (!g_active.load(std::memory_order_relaxed) || !rhi || !depthDesc || !stencilDesc) {
            return g_origFindDepthStencil(rhi, depthDesc, stencilDesc);
        }
        t_depthStencilCache.SyncGeneration();
        std::uint64_t hash = HashMix(0x9E3779B97F4A7C15ull, reinterpret_cast<std::uintptr_t>(rhi));
        hash = HashBytes(depthDesc, kDepthStencilPartBytes, hash);
        hash = HashBytes(stencilDesc, kDepthStencilPartBytes, hash);
        auto& set = t_depthStencilCache.Bucket(hash);
        for (const auto& way : set.ways) {
            if (way.value && way.hash == hash && way.rhi == rhi && std::memcmp(way.depthDesc, depthDesc, kDepthStencilPartBytes) == 0 && std::memcmp(way.stencilDesc, stencilDesc, kDepthStencilPartBytes) == 0) return way.value;
        }
        ID3D11DepthStencilState* const created = g_origFindDepthStencil(rhi, depthDesc, stencilDesc);
        if (created) {
            const std::uint8_t slot = !set.ways[0].value ? 0 : !set.ways[1].value ? 1 : set.nextReplace;
            auto& entry = set.ways[slot];
            entry.hash = hash;
            entry.rhi = rhi;
            std::memcpy(entry.depthDesc, depthDesc, kDepthStencilPartBytes);
            std::memcpy(entry.stencilDesc, stencilDesc, kDepthStencilPartBytes);
            entry.value = created;
            set.nextReplace = static_cast<std::uint8_t>(slot ^ 1u);
        }
        return created;
    }

    ID3D11RasterizerState* HookedFindRasterizer(void* rhi, const void* rasterDesc, const std::uint32_t scissorEnable, const std::uint32_t multisampleEnable) {
        if (!g_active.load(std::memory_order_relaxed) || !rhi || !rasterDesc || !g_depthBiasBits) {
            return g_origFindRasterizer(rhi, rasterDesc, scissorEnable, multisampleEnable);
        }
        t_rasterizerCache.SyncGeneration();
        const std::uint32_t depthBiasBits = *g_depthBiasBits;
        const std::uint64_t flags = (static_cast<std::uint64_t>(scissorEnable) << 32) | multisampleEnable;
        std::uint64_t hash = HashMix(0x9E3779B97F4A7C15ull, reinterpret_cast<std::uintptr_t>(rhi));
        hash = HashMix(hash, flags);
        hash = HashMix(hash, depthBiasBits);
        hash = HashBytes(rasterDesc, kRasterizerDescBytes, hash);
        auto& set = t_rasterizerCache.Bucket(hash);
        for (const auto& way : set.ways) {
            if (way.value && way.hash == hash && way.rhi == rhi && way.scissorEnable == scissorEnable && way.multisampleEnable == multisampleEnable && way.depthBiasBits == depthBiasBits && std::memcmp(way.desc, rasterDesc, kRasterizerDescBytes) == 0) return way.value;
        }
        ID3D11RasterizerState* const created = g_origFindRasterizer(rhi, rasterDesc, scissorEnable, multisampleEnable);
        if (created) {
            const std::uint8_t slot = !set.ways[0].value ? 0 : !set.ways[1].value ? 1 : set.nextReplace;
            auto& entry = set.ways[slot];
            entry.hash = hash;
            entry.rhi = rhi;
            entry.scissorEnable = scissorEnable;
            entry.multisampleEnable = multisampleEnable;
            entry.depthBiasBits = depthBiasBits;
            std::memcpy(entry.desc, rasterDesc, kRasterizerDescBytes);
            entry.value = created;
            set.nextReplace = static_cast<std::uint8_t>(slot ^ 1u);
        }
        return created;
    }

    // ==================== Fast constant-buffer commit ====================
    // CommitNonComputeShaderConstants (0x140c92160) runs on every draw call
    // and executes 24-40 DO_CHECK TArray bounds checks + non-inlined calls to
    // CommitConstantsToDevice just to test each buffer's bNeedsUpdate flag.
    // This checks bNeedsUpdate inline and only calls CommitConstantsToDevice
    // for dirty slots, preserving exact engine semantics.
    constexpr char kCommitConstantsPattern[] = "48 89 5C 24 08 48 89 74 24 18 57 41 56 41 57 48 83 EC 20 8B 0D ? ? ? ? 65 48 8B 04 25 58 00 00 00 BA 58 20 00 00 48 8B 3C C8 33 DB 48 03 FA 45 33 FF";
    constexpr std::size_t kTlsIndexInstOffset = 0x13;
    constexpr std::size_t kCommitDeviceCallOffset = 0x7F;
    constexpr std::size_t kTlsStateOffset = 0x2058;
    constexpr std::size_t kCbStride = 0x3C;
    constexpr UINT kCbSlotCount = 8;

    using CommitNonComputeConstantsFn = void (*)(void* rhi);
    using CommitConstantsToDeviceFn = std::int32_t (*)(void* cb, std::int32_t bDiscardShared);

    CommitNonComputeConstantsFn g_origCommitNonComputeConstants = nullptr;
    CommitConstantsToDeviceFn g_commitConstantsToDevice = nullptr;
    const std::uint32_t* g_rhiTlsIndex = nullptr;

    template<typename BindFn>
    bool CommitConstantStage(ID3D11DeviceContext* ctx, BYTE* ctxWrap, const std::size_t arrayOffset, const std::size_t countOffset, const std::int32_t bDiscardShared, BindFn bind) {
        const std::int32_t count = *reinterpret_cast<const std::int32_t*>(ctxWrap + countOffset);
        BYTE* const array = *reinterpret_cast<BYTE* const*>(ctxWrap + arrayOffset);
        if (!array || count < static_cast<std::int32_t>(kCbSlotCount)) return false;
        for (UINT slot = 0; slot < kCbSlotCount; ++slot) {
            BYTE* const cb = array + slot * kCbStride;
            if (*reinterpret_cast<const std::int32_t*>(cb + 0x18) == 0) continue;
            if (!g_commitConstantsToDevice(cb, bDiscardShared)) continue;
            const std::int32_t bucket = *reinterpret_cast<const std::int32_t*>(cb + 0x30);
            BYTE* const pool = *reinterpret_cast<BYTE* const*>(cb + 0x10);
            auto* const* const buffers = *reinterpret_cast<ID3D11Buffer* const* const*>(pool + 4);
            ID3D11Buffer* buffer = buffers[bucket];
            bind(ctx, slot, 1, &buffer);
        }
        return true;
    }

    void HookedCommitNonComputeConstants(void* rhi) {
        if (!g_active.load(std::memory_order_relaxed) || !g_rhiTlsIndex || !g_commitConstantsToDevice) {
            g_origCommitNonComputeConstants(rhi);
            return;
        }
        auto* const* const tlsArray = reinterpret_cast<BYTE* const*>(__readgsqword(0x58));
        BYTE* const tlsBlock = tlsArray ? tlsArray[*g_rhiTlsIndex] : nullptr;
        BYTE* const tlsState = tlsBlock ? *reinterpret_cast<BYTE* const*>(tlsBlock + kTlsStateOffset) : nullptr;
        BYTE* const ctxWrap = tlsState ? *reinterpret_cast<BYTE* const*>(tlsState) : nullptr;
        auto* const ctx = ctxWrap ? *reinterpret_cast<ID3D11DeviceContext* const*>(ctxWrap + 4) : nullptr;
        if (!ctx) {
            g_origCommitNonComputeConstants(rhi);
            return;
        }

        const std::int32_t bDiscardShared = *reinterpret_cast<const std::int32_t*>(tlsState + 0x578);
        bool ok = CommitConstantStage(ctx, ctxWrap, 0x0C, 0x14, bDiscardShared, [](ID3D11DeviceContext* c, const UINT slot, const UINT count, ID3D11Buffer* const* bufs) { c->VSSetConstantBuffers(slot, count, bufs); });
        if (ok && *reinterpret_cast<const std::int32_t*>(tlsState + 0x57C) != 0) {
            ok = CommitConstantStage(ctx, ctxWrap, 0x1C, 0x24, bDiscardShared, [](ID3D11DeviceContext* c, const UINT slot, const UINT count, ID3D11Buffer* const* bufs) { c->HSSetConstantBuffers(slot, count, bufs); });
            if (ok) {
                ok = CommitConstantStage(ctx, ctxWrap, 0x2C, 0x34, bDiscardShared, [](ID3D11DeviceContext* c, const UINT slot, const UINT count, ID3D11Buffer* const* bufs) { c->DSSetConstantBuffers(slot, count, bufs); });
            }
        }
        if (ok) {
            ok = CommitConstantStage(ctx, ctxWrap, 0x4C, 0x54, bDiscardShared, [](ID3D11DeviceContext* c, const UINT slot, const UINT count, ID3D11Buffer* const* bufs) { c->GSSetConstantBuffers(slot, count, bufs); });
        }
        if (ok) {
            ok = CommitConstantStage(ctx, ctxWrap, 0x3C, 0x44, bDiscardShared, [](ID3D11DeviceContext* c, const UINT slot, const UINT count, ID3D11Buffer* const* bufs) { c->PSSetConstantBuffers(slot, count, bufs); });
        }
        if (!ok) {
            g_origCommitNonComputeConstants(rhi);
            return;
        }
        *reinterpret_cast<std::int32_t*>(tlsState + 0x578) = 0;
    }

    void LookupRhiStateFinders() {
        g_origFindSampler = reinterpret_cast<FindSamplerFn>(ModuleScanner::FindPattern(kFindSamplerPattern, L"Paladins.exe"));
        g_origFindBlend = reinterpret_cast<FindBlendFn>(ModuleScanner::FindPattern(kFindBlendPattern, L"Paladins.exe"));
        g_origFindDepthStencil = reinterpret_cast<FindDepthStencilFn>(ModuleScanner::FindPattern(kFindDepthStencilPattern, L"Paladins.exe"));
        if (BYTE* const rasterFn = ModuleScanner::FindPattern(kFindRasterizerPattern, L"Paladins.exe")) {
            BYTE* const biasInst = rasterFn + kDepthBiasInstOffset;
            if (biasInst[0] == 0xF3 && biasInst[1] == 0x0F && biasInst[2] == 0x10 && biasInst[3] == 0x0D) {
                g_depthBiasBits = RipTarget<const volatile std::uint32_t>(biasInst, 8);
                g_origFindRasterizer = reinterpret_cast<FindRasterizerFn>(rasterFn);
            }
        }
        if (BYTE* const commitFn = ModuleScanner::FindPattern(kCommitConstantsPattern, L"Paladins.exe")) {
            BYTE* const tlsInst = commitFn + kTlsIndexInstOffset;
            BYTE* const callInst = commitFn + kCommitDeviceCallOffset;
            if (tlsInst[0] == 0x8B && tlsInst[1] == 0x0D && callInst[0] == 0xE8) {
                g_rhiTlsIndex = RipTarget<const std::uint32_t>(tlsInst, 6);
                g_commitConstantsToDevice = RipTarget<std::int32_t(void*, std::int32_t)>(callInst, 5);
                g_origCommitNonComputeConstants = reinterpret_cast<CommitNonComputeConstantsFn>(commitFn);
            }
        }
    }

    bool Install(ID3D11DeviceContext* context) {
        if (g_lookupDone) return g_hooked;
        g_lookupDone = true;
        if (!context) return false;
        void** const vtable = *reinterpret_cast<void***>(context);
        if (!vtable) return false;

        g_origVSSetConstantBuffers = reinterpret_cast<VSSetConstantBuffersFn>(vtable[kSlotVSSetConstantBuffers]);
        g_origPSSetShaderResources = reinterpret_cast<PSSetShaderResourcesFn>(vtable[kSlotPSSetShaderResources]);
        g_origPSSetShader = reinterpret_cast<PSSetShaderFn>(vtable[kSlotPSSetShader]);
        g_origPSSetSamplers = reinterpret_cast<PSSetSamplersFn>(vtable[kSlotPSSetSamplers]);
        g_origVSSetShader = reinterpret_cast<VSSetShaderFn>(vtable[kSlotVSSetShader]);
        g_origPSSetConstantBuffers = reinterpret_cast<PSSetConstantBuffersFn>(vtable[kSlotPSSetConstantBuffers]);
        g_origIASetInputLayout = reinterpret_cast<IASetInputLayoutFn>(vtable[kSlotIASetInputLayout]);
        g_origIASetVertexBuffers = reinterpret_cast<IASetVertexBuffersFn>(vtable[kSlotIASetVertexBuffers]);
        g_origIASetIndexBuffer = reinterpret_cast<IASetIndexBufferFn>(vtable[kSlotIASetIndexBuffer]);
        g_origGSSetShader = reinterpret_cast<GSSetShaderFn>(vtable[kSlotGSSetShader]);
        g_origIASetPrimitiveTopology = reinterpret_cast<IASetPrimitiveTopologyFn>(vtable[kSlotIASetPrimitiveTopology]);
        g_origVSSetShaderResources = reinterpret_cast<VSSetShaderResourcesFn>(vtable[kSlotVSSetShaderResources]);
        g_origVSSetSamplers = reinterpret_cast<VSSetSamplersFn>(vtable[kSlotVSSetSamplers]);
        g_origOMSetRenderTargets = reinterpret_cast<OMSetRenderTargetsFn>(vtable[kSlotOMSetRenderTargets]);
        g_origOMSetRenderTargetsAndUAVs = reinterpret_cast<OMSetRenderTargetsAndUAVsFn>(vtable[kSlotOMSetRenderTargetsAndUAVs]);
        g_origOMSetBlendState = reinterpret_cast<OMSetBlendStateFn>(vtable[kSlotOMSetBlendState]);
        g_origOMSetDepthStencilState = reinterpret_cast<OMSetDepthStencilStateFn>(vtable[kSlotOMSetDepthStencilState]);
        g_origRSSetState = reinterpret_cast<RSSetStateFn>(vtable[kSlotRSSetState]);
        g_origRSSetViewports = reinterpret_cast<RSSetViewportsFn>(vtable[kSlotRSSetViewports]);
        g_origRSSetScissorRects = reinterpret_cast<RSSetScissorRectsFn>(vtable[kSlotRSSetScissorRects]);
        g_origExecuteCommandList = reinterpret_cast<ExecuteCommandListFn>(vtable[kSlotExecuteCommandList]);
        g_origHSSetShader = reinterpret_cast<HSSetShaderFn>(vtable[kSlotHSSetShader]);
        g_origDSSetShader = reinterpret_cast<DSSetShaderFn>(vtable[kSlotDSSetShader]);
        g_origCSSetUnorderedAccessViews = reinterpret_cast<CSSetUnorderedAccessViewsFn>(vtable[kSlotCSSetUnorderedAccessViews]);
        g_origClearState = reinterpret_cast<ClearStateFn>(vtable[kSlotClearState]);
        LookupRhiStateFinders();

        DetourTransaction transaction("Performance D3D11 state cache", DetourTransaction::Threads::All);
        transaction.Attach(&g_origVSSetConstantBuffers, HookedVSSetConstantBuffers);
        transaction.Attach(&g_origPSSetShaderResources, HookedPSSetShaderResources);
        transaction.Attach(&g_origPSSetShader, HookedPSSetShader);
        transaction.Attach(&g_origPSSetSamplers, HookedPSSetSamplers);
        transaction.Attach(&g_origVSSetShader, HookedVSSetShader);
        transaction.Attach(&g_origPSSetConstantBuffers, HookedPSSetConstantBuffers);
        transaction.Attach(&g_origIASetInputLayout, HookedIASetInputLayout);
        transaction.Attach(&g_origIASetVertexBuffers, HookedIASetVertexBuffers);
        transaction.Attach(&g_origIASetIndexBuffer, HookedIASetIndexBuffer);
        transaction.Attach(&g_origGSSetShader, HookedGSSetShader);
        transaction.Attach(&g_origIASetPrimitiveTopology, HookedIASetPrimitiveTopology);
        transaction.Attach(&g_origVSSetShaderResources, HookedVSSetShaderResources);
        transaction.Attach(&g_origVSSetSamplers, HookedVSSetSamplers);
        transaction.Attach(&g_origOMSetRenderTargets, HookedOMSetRenderTargets);
        transaction.Attach(&g_origOMSetRenderTargetsAndUAVs, HookedOMSetRenderTargetsAndUAVs);
        transaction.Attach(&g_origOMSetBlendState, HookedOMSetBlendState);
        transaction.Attach(&g_origOMSetDepthStencilState, HookedOMSetDepthStencilState);
        transaction.Attach(&g_origRSSetState, HookedRSSetState);
        transaction.Attach(&g_origRSSetViewports, HookedRSSetViewports);
        transaction.Attach(&g_origRSSetScissorRects, HookedRSSetScissorRects);
        transaction.Attach(&g_origExecuteCommandList, HookedExecuteCommandList);
        transaction.Attach(&g_origHSSetShader, HookedHSSetShader);
        transaction.Attach(&g_origDSSetShader, HookedDSSetShader);
        transaction.Attach(&g_origCSSetUnorderedAccessViews, HookedCSSetUnorderedAccessViews);
        transaction.Attach(&g_origClearState, HookedClearState);
        if (g_origFindSampler) transaction.Attach(&g_origFindSampler, HookedFindSampler);
        if (g_origFindBlend) transaction.Attach(&g_origFindBlend, HookedFindBlend);
        if (g_origFindDepthStencil) transaction.Attach(&g_origFindDepthStencil, HookedFindDepthStencil);
        if (g_origFindRasterizer) transaction.Attach(&g_origFindRasterizer, HookedFindRasterizer);
        if (g_origCommitNonComputeConstants) transaction.Attach(&g_origCommitNonComputeConstants, HookedCommitNonComputeConstants);
        g_hooked = transaction.Commit();
        return g_hooked;
    }
} // namespace

namespace D3D11StateCache {
    void OnPresent(const ProductPresentFrame& frame, const bool enabled) {
        if (!enabled) {
            if (g_active.exchange(false, std::memory_order_relaxed)) {
                g_cache.InvalidateAll();
                g_rhiGeneration.fetch_add(1, std::memory_order_relaxed);
            }
            g_status.store(Status::Off, std::memory_order_relaxed);
            return;
        }
        if (frame.graphics.renderer != ProductRenderer::D3D11 || !frame.graphics.device) {
            g_active.store(false, std::memory_order_relaxed);
            g_status.store(Status::Unsupported, std::memory_order_relaxed);
            return;
        }
        if (g_deviceKey != frame.graphics.device || !g_contextRef) {
            g_contextRef.Reset();
            static_cast<ID3D11Device*>(frame.graphics.device)->GetImmediateContext(&g_contextRef);
            g_deviceKey = g_contextRef ? frame.graphics.device : nullptr;
            g_rhiGeneration.fetch_add(1, std::memory_order_relaxed);
        }
        ID3D11DeviceContext* const context = g_contextRef.Get();
        if (!context || !Install(context)) {
            g_active.store(false, std::memory_order_relaxed);
            g_status.store(Status::Unsupported, std::memory_order_relaxed);
            return;
        }
        g_context.store(context, std::memory_order_relaxed);
        // Reset every frame so external overlays or Present hooks can never
        // leave stale state across frame boundaries.
        g_cache.InvalidateAll();
        g_active.store(true, std::memory_order_relaxed);
        g_status.store(Status::Active, std::memory_order_relaxed);
    }

    void OnResize() {
        g_cache.InvalidateAll();
        g_rhiGeneration.fetch_add(1, std::memory_order_relaxed);
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_relaxed);
    }
} // namespace D3D11StateCache
