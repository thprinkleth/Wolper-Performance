#include "InstantAltTab.h"

#include <atomic>
#include <cstddef>
#include <dxgi.h>
#include <windows.h>
#include <wrl/client.h>

#include "Proton.h"
#include "src/Hooks/DetourTransaction.h"
#include "src/Platform/DebugLog.h"
#include "src/Runtime/ProductExtension.h"

namespace {
    using Microsoft::WRL::ComPtr;
    using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
    using SetFullscreenStateFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, BOOL, IDXGIOutput*);
    using ResizeTargetFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, const DXGI_MODE_DESC*);

    // IDXGIFactory::CreateSwapChain, after IUnknown's three, IDXGIObject's
    // four, EnumAdapters, MakeWindowAssociation, and GetWindowAssociation.
    constexpr std::size_t kCreateSwapChainSlot = 10;
    // IDXGISwapChain slots, after IUnknown's three, IDXGIObject's four,
    // GetDevice, Present, and GetBuffer.
    constexpr std::size_t kSetFullscreenStateSlot = 10;
    constexpr std::size_t kResizeTargetSlot = 14;

    std::atomic<bool> g_createHookAttempted{false};
    // Set before the hook is attached, then only read.
    CreateSwapChainFn g_createSwapChain = nullptr;

    // Render thread only.
    bool g_installAttempted = false;
    SetFullscreenStateFn g_setFullscreenState = nullptr;
    ResizeTargetFn g_resizeTarget = nullptr;
    // The window shown as borderless fullscreen in place of exclusive mode,
    // and whether it still has to be fitted to its monitor.
    std::atomic<HWND> g_coveredWindow{nullptr};
    std::atomic<bool> g_fitPending{false};

    // The swap chain's window if `size` (its buffers' when null) matches the
    // window's monitor. On Windows only flip swap chains stay windowed because
    // DWM composes windowed blit swap chains a frame later; under Proton/DXVK
    // all swap effects present through Vulkan, so any monitor-sized chain
    // avoids DXGI exclusive fullscreen.
    HWND CoverableDescription(const DXGI_SWAP_CHAIN_DESC& description, const DXGI_MODE_DESC* size) {
        if (!description.OutputWindow) return nullptr;
        if (!Proton::Active() && description.SwapEffect != DXGI_SWAP_EFFECT_FLIP_DISCARD && description.SwapEffect != DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL) return nullptr;
        MONITORINFO monitor{sizeof(monitor)};
        if (!GetMonitorInfoW(MonitorFromWindow(description.OutputWindow, MONITOR_DEFAULTTONEAREST), &monitor)) return nullptr;
        const DXGI_MODE_DESC& mode = size ? *size : description.BufferDesc;
        const RECT& area = monitor.rcMonitor;
        if (area.right <= area.left || area.bottom <= area.top) return nullptr;
        if (mode.Width != static_cast<UINT>(area.right - area.left) || mode.Height != static_cast<UINT>(area.bottom - area.top)) return nullptr;
        return description.OutputWindow;
    }

    HWND CoverableWindow(IDXGISwapChain* swapChain, const DXGI_MODE_DESC* size) {
        DXGI_SWAP_CHAIN_DESC description{};
        if (FAILED(swapChain->GetDesc(&description))) return nullptr;
        return CoverableDescription(description, size);
    }

    // Launching with Fullscreen=True saved in ChaosSystemSettings.ini passes
    // Windowed=FALSE straight into CreateSwapChain before the first Present.
    // Rewriting a coverable swap chain to windowed here keeps it out of
    // exclusive fullscreen from frame zero, and defers fitting the window to
    // the game thread in Update().
    HRESULT STDMETHODCALLTYPE CreateSwapChain(IDXGIFactory* factory, IUnknown* device, DXGI_SWAP_CHAIN_DESC* description, IDXGISwapChain** swapChain) {
        if (description && !description->Windowed && description->BufferCount >= 2) {
            if (const HWND window = CoverableDescription(*description, nullptr)) {
                DXGI_SWAP_CHAIN_DESC windowed = *description;
                windowed.Windowed = TRUE;
                const HRESULT result = g_createSwapChain(factory, device, &windowed, swapChain);
                DebugLog::Print("instant alt-tab: CreateSwapChain windowed=%ux%u swapEffect=%d result=0x%08lX", windowed.BufferDesc.Width, windowed.BufferDesc.Height, static_cast<int>(windowed.SwapEffect), static_cast<unsigned long>(result));
                if (SUCCEEDED(result)) {
                    g_coveredWindow.store(window, std::memory_order_relaxed);
                    g_fitPending.store(true, std::memory_order_release);
                    return result;
                }
            }
        }
        if (description && description->BufferCount >= 2 && description->OutputWindow && description->OutputWindow == g_coveredWindow.load(std::memory_order_relaxed)) {
            g_coveredWindow.store(nullptr, std::memory_order_relaxed);
            g_fitPending.store(false, std::memory_order_relaxed);
        }
        return g_createSwapChain(factory, device, description, swapChain);
    }

    HRESULT STDMETHODCALLTYPE SetFullscreenState(IDXGISwapChain* swapChain, BOOL fullscreen, IDXGIOutput* target) {
        if (fullscreen) {
            if (const HWND window = CoverableWindow(swapChain, nullptr)) {
                g_coveredWindow.store(window, std::memory_order_relaxed);
                g_fitPending.store(true, std::memory_order_release);
                return S_OK;
            }
        }
        g_coveredWindow.store(nullptr, std::memory_order_relaxed);
        g_fitPending.store(false, std::memory_order_relaxed);
        return g_setFullscreenState(swapChain, fullscreen, target);
    }

    // Paladins resizes the target only on its way into fullscreen or in it,
    // so a target the size of the monitor is already the covered window.
    HRESULT STDMETHODCALLTYPE ResizeTarget(IDXGISwapChain* swapChain, const DXGI_MODE_DESC* mode) {
        if (!mode) return g_resizeTarget(swapChain, mode);
        if (CoverableWindow(swapChain, mode)) return S_OK;
        // Any other size changes the display mode, which takes exclusive mode.
        if (g_coveredWindow.exchange(nullptr, std::memory_order_relaxed)) {
            g_fitPending.store(false, std::memory_order_relaxed);
            g_setFullscreenState(swapChain, TRUE, nullptr);
        }
        return g_resizeTarget(swapChain, mode);
    }

    void InstallCreateSwapChain() {
        ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return;
        g_createSwapChain = reinterpret_cast<CreateSwapChainFn>((*reinterpret_cast<void***>(factory.Get()))[kCreateSwapChainSlot]);
        DetourTransaction transaction("Performance instant alt-tab swap chain", DetourTransaction::Threads::All);
        transaction.Attach(&g_createSwapChain, CreateSwapChain);
        const bool attached = transaction.Commit();
        DebugLog::Print("instant alt-tab: CreateSwapChain hook attached=%d", attached ? 1 : 0);
    }

    // The overlay owner detours SetFullscreenState too; this detour runs in
    // front of it, and the calls it passes on still reach the owner's.
    void Install(IDXGISwapChain* swapChain) {
        void** const vtable = *reinterpret_cast<void***>(swapChain);
        g_setFullscreenState = reinterpret_cast<SetFullscreenStateFn>(vtable[kSetFullscreenStateSlot]);
        g_resizeTarget = reinterpret_cast<ResizeTargetFn>(vtable[kResizeTargetSlot]);
        DetourTransaction transaction("Performance instant alt-tab");
        transaction.Attach(&g_setFullscreenState, SetFullscreenState);
        transaction.Attach(&g_resizeTarget, ResizeTarget);
        const bool attached = transaction.Commit();
        DebugLog::Print("instant alt-tab: hooks attached=%d", attached ? 1 : 0);
    }
} // namespace

