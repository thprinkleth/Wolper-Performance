#include "ControllerPolling.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <intrin.h>
#include <windows.h>

#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>
#include <wrl/client.h>

#include "src/Hooks/DetourTransaction.h"
#include "src/Platform/ModuleScanner.h"

#pragma intrinsic(_ReturnAddress)

namespace {
    using ControllerPolling::Status;

    // Every frame, for each controller it opened through DirectInput,
    // FWindowsViewport::ProcessInput (0x140d084e0) runs Unacquire,
    // SetCooperativeLevel(GetForegroundWindow(), NONEXCLUSIVE | BACKGROUND),
    // Acquire, Poll, and GetDeviceState. Releasing and acquiring a device
    // cancels and restarts its reads in the input stack every frame. The
    // hooks below only act on calls from these three sites.
    constexpr char kSequencePattern[] = "48 8B 01 FF 50 40 48 8B 1E 48 8B 3B FF 15 ? ? ? ? 48 8B D0 41 B8 06 00 00 00 48 8B CB FF 57 68 48 8B 0E 48 8B 01 FF 50 38 85 C0 0F 88 ? ? ? ? 48 8B 0E 48 8B 01 FF 90 C8 00 00 00 85 C0 0F 88";
    constexpr std::size_t kUnacquireReturn = 0x06;
    constexpr std::size_t kCooperativeLevelReturn = 0x21;
    constexpr std::size_t kAcquireReturn = 0x2A;

    // IDirectInputDevice8W vtable slots.
    constexpr std::size_t kAcquireSlot = 7;
    constexpr std::size_t kUnacquireSlot = 8;
    constexpr std::size_t kCooperativeLevelSlot = 13;

    // A kept device still goes through the game's full sequence this often,
    // so one that lost its acquisition (unplugged, or taken by another
    // program) works again within this time.
    constexpr ULONGLONG kRefreshMs = 250;

