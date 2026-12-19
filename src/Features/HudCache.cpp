#include "HudCache.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <detours.h>
#include <unordered_map>
#include <utility>
#include <windows.h>
#include <wrl/client.h>

#include "src/Hooks/DetourTransaction.h"
#include "src/Platform/ModuleScanner.h"
#include "src/Platform/RelativeAddress.h"

namespace {
    using HudCache::Status;
    using Microsoft::WRL::ComPtr;

    // FGFxEngine draws the Scaleform movies of a pass with one call
    // (0x140c2cea0: engine, pass) from the rendering thread's command
    // (0x140c10480), the batched command (0x140c0d4b0) and the path without a
    // rendering thread (0x140c2ce3f). The call sites are redirected instead of
    // the function, which the Reverse product fingerprints and detours. The
    // command pattern starts in the neighbouring command, whose body is the
    // same apart from its call.
    constexpr char kCommandCallPattern[] = "B8 28 00 00 00 48 83 C4 28 C3 CC CC CC CC CC 48 83 EC 28 48 8D 51 10 48 8B 49 08 E8 ? ? ? ? B8 28 00 00 00";
    constexpr std::size_t kCommandCallOffset = 27;
    constexpr char kBatchCallPattern[] = "48 8B 4B 08 E8 ? ? ? ? FF C7 3B 7B 18 7C";
    constexpr std::size_t kBatchCallOffset = 4;
    constexpr char kUnthreadedCallPattern[] = "48 8D 55 E7 48 8B 4D DF E8 ? ? ? ? 90 48 8D 45 E7";
    constexpr std::size_t kUnthreadedCallOffset = 8;
    // Any other first byte means another module detoured the pass and may
    // draw its own content inside it.
    constexpr BYTE kDrawMoviesFirstByte = 0x40;

    // The pass: its movies (0x8c bytes each, display handle at +0x44), their
    // count, zero at +0x10 when it draws onto the viewport rather than into
    // scene colour, and a layer filter at +0x14.
    constexpr std::size_t kPassMoviesOffset = 0x0;
    constexpr std::size_t kPassMovieCountOffset = 0x8;
    constexpr std::size_t kPassSceneColorOffset = 0x10;
    constexpr std::size_t kPassLayerOffset = 0x14;
    constexpr std::size_t kMovieStride = 0x8c;
    constexpr std::size_t kMovieHandleOffset = 0x44;
    constexpr int kMaximumMovies = 64;

    // MovieImpl::Capture (0x141b669a0) hands the graphics thread every new
    // snapshot through its render context's Capture (0x141b56da0, the context
    // at movie +0x4390).
    constexpr char kSnapshotCallPattern[] = "48 8D 8F 90 43 00 00 E8 ? ? ? ? 48 8B 4F 18 33 D2 48 8B 01 FF 50 58 C6 87 A0 44 00 00 01";
    constexpr std::size_t kSnapshotCallOffset = 7;

    // After a pass met a blend the picture can't hold, passes draw directly.
    constexpr double kDirectSeconds = 2.0;

    constexpr int kSlotOMSetRenderTargets = 33;
    constexpr int kSlotOMSetRenderTargetsAndUAVs = 34;
    constexpr int kSlotOMSetBlendState = 35;

    constexpr char kVertexShader[] = R"(
float4 main(uint id : SV_VertexID) : SV_Position {
    float2 corner = float2((id << 1) & 2, id & 2);
    return float4(corner * float2(2, -2) + float2(-1, 1), 0, 1);
})";
    constexpr char kPixelShader[] = R"(