namespace InstantAltTab {
    void Prepare() {
        if (!g_createHookAttempted.exchange(true)) InstallCreateSwapChain();
    }

    void OnPresent(const ProductPresentFrame& frame) {
        if (g_installAttempted || !frame.swapChain) return;
        g_installAttempted = true;
        Install(frame.swapChain);
    }

    void Update() {
        if (!g_fitPending.load(std::memory_order_relaxed) || !g_fitPending.exchange(false, std::memory_order_acquire)) return;
        const HWND window = g_coveredWindow.load(std::memory_order_relaxed);
        if (!window) return;
        MONITORINFO monitor{sizeof(monitor)};
        if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor)) return;
        const LONG_PTR style = GetWindowLongPtrW(window, GWL_STYLE);
        SetWindowLongPtrW(window, GWL_STYLE, (style & ~static_cast<LONG_PTR>(WS_OVERLAPPEDWINDOW)) | WS_POPUP);
        // Not topmost, so the window the player switches to comes in front.
        const RECT& area = monitor.rcMonitor;
        const BOOL fitted = SetWindowPos(window, HWND_NOTOPMOST, area.left, area.top, area.right - area.left, area.bottom - area.top, SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        DebugLog::Print("instant alt-tab: borderless fullscreen %ldx%ld at %ld,%ld fitted=%d", area.right - area.left, area.bottom - area.top, area.left, area.top, fitted ? 1 : 0);
    }
} // namespace InstantAltTab
