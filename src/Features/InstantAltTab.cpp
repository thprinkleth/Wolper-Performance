#include "InstantAltTab.h"

#include <atomic>
#include <cstddef>
#include <dxgi.h>
#include <windows.h>

#include "src/Hooks/DetourTransaction.h"
#include "src/Platform/DebugLog.h"

namespace {
    using SetFullscreenStateFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, BOOL, IDXGIOutput*);
    using ResizeTargetFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, const DXGI_MODE_DESC*);

    // IDXGISwapChain slots, after IUnknown's three, IDXGIObject's four,
    // GetDevice, Present, and GetBuffer.
    constexpr std::size_t kSetFullscreenStateSlot = 10;
    constexpr std::size_t kResizeTargetSlot = 14;

    // Render thread only.
    bool g_installAttempted = false;
    SetFullscreenStateFn g_setFullscreenState = nullptr;
    ResizeTargetFn g_resizeTarget = nullptr;
    // The window shown as borderless fullscreen in place of exclusive mode,
    // and whether it still has to be fitted to its monitor.
    std::atomic<HWND> g_coveredWindow{nullptr};
    std::atomic<bool> g_fitPending{false};

    // The swap chain's window if `size` (its buffers' when null) matches the
    // window's monitor. Only flip swap chains: the desktop composes a windowed
    // blit swap chain, a frame later than exclusive fullscreen.
    HWND CoverableWindow(IDXGISwapChain* swapChain, const DXGI_MODE_DESC* size) {
        DXGI_SWAP_CHAIN_DESC description{};
        if (FAILED(swapChain->GetDesc(&description))) return nullptr;
        if (description.SwapEffect != DXGI_SWAP_EFFECT_FLIP_DISCARD && description.SwapEffect != DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL) return nullptr;
        MONITORINFO monitor{sizeof(monitor)};
        if (!GetMonitorInfoW(MonitorFromWindow(description.OutputWindow, MONITOR_DEFAULTTONEAREST), &monitor)) return nullptr;
        const DXGI_MODE_DESC& mode = size ? *size : description.BufferDesc;
        const RECT& area = monitor.rcMonitor;
        if (mode.Width != static_cast<UINT>(area.right - area.left) || mode.Height != static_cast<UINT>(area.bottom - area.top)) return nullptr;
        return description.OutputWindow;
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
        return g_setFullscreenState(swapChain, fullscreen, target);
    }

    // Paladins resizes the target only on its way into fullscreen or in it,
    // so a target the size of the monitor is already the covered window.
    HRESULT STDMETHODCALLTYPE ResizeTarget(IDXGISwapChain* swapChain, const DXGI_MODE_DESC* mode) {
        if (!mode) return g_resizeTarget(swapChain, mode);
        if (CoverableWindow(swapChain, mode)) return S_OK;
        // Any other size changes the display mode, which takes exclusive mode.
        if (g_coveredWindow.exchange(nullptr, std::memory_order_relaxed)) g_setFullscreenState(swapChain, TRUE, nullptr);
        return g_resizeTarget(swapChain, mode);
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