Texture2D<float4> picture : register(t0);
float4 main(float4 position : SV_Position) : SV_Target {
    return picture.Load(int3(position.xy, 0));
})";

    using DrawMoviesFn = void (*)(void* engine, void* pass);
    using ContextCaptureFn = bool (*)(void* context);
    using SetTargetsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
    using SetTargetsAndUavsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*, UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*);
    using SetBlendFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11BlendState*, const FLOAT[4], UINT);

    struct CallSite {
        BYTE* call = nullptr;
        std::int32_t original = 0;
    };

    // Game thread; the lookup is published to the presenting thread by g_supported.
    bool g_lookupDone = false;
    bool g_snapshotsHookTried = false;
    ContextCaptureFn g_originalContextCapture = nullptr;
    DrawMoviesFn g_drawMovies = nullptr;
    CallSite g_sites[3];
    int g_siteCount = 0;

    std::atomic<bool> g_enabled{false};
    std::atomic<bool> g_supported{false};
    std::atomic<bool> g_unsupported{false};
    std::atomic<bool> g_inMatch{false};
    std::atomic<std::uint64_t> g_snapshots{0};
    std::atomic<Status> g_status{Status::Off};
    std::atomic<std::uint64_t> g_drawnPasses{0};
    std::atomic<std::uint64_t> g_reusedPasses{0};
    std::atomic<DWORD> g_presentThread{0};

    // Trampolines of the context methods, valid once hooked.
    SetTargetsFn g_setTargets = nullptr;
    SetTargetsAndUavsFn g_setTargetsAndUavs = nullptr;
    SetBlendFn g_setBlend = nullptr;

    // Presenting thread, which also runs the interface pass.
    struct Renderer {
        void* deviceKey = nullptr;
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11DeviceContext> context;
        bool contextHookTried = false;
        bool contextHooked = false;
        bool drawingFailed = false;
        ComPtr<ID3D11VertexShader> vertexShader;
        ComPtr<ID3D11PixelShader> pixelShader;
        ComPtr<ID3D11BlendState> overBlend;
        ComPtr<ID3D11RasterizerState> raster;
        BYTE* stub = nullptr;
        bool sitesPatched = false;
        bool ready = false;
        // Identity only, refreshed every Present.
        ID3D11Resource* backBuffer = nullptr;
        // The game's view of the back buffer, which the picture goes onto.
        ComPtr<ID3D11RenderTargetView> screen;
        ID3D11Resource* screenResource = nullptr;
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11RenderTargetView> pictureTarget;
        ComPtr<ID3D11ShaderResourceView> pictureView;
        UINT width = 0;
        UINT height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        bool valid = false;
        std::uint64_t snapshot = 0;
        std::uint64_t movies = 0;
        LONGLONG directUntil = 0;
        // Each game blend state with the one that draws it into the picture,
        // or null when it needs the screen beneath. Holding the game's state
        // keeps its address from being reused.
        std::unordered_map<ID3D11BlendState*, std::pair<ComPtr<ID3D11BlendState>, ComPtr<ID3D11BlendState>>> blends;
    };
    Renderer g_renderer;

    // One interface pass while it runs. Targets and blend are what the game
    // last asked for; the held references keep the ones bound at its start.
    struct Pass {
        ID3D11DeviceContext* context = nullptr;
        ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        UINT targetCount = 0;
        ID3D11DepthStencilView* depth = nullptr;
        ID3D11BlendState* blend = nullptr;
        FLOAT blendFactor[4] = {1.f, 1.f, 1.f, 1.f};
        UINT sampleMask = 0xffffffff;
        ComPtr<ID3D11RenderTargetView> heldTargets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
        ComPtr<ID3D11DepthStencilView> heldDepth;
        ComPtr<ID3D11BlendState> heldBlend;
        bool onPicture = false;
        bool drewPicture = false;
        // The rest of the pass draws onto the screen as the game asks.
        bool direct = false;
    };
    std::atomic<Pass*> g_pass{nullptr};

    LONGLONG Now() {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        return now.QuadPart;
    }

    LONGLONG DirectTicks() {
        static const LONGLONG ticks = [] {
            LARGE_INTEGER frequency;
            QueryPerformanceFrequency(&frequency);
            return static_cast<LONGLONG>(static_cast<double>(frequency.QuadPart) * kDirectSeconds);
        }();
        return ticks;
    }

    template<typename T>
    T Read(const void* base, const std::size_t offset) {
        T value;
        std::memcpy(&value, static_cast<const BYTE*>(base) + offset, sizeof(value));
        return value;
    }

    bool CountedContextCapture(void* context) {
        const bool captured = g_originalContextCapture(context);
        // Counted after the capture, so a pass that sees the count draws it.
        g_snapshots.fetch_add(1, std::memory_order_release);
        return captured;
    }

    // ==================== Drawing the picture ====================

    // Pipeline state the picture's draw changes, restored through the context
    // so the state cache sees the game's state again.
    class SavedState {
    public:
        explicit SavedState(ID3D11DeviceContext* context) : context_(context) {
            context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets_, &depth_);
            context->OMGetBlendState(&blend_, blendFactor_, &sampleMask_);
            context->RSGetState(&raster_);
            context->RSGetViewports(&viewportCount_, viewports_);
            context->IAGetInputLayout(&layout_);
            context->IAGetPrimitiveTopology(&topology_);
            context->VSGetShader(&vertex_, nullptr, nullptr);
            context->HSGetShader(&hull_, nullptr, nullptr);
            context->DSGetShader(&domain_, nullptr, nullptr);
            context->GSGetShader(&geometry_, nullptr, nullptr);
            context->PSGetShader(&pixel_, nullptr, nullptr);
            context->PSGetShaderResources(0, 1, &resource_);
        }

        ~SavedState() {
            context_->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets_, depth_.Get());
            context_->OMSetBlendState(blend_.Get(), blendFactor_, sampleMask_);
            context_->RSSetState(raster_.Get());
            context_->RSSetViewports(viewportCount_, viewports_);
            context_->IASetInputLayout(layout_.Get());
            context_->IASetPrimitiveTopology(topology_);
            context_->VSSetShader(vertex_.Get(), nullptr, 0);
            context_->HSSetShader(hull_.Get(), nullptr, 0);
            context_->DSSetShader(domain_.Get(), nullptr, 0);
            context_->GSSetShader(geometry_.Get(), nullptr, 0);
            context_->PSSetShader(pixel_.Get(), nullptr, 0);
            ID3D11ShaderResourceView* const resource = resource_.Get();
            context_->PSSetShaderResources(0, 1, &resource);
            for (ID3D11RenderTargetView* target : targets_) {
                if (target) target->Release();
            }
        }

        SavedState(const SavedState&) = delete;
        SavedState& operator=(const SavedState&) = delete;

    private:
        ID3D11DeviceContext* context_;
        ID3D11RenderTargetView* targets_[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        ComPtr<ID3D11DepthStencilView> depth_;
        ComPtr<ID3D11BlendState> blend_;
        FLOAT blendFactor_[4] = {};
        UINT sampleMask_ = 0;
        ComPtr<ID3D11RasterizerState> raster_;
        UINT viewportCount_ = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        D3D11_VIEWPORT viewports_[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
        ComPtr<ID3D11InputLayout> layout_;
        D3D11_PRIMITIVE_TOPOLOGY topology_ = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
        ComPtr<ID3D11VertexShader> vertex_;
        ComPtr<ID3D11HullShader> hull_;
        ComPtr<ID3D11DomainShader> domain_;
        ComPtr<ID3D11GeometryShader> geometry_;
        ComPtr<ID3D11PixelShader> pixel_;
        ComPtr<ID3D11ShaderResourceView> resource_;
    };

    // Puts the picture over the screen: premultiplied colour, coverage in alpha.
    void Composite(ID3D11DeviceContext* context) {
        const Renderer& r = g_renderer;
        const SavedState saved(context);
        ID3D11RenderTargetView* const screen = r.screen.Get();
        context->OMSetRenderTargets(1, &screen, nullptr);
        const D3D11_VIEWPORT viewport{0.f, 0.f, static_cast<float>(r.width), static_cast<float>(r.height), 0.f, 1.f};
        context->RSSetViewports(1, &viewport);
        context->RSSetState(r.raster.Get());
        context->OMSetBlendState(r.overBlend.Get(), nullptr, 0xffffffff);
        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(r.vertexShader.Get(), nullptr, 0);
        context->HSSetShader(nullptr, nullptr, 0);
        context->DSSetShader(nullptr, nullptr, 0);
        context->GSSetShader(nullptr, nullptr, 0);
        context->PSSetShader(r.pixelShader.Get(), nullptr, 0);
        ID3D11ShaderResourceView* const picture = r.pictureView.Get();
        context->PSSetShaderResources(0, 1, &picture);
        context->Draw(3, 0);
        // Unbound again before the picture next becomes a target.
        ID3D11ShaderResourceView* const none = nullptr;
        context->PSSetShaderResources(0, 1, &none);
    }

    bool PrepareDrawing() {
        Renderer& r = g_renderer;
        if (r.vertexShader) return true;
        if (r.drawingFailed) return false;
        r.drawingFailed = true;

        ComPtr<ID3DBlob> vertexCode;
        ComPtr<ID3DBlob> pixelCode;
        if (FAILED(D3DCompile(kVertexShader, sizeof(kVertexShader) - 1, nullptr, nullptr, nullptr, "main", "vs_4_0", 0, 0, &vertexCode, nullptr))) return false;
        if (FAILED(D3DCompile(kPixelShader, sizeof(kPixelShader) - 1, nullptr, nullptr, nullptr, "main", "ps_4_0", 0, 0, &pixelCode, nullptr))) return false;

        D3D11_BLEND_DESC blend{};
        auto& over = blend.RenderTarget[0];
        over.BlendEnable = TRUE;
        over.SrcBlend = D3D11_BLEND_ONE;
        over.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        over.BlendOp = D3D11_BLEND_OP_ADD;
        over.SrcBlendAlpha = D3D11_BLEND_ZERO;
        over.DestBlendAlpha = D3D11_BLEND_ONE;
        over.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        over.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        D3D11_RASTERIZER_DESC raster{};
        raster.FillMode = D3D11_FILL_SOLID;
        raster.CullMode = D3D11_CULL_NONE;
        raster.DepthClipEnable = TRUE;

        ComPtr<ID3D11VertexShader> vertexShader;
        if (FAILED(r.device->CreateVertexShader(vertexCode->GetBufferPointer(), vertexCode->GetBufferSize(), nullptr, &vertexShader))) return false;
        if (FAILED(r.device->CreatePixelShader(pixelCode->GetBufferPointer(), pixelCode->GetBufferSize(), nullptr, &r.pixelShader))) return false;
        if (FAILED(r.device->CreateBlendState(&blend, &r.overBlend))) return false;
        if (FAILED(r.device->CreateRasterizerState(&raster, &r.raster))) return false;
        r.vertexShader = std::move(vertexShader);
        r.drawingFailed = false;
        return true;
    }

    // Sizes the picture to the screen view, which becomes where it goes.
    bool PreparePicture(ID3D11RenderTargetView* screen) {
        Renderer& r = g_renderer;
        ComPtr<ID3D11Resource> resource;
        screen->GetResource(&resource);
        ComPtr<ID3D11Texture2D> screenTexture;
        if (FAILED(resource.As(&screenTexture))) return false;
        D3D11_TEXTURE2D_DESC screenDesc;
        screenTexture->GetDesc(&screenDesc);
        D3D11_RENDER_TARGET_VIEW_DESC viewDesc;
        screen->GetDesc(&viewDesc);
        if (screenDesc.SampleDesc.Count != 1 || viewDesc.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D) return false;

        r.screen = screen;
        r.screenResource = resource.Get();
        if (r.texture && r.width == screenDesc.Width && r.height == screenDesc.Height && r.format == viewDesc.Format) return true;

        r.texture.Reset();
        r.pictureTarget.Reset();
        r.pictureView.Reset();
        r.valid = false;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = screenDesc.Width;
        desc.Height = screenDesc.Height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = viewDesc.Format;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(r.device->CreateTexture2D(&desc, nullptr, &r.texture)) || FAILED(r.device->CreateRenderTargetView(r.texture.Get(), nullptr, &r.pictureTarget)) || FAILED(r.device->CreateShaderResourceView(r.texture.Get(), nullptr, &r.pictureView))) {
            r.texture.Reset();
            r.pictureTarget.Reset();
            r.pictureView.Reset();
            return false;
        }
        r.width = desc.Width;
        r.height = desc.Height;
        r.format = desc.Format;
        return true;
    }

    void ReleasePicture() {
        Renderer& r = g_renderer;
        r.screen.Reset();
        r.screenResource = nullptr;
        r.texture.Reset();
        r.pictureTarget.Reset();
        r.pictureView.Reset();
        r.width = 0;
        r.height = 0;
        r.valid = false;
    }

    // ==================== Redirecting the pass ====================

    // The blend that draws a game blend into the transparent picture so that
    // the picture over the screen matches drawing onto the screen: "over" keeps
    // premultiplied colour and coverage, added light covers nothing. Null when
    // the blend needs what is on the screen.
    ComPtr<ID3D11BlendState> MakePictureBlend(ID3D11BlendState* state) {
        D3D11_BLEND_DESC desc;
        state->GetDesc(&desc);
        auto& target = desc.RenderTarget[0];
        if (desc.AlphaToCoverageEnable) return {};
        if ((target.RenderTargetWriteMask & D3D11_COLOR_WRITE_ENABLE_ALL) == 0) return state;
        constexpr UINT8 kRgb = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
        if (!target.BlendEnable || target.BlendOp != D3D11_BLEND_OP_ADD || (target.RenderTargetWriteMask & kRgb) != kRgb) return {};

        const bool scaledSource = target.SrcBlend == D3D11_BLEND_SRC_ALPHA || target.SrcBlend == D3D11_BLEND_ONE;
        if (target.DestBlend == D3D11_BLEND_INV_SRC_ALPHA && scaledSource) {
            target.SrcBlendAlpha = D3D11_BLEND_ONE;
            target.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        } else if (target.DestBlend == D3D11_BLEND_ONE && (scaledSource || target.SrcBlend == D3D11_BLEND_ZERO)) {
            target.SrcBlendAlpha = D3D11_BLEND_ZERO;
            target.DestBlendAlpha = D3D11_BLEND_ONE;
        } else {
            return {};
        }
        target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        target.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        desc.IndependentBlendEnable = FALSE;
        ComPtr<ID3D11BlendState> pictureBlend;
        if (FAILED(g_renderer.device->CreateBlendState(&desc, &pictureBlend))) return {};
        return pictureBlend;
    }

    ID3D11BlendState* PictureBlend(ID3D11BlendState* state) {
        if (!state) return nullptr;
        auto& blends = g_renderer.blends;
        if (const auto found = blends.find(state); found != blends.end()) return found->second.second.Get();
        ComPtr<ID3D11BlendState> pictureBlend = MakePictureBlend(state);
        ID3D11BlendState* const result = pictureBlend.Get();
        blends.emplace(state, std::pair{ComPtr<ID3D11BlendState>(state), std::move(pictureBlend)});
        return result;
    }

    bool IsScreen(ID3D11RenderTargetView* view) {
        if (!view) return false;
        ComPtr<ID3D11Resource> resource;
        view->GetResource(&resource);
        return resource.Get() == g_renderer.backBuffer;
    }

    // Puts what the pass drew so far on screen and leaves the rest of it to
    // draw there as the game asks.
    void GoDirect(Pass& pass) {
        pass.direct = true;
        g_setTargets(pass.context, pass.targetCount, pass.targets, pass.depth);
        g_setBlend(pass.context, pass.blend, pass.blendFactor, pass.sampleMask);
        if (pass.drewPicture) Composite(pass.context);
        g_renderer.valid = false;
        g_renderer.directUntil = Now() + DirectTicks();
    }

    bool ApplyBlend(Pass& pass) {
        ID3D11BlendState* state = pass.blend;
        if (pass.onPicture) {
            state = PictureBlend(pass.blend);
            if (!state) return false;
        }
        g_setBlend(pass.context, state, pass.blendFactor, pass.sampleMask);
        return true;
    }

    // Binds the game's targets with the picture in place of the screen.
    void ApplyTargets(Pass& pass) {
        Renderer& r = g_renderer;
        ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
        bool onPicture = false;
        for (UINT index = 0; index < pass.targetCount; ++index) {
            targets[index] = pass.targets[index];
            if (!IsScreen(targets[index])) continue;
            if (!pass.drewPicture) {
                if (!PreparePicture(targets[index])) {
                    GoDirect(pass);
                    return;
                }
                constexpr FLOAT kClear[4] = {};
                pass.context->ClearRenderTargetView(r.pictureTarget.Get(), kClear);
                pass.drewPicture = true;
            } else if (targets[index] != r.screen.Get()) {
                // Another view of the back buffer may differ in format.
                GoDirect(pass);
                return;
            }
            targets[index] = r.pictureTarget.Get();
            onPicture = true;
        }
        g_setTargets(pass.context, pass.targetCount, targets, pass.depth);
        if (onPicture == pass.onPicture) return;
        pass.onPicture = onPicture;
        if (!ApplyBlend(pass)) GoDirect(pass);
    }

    Pass* ActivePass(ID3D11DeviceContext* context) {
        Pass* const pass = g_pass.load(std::memory_order_relaxed);
        return pass && !pass->direct && context == pass->context ? pass : nullptr;
    }

    void STDMETHODCALLTYPE PassSetTargets(ID3D11DeviceContext* context, const UINT count, ID3D11RenderTargetView* const* views, ID3D11DepthStencilView* depth) {
        Pass* const pass = ActivePass(context);
        if (!pass) {
            g_setTargets(context, count, views, depth);
            return;
        }
        if (count > D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT || (count > 0 && !views)) {
            GoDirect(*pass);
            g_setTargets(context, count, views, depth);
            return;
        }
        pass->targetCount = count;
        for (UINT index = 0; index < count; ++index)
            pass->targets[index] = views[index];
        pass->depth = depth;
        ApplyTargets(*pass);
    }

    void STDMETHODCALLTYPE PassSetTargetsAndUavs(ID3D11DeviceContext* context, const UINT count, ID3D11RenderTargetView* const* views, ID3D11DepthStencilView* depth, const UINT uavStart, const UINT uavCount, ID3D11UnorderedAccessView* const* uavs, const UINT* initialCounts) {
        if (Pass* const pass = ActivePass(context)) GoDirect(*pass);
        g_setTargetsAndUavs(context, count, views, depth, uavStart, uavCount, uavs, initialCounts);
    }

    void STDMETHODCALLTYPE PassSetBlend(ID3D11DeviceContext* context, ID3D11BlendState* state, const FLOAT factor[4], const UINT sampleMask) {
        Pass* const pass = ActivePass(context);
        if (!pass) {
            g_setBlend(context, state, factor, sampleMask);
            return;
        }
        pass->blend = state;
        constexpr FLOAT kDefaultFactor[4] = {1.f, 1.f, 1.f, 1.f};
        std::memcpy(pass->blendFactor, factor ? factor : kDefaultFactor, sizeof(pass->blendFactor));
        pass->sampleMask = sampleMask;
        if (!ApplyBlend(*pass)) GoDirect(*pass);
    }

    // ==================== The pass ====================

    bool Eligible(const void* pass) {
        if (!g_enabled.load(std::memory_order_relaxed) || !g_inMatch.load(std::memory_order_relaxed)) return false;
        if (GetCurrentThreadId() != g_presentThread.load(std::memory_order_relaxed) || !g_renderer.ready) return false;
        if (*reinterpret_cast<const BYTE*>(g_drawMovies) != kDrawMoviesFirstByte) return false;
        const int count = Read<int>(pass, kPassMovieCountOffset);
        return Read<int>(pass, kPassSceneColorOffset) == 0 && count >= 0 && count <= kMaximumMovies && (count == 0 || Read<const BYTE*>(pass, kPassMoviesOffset));
    }

    std::uint64_t MoviesKey(const void* engine, const void* pass) {
        std::uint64_t hash = 14695981039346656037ull;
        const auto mix = [&hash](const std::uint64_t value) { hash = (hash ^ value) * 1099511628211ull; };
        mix(reinterpret_cast<std::uintptr_t>(engine));
        const int count = Read<int>(pass, kPassMovieCountOffset);
        mix(static_cast<std::uint64_t>(count));
        mix(static_cast<std::uint64_t>(Read<int>(pass, kPassLayerOffset)));
        const BYTE* const movies = Read<const BYTE*>(pass, kPassMoviesOffset);
        for (int index = 0; index < count; ++index)
            mix(Read<std::uint64_t>(movies, index * kMovieStride + kMovieHandleOffset));
        return hash;
    }

    void CachedDrawMovies(void* engine, void* pass) {
        if (!Eligible(pass)) {
            g_drawMovies(engine, pass);
            return;
        }
        Renderer& r = g_renderer;
        ID3D11DeviceContext* const context = r.context.Get();
        const std::uint64_t snapshot = g_snapshots.load(std::memory_order_acquire);
        const std::uint64_t movies = MoviesKey(engine, pass);
        if (r.valid && snapshot == r.snapshot && movies == r.movies && r.screenResource == r.backBuffer) {
            Composite(context);
            g_reusedPasses.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        r.valid = false;
        g_drawnPasses.fetch_add(1, std::memory_order_relaxed);
        if (Now() < r.directUntil) {
            g_drawMovies(engine, pass);
            return;
        }

        Pass current;
        current.context = context;
        ID3D11RenderTargetView* bound[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, bound, &current.heldDepth);
        for (UINT index = 0; index < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++index) {
            current.heldTargets[index].Attach(bound[index]);
            current.targets[index] = bound[index];
        }
        current.targetCount = D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT;
        current.depth = current.heldDepth.Get();
        context->OMGetBlendState(&current.heldBlend, current.blendFactor, &current.sampleMask);
        current.blend = current.heldBlend.Get();

        g_pass.store(&current, std::memory_order_relaxed);
        ApplyTargets(current);
        g_drawMovies(engine, pass);
        g_pass.store(nullptr, std::memory_order_relaxed);
        if (current.direct || !current.drewPicture) return;

        g_setTargets(context, current.targetCount, current.targets, current.depth);
        g_setBlend(context, current.blend, current.blendFactor, current.sampleMask);
        Composite(context);
        r.valid = true;
        r.snapshot = snapshot;
        r.movies = movies;
    }

    // ==================== Setup ====================

    BYTE* FindCall(const char* pattern, const std::size_t offset) {
        BYTE* const match = ModuleScanner::FindPattern(pattern, L"Paladins.exe");
        return match && match[offset] == 0xE8 ? match + offset : nullptr;
    }

    void AddSite(BYTE* call) {
        if (!call || RelativeAddress::ResolveCallTarget<DrawMoviesFn>(call) != g_drawMovies) return;
        g_sites[g_siteCount++] = {call, Read<std::int32_t>(call, 1)};
    }

    // Game thread, once. The command's call site is the one every frame with a
    // rendering thread takes, so without it nothing is patched.
    void Lookup() {
        g_lookupDone = true;
        BYTE* const command = FindCall(kCommandCallPattern, kCommandCallOffset);
        BYTE* const snapshot = FindCall(kSnapshotCallPattern, kSnapshotCallOffset);
        if (!command || !snapshot) return;
        g_drawMovies = RelativeAddress::ResolveCallTarget<DrawMoviesFn>(command);
        g_originalContextCapture = RelativeAddress::ResolveCallTarget<ContextCaptureFn>(snapshot);
        AddSite(command);
        AddSite(FindCall(kBatchCallPattern, kBatchCallOffset));
        AddSite(FindCall(kUnthreadedCallPattern, kUnthreadedCallOffset));
    }

    bool HookSnapshots() {
        DetourTransaction transaction("Performance HUD snapshots", DetourTransaction::Threads::All);
        transaction.Attach(&g_originalContextCapture, CountedContextCapture);
        return transaction.Commit();
    }

    bool HookContext(ID3D11DeviceContext* context) {
        Renderer& r = g_renderer;
        if (r.contextHookTried) return r.contextHooked;
        r.contextHookTried = true;
        void** const vtable = *reinterpret_cast<void***>(context);
        g_setTargets = reinterpret_cast<SetTargetsFn>(vtable[kSlotOMSetRenderTargets]);
        g_setTargetsAndUavs = reinterpret_cast<SetTargetsAndUavsFn>(vtable[kSlotOMSetRenderTargetsAndUAVs]);
        g_setBlend = reinterpret_cast<SetBlendFn>(vtable[kSlotOMSetBlendState]);
        DetourTransaction transaction("Performance HUD cache", DetourTransaction::Threads::All);
        transaction.Attach(&g_setTargets, PassSetTargets);
        transaction.Attach(&g_setTargetsAndUavs, PassSetTargetsAndUavs);
        transaction.Attach(&g_setBlend, PassSetBlend);
        r.contextHooked = transaction.Commit();
        return r.contextHooked;
    }

    bool WriteDisplacement(BYTE* call, const std::int32_t displacement) {
        DWORD protection = 0;
        if (!VirtualProtect(call + 1, sizeof(displacement), PAGE_EXECUTE_READWRITE, &protection)) return false;
        std::memcpy(call + 1, &displacement, sizeof(displacement));
        VirtualProtect(call + 1, sizeof(displacement), protection, &protection);
        FlushInstructionCache(GetCurrentProcess(), call + 1, sizeof(displacement));
        return true;
    }

    // A jump to CachedDrawMovies within rel32 reach of every call site.
    BYTE* MakeStub() {
        DWORD size = 0;
        auto* const stub = static_cast<BYTE*>(DetourAllocateRegionWithinJumpBounds(g_sites[0].call, &size));
        if (!stub) return nullptr;
        for (int index = 0; index < g_siteCount; ++index) {
            const std::int64_t distance = stub - (g_sites[index].call + 5);
            if (distance != static_cast<std::int32_t>(distance)) {
                VirtualFree(stub, 0, MEM_RELEASE);
                return nullptr;
            }
        }
        constexpr BYTE kJumpIndirect[] = {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};
        void* const target = reinterpret_cast<void*>(&CachedDrawMovies);
        std::memcpy(stub, kJumpIndirect, sizeof(kJumpIndirect));
        std::memcpy(stub + sizeof(kJumpIndirect), &target, sizeof(target));
        DWORD protection = 0;
        VirtualProtect(stub, size, PAGE_EXECUTE_READ, &protection);
        FlushInstructionCache(GetCurrentProcess(), stub, sizeof(kJumpIndirect) + sizeof(target));
        return stub;
    }

    // Presenting thread: the only thread that runs these call sites, so a
    // rewritten displacement is never read halfway.
    bool PatchSites(const bool patch) {
        Renderer& r = g_renderer;
        if (patch == r.sitesPatched) return true;
        if (patch && !r.stub) r.stub = MakeStub();
        if (patch && !r.stub) return false;
        for (int index = 0; index < g_siteCount; ++index) {
            const CallSite& site = g_sites[index];
            WriteDisplacement(site.call, patch ? static_cast<std::int32_t>(r.stub - (site.call + 5)) : site.original);
        }
        r.sitesPatched = patch;
        if (!patch) {
            VirtualFree(r.stub, 0, MEM_RELEASE);
            r.stub = nullptr;
        }
        return true;
    }

    bool PrepareDevice(void* device) {
        Renderer& r = g_renderer;
        if (r.deviceKey == device && r.context) return true;
        ReleasePicture();
        r.blends.clear();
        r.vertexShader.Reset();
        r.pixelShader.Reset();
        r.overBlend.Reset();
        r.raster.Reset();
        r.drawingFailed = false;
        r.context.Reset();
        r.device = static_cast<ID3D11Device*>(device);
        r.device->GetImmediateContext(&r.context);
        r.deviceKey = r.context ? device : nullptr;
        return r.context != nullptr;
    }

    void Stop() {
        Renderer& r = g_renderer;
        r.ready = false;
        PatchSites(false);
        ReleasePicture();
        r.blends.clear();
        g_drawnPasses.store(0, std::memory_order_relaxed);
        g_reusedPasses.store(0, std::memory_order_relaxed);
    }
} // namespace

