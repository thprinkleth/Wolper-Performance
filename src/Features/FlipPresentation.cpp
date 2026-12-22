#include "FlipPresentation.h"

#include <atomic>
#include <cstddef>
#include <dxgi1_5.h>
#include <windows.h>
#include <wrl/client.h>

#include "src/Hooks/DetourTransaction.h"
#include "src/Platform/DebugLog.h"

namespace {
    using Microsoft::WRL::ComPtr;
    using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);

    // IDXGIFactory::CreateSwapChain, after IUnknown's three and IDXGIObject's
    // four methods and EnumAdapters, MakeWindowAssociation, and
    // GetWindowAssociation.
    constexpr std::size_t kCreateSwapChainSlot = 10;

    std::atomic<bool> g_singleFrameQueue{false};
    std::atomic<bool> g_installAttempted{false};
    // Set before the hook is attached, then only read.
    CreateSwapChainFn g_createSwapChain = nullptr;
    bool g_tearingSupported = false;

    // A flip swap chain shows every queued frame, so a longer queue is delay.
    void LimitFrameQueue(IUnknown* device) {
        ComPtr<IDXGIDevice1> dxgiDevice;
        if (!device || FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice)))) return;
        const HRESULT result = dxgiDevice->SetMaximumFrameLatency(1);
        DebugLog::Print("flip presentation: frame queue of 1 result=0x%08lX", static_cast<unsigned long>(result));
    }

    // Paladins asks for three buffers: blit model when it is started with
    // -nodx11flip, and otherwise a flip chain of its own that lacks tearing
    // and the short queue, so both are remade. The overlay runtime's
    // single-buffer probe chain is left alone: flip needs two.
    // The swap chain gets no frame-latency waitable object: DXGI refuses to
    // take one into exclusive fullscreen, and the game then stops presenting.
    // If flip creation fails, the game's own description is used.
    HRESULT STDMETHODCALLTYPE CreateSwapChain(IDXGIFactory* factory, IUnknown* device, DXGI_SWAP_CHAIN_DESC* description, IDXGISwapChain** swapChain) {
        const bool remade = description && description->BufferCount >= 2 && (description->SwapEffect == DXGI_SWAP_EFFECT_DISCARD || description->SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD);
        if (!remade) return g_createSwapChain(factory, device, description, swapChain);
        DXGI_SWAP_CHAIN_DESC flip = *description;
        flip.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        if (g_tearingSupported) flip.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

        const HRESULT result = g_createSwapChain(factory, device, &flip, swapChain);
        DebugLog::Print("flip presentation: CreateSwapChain buffers=%u format=%d windowed=%d flags=0x%X result=0x%08lX", flip.BufferCount, static_cast<int>(flip.BufferDesc.Format), flip.Windowed ? 1 : 0, flip.Flags, static_cast<unsigned long>(result));
        if (FAILED(result)) return g_createSwapChain(factory, device, description, swapChain);
        if (g_singleFrameQueue.load(std::memory_order_relaxed)) LimitFrameQueue(device);
        return result;
    }

    // Every factory shares dxgi.dll's CreateSwapChain, so hooking the one
    // behind a factory of our own covers the game's.
    void Install() {
        ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return;
        ComPtr<IDXGIFactory5> factory5;
        BOOL tearing = FALSE;
        if (SUCCEEDED(factory.As(&factory5)) && SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing)))) {
            g_tearingSupported = tearing != FALSE;
        }
        g_createSwapChain = reinterpret_cast<CreateSwapChainFn>((*reinterpret_cast<void***>(factory.Get()))[kCreateSwapChainSlot]);
        DetourTransaction transaction("Performance swap chain creation");
        transaction.Attach(&g_createSwapChain, CreateSwapChain);
        const bool attached = transaction.Commit();
        DebugLog::Print("flip presentation: hook attached=%d tearing=%d", attached ? 1 : 0, g_tearingSupported ? 1 : 0);
    }
} // namespace

namespace FlipPresentation {
    void Request(const bool singleFrameQueue) {
        g_singleFrameQueue.store(singleFrameQueue, std::memory_order_relaxed);
        if (!g_installAttempted.exchange(true)) Install();
    }
} // namespace FlipPresentation