    using DeviceCall = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8W*);
    using CooperativeLevelCall = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8W*, HWND, DWORD);

    DeviceCall g_originalAcquire = nullptr;
    DeviceCall g_originalUnacquire = nullptr;
    CooperativeLevelCall g_originalCooperativeLevel = nullptr;
    const void* g_unacquireReturn = nullptr;
    const void* g_cooperativeLevelReturn = nullptr;
    const void* g_acquireReturn = nullptr;
    std::atomic<bool> g_enabled{false};
    std::atomic<Status> g_status{Status::Off};
    std::atomic<int> g_keptCount{0};

    // Game thread: the hooks only act on calls from ProcessInput.
    struct Kept {
        IDirectInputDevice8W* device;
        HWND window;
        ULONGLONG acquiredAt;
    };
    std::array<Kept, 16> g_kept{};
    // The device whose release this frame was skipped, until its Acquire.
    IDirectInputDevice8W* g_skipped = nullptr;
    // The window the game last set for a device it is about to acquire.
    IDirectInputDevice8W* g_cooperativeDevice = nullptr;
    HWND g_cooperativeWindow = nullptr;
    bool g_installAttempted = false;
    bool g_installed = false;

    Kept* Find(const IDirectInputDevice8W* device) {
        for (Kept& kept : g_kept) {
            if (kept.device == device) return &kept;
        }
        return nullptr;
    }

    void Forget(const IDirectInputDevice8W* device) {
        if (Kept* kept = Find(device)) *kept = {};
    }

    void Remember(IDirectInputDevice8W* device, const HWND window) {
        Kept* slot = Find(device);
        if (!slot) slot = Find(nullptr);
        if (slot) *slot = {device, window, GetTickCount64()};
    }

    HRESULT STDMETHODCALLTYPE KeptUnacquire(IDirectInputDevice8W* device) {
        if (_ReturnAddress() == g_unacquireReturn && g_enabled.load(std::memory_order_relaxed)) {
            const Kept* kept = Find(device);
            if (kept && GetTickCount64() - kept->acquiredAt < kRefreshMs) {
                g_skipped = device;
                return DI_OK;
            }
            Forget(device);
        }
        return g_originalUnacquire(device);
    }

    HRESULT STDMETHODCALLTYPE KeptCooperativeLevel(IDirectInputDevice8W* device, const HWND window, const DWORD flags) {
        if (_ReturnAddress() != g_cooperativeLevelReturn) return g_originalCooperativeLevel(device, window, flags);
        if (device == g_skipped) {
            const Kept* kept = Find(device);
            if (kept && kept->window == window) return DI_OK;
            // A new foreground window: the device needs its real release.
            g_skipped = nullptr;
            Forget(device);
            g_originalUnacquire(device);
        }
        g_cooperativeDevice = device;
        g_cooperativeWindow = window;
        return g_originalCooperativeLevel(device, window, flags);
    }

    HRESULT STDMETHODCALLTYPE KeptAcquire(IDirectInputDevice8W* device) {
        if (_ReturnAddress() != g_acquireReturn) return g_originalAcquire(device);
        if (device == g_skipped) {
            g_skipped = nullptr;
            return DI_NOEFFECT;
        }
        const HRESULT result = g_originalAcquire(device);
        if (SUCCEEDED(result) && device == g_cooperativeDevice && g_enabled.load(std::memory_order_relaxed)) Remember(device, g_cooperativeWindow);
        return result;
    }

    bool Install() {
        const BYTE* sequence = ModuleScanner::FindPattern(kSequencePattern, L"Paladins.exe");
        if (!sequence) return false;
        // Every DirectInput device shares one set of methods, so a mouse
        // created here leads to the ones the game's controllers use.
        Microsoft::WRL::ComPtr<IDirectInput8W> directInput;
        Microsoft::WRL::ComPtr<IDirectInputDevice8W> mouse;
        if (FAILED(DirectInput8Create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8W, reinterpret_cast<void**>(directInput.GetAddressOf()), nullptr))) return false;
        if (FAILED(directInput->CreateDevice(GUID_SysMouse, mouse.GetAddressOf(), nullptr))) return false;
        void** const vtable = *reinterpret_cast<void***>(mouse.Get());
        g_originalAcquire = reinterpret_cast<DeviceCall>(vtable[kAcquireSlot]);
        g_originalUnacquire = reinterpret_cast<DeviceCall>(vtable[kUnacquireSlot]);
        g_originalCooperativeLevel = reinterpret_cast<CooperativeLevelCall>(vtable[kCooperativeLevelSlot]);
        g_unacquireReturn = sequence + kUnacquireReturn;
        g_cooperativeLevelReturn = sequence + kCooperativeLevelReturn;
        g_acquireReturn = sequence + kAcquireReturn;

        DetourTransaction transaction("Performance controller polling", DetourTransaction::Threads::All);
        transaction.Attach(&g_originalAcquire, KeptAcquire, "Acquire");
        transaction.Attach(&g_originalUnacquire, KeptUnacquire, "Unacquire");
        transaction.Attach(&g_originalCooperativeLevel, KeptCooperativeLevel, "SetCooperativeLevel");
        return transaction.Commit();
    }

    int CountKept() {
        int count = 0;
        for (const Kept& kept : g_kept)
            count += kept.device != nullptr;
        return count;
    }
} // namespace

namespace ControllerPolling {
    void Update(const bool enabled) {
        if (enabled && !g_installAttempted) {
            g_installAttempted = true;
            g_installed = Install();
        }
        const bool active = enabled && g_installed;
        // Turning it off lets each kept device's next frame run the game's
        // full sequence, which releases it as the game expects.
        if (!active && g_enabled.load(std::memory_order_relaxed)) g_kept = {};
        g_enabled.store(active, std::memory_order_relaxed);
        g_keptCount.store(active ? CountKept() : 0, std::memory_order_relaxed);
        g_status.store(!enabled ? Status::Off : active ? Status::Active : Status::Unsupported, std::memory_order_relaxed);
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_relaxed);
    }

    int KeptControllers() {
        return g_keptCount.load(std::memory_order_relaxed);
    }
} // namespace ControllerPolling