namespace HudCache {
    void Update(const bool enabled, const bool inMatch) {
        if (enabled && !g_lookupDone) Lookup();
        if (enabled && !g_snapshotsHookTried) {
            g_snapshotsHookTried = true;
            const bool hooked = g_siteCount > 0 && HookSnapshots();
            g_supported.store(hooked, std::memory_order_release);
            g_unsupported.store(!hooked, std::memory_order_relaxed);
        }
        g_inMatch.store(inMatch, std::memory_order_relaxed);
        g_enabled.store(enabled, std::memory_order_release);
    }

    void OnPresent(const ProductPresentFrame& frame) {
        g_presentThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
        Renderer& r = g_renderer;
        const bool enabled = g_enabled.load(std::memory_order_acquire);
        const bool supported = g_supported.load(std::memory_order_acquire);
        if (!enabled || !supported || !g_inMatch.load(std::memory_order_relaxed)) {
            if (r.sitesPatched || r.texture) Stop();
            r.ready = false;
            g_status.store(!enabled ? Status::Off : g_unsupported.load(std::memory_order_relaxed) ? Status::Unsupported : Status::Waiting, std::memory_order_relaxed);
            return;
        }
        const bool usable = frame.graphics.renderer == ProductRenderer::D3D11 && frame.graphics.device && frame.swapChain;
        if (!usable || !PrepareDevice(frame.graphics.device) || !HookContext(r.context.Get()) || !PrepareDrawing() || !PatchSites(true)) {
            Stop();
            g_status.store(Status::Unsupported, std::memory_order_relaxed);
            return;
        }
        ComPtr<ID3D11Texture2D> backBuffer;
        r.backBuffer = SUCCEEDED(frame.swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) ? backBuffer.Get() : nullptr;
        r.ready = r.backBuffer != nullptr;
        const bool passOwned = *reinterpret_cast<const BYTE*>(g_drawMovies) == kDrawMoviesFirstByte;
        g_status.store(r.ready && passOwned ? Status::Active : Status::Unsupported, std::memory_order_relaxed);
    }

    void OnResize() {
        Renderer& r = g_renderer;
        ReleasePicture();
        r.backBuffer = nullptr;
        r.ready = false;
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_relaxed);
    }

    int ReusedPercent() {
        const std::uint64_t reused = g_reusedPasses.load(std::memory_order_relaxed);
        const std::uint64_t drawn = g_drawnPasses.load(std::memory_order_relaxed);
        return reused + drawn == 0 ? 0 : static_cast<int>(reused * 100 / (reused + drawn));
    }
} // namespace HudCache
