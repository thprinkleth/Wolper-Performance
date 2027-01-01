#include "TypingPopups.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <windows.h>

#include "Proton.h"
#include "src/Platform/ModuleScanner.h"

namespace {
    using TypingPopups::Status;

    // For every message it takes from the queue, the game's message loop
    // (0x140200c10) runs ShowOwnedPopups(ImmGetDefaultIMEWnd(msg.hwnd), FALSE)
    // to hide the pop-ups of Asian-language keyboards. ShowOwnedPopups walks
    // every top-level window under the window manager's lock, which the mouse
    // input thread also needs; a match capture showed 1.2% of the game thread
    // there, mostly for mouse movements.
    //
    // The call pair becomes a call to HideTypingPopups with the message, which
    // keeps the game's call for keyboard and IME messages and otherwise makes
    // it at most every 100 ms. Only the game thread runs the loop, and Update
    // runs on it outside the loop, so the bytes never change under a running
    // instruction.
    //
    //   mov rcx, [rsp+30h]             lea rcx, [rsp+30h]
    //   call ImmGetDefaultIMEWnd stub  mov rax, HideTypingPopups
    //   xor edx, edx                   call rax
    //   mov rcx, rax                   nop dword ptr [rax]
    //   call [ShowOwnedPopups]
    constexpr char kCallPattern[] = "48 8B 4C 24 30 E8 ? ? ? ? 33 D2 48 8B C8 FF 15 ? ? ? ?";
    constexpr std::size_t kCallSize = 21;
    constexpr std::size_t kImeCallOffset = 5;
    constexpr std::size_t kShowCallOffset = 15;
    constexpr ULONGLONG kCheckIntervalMs = 100;

    using DefaultImeWindowFn = HWND(WINAPI*)(HWND);
    using ShowOwnedPopupsFn = BOOL(WINAPI*)(HWND, BOOL);

    // Game thread.
    bool g_lookupDone = false;
    BYTE* g_site = nullptr;
    BYTE g_original[kCallSize]{};
    bool g_patched = false;
    DefaultImeWindowFn g_defaultImeWindow = nullptr;
    ShowOwnedPopupsFn g_showOwnedPopups = nullptr;
    HWND g_lastWindow = nullptr;
    ULONGLONG g_lastCheck = 0;
    std::atomic<Status> g_status{Status::Off};

    bool AffectsTypingPopups(const UINT message) {
        // Under Wine/Proton every ShowOwnedPopups call makes a synchronous
        // wineserver NtUserBuildHwndList RPC (~50 us). Keep IME and language
        // switches immediate while throttling plain gameplay keystrokes.
        if (!Proton::Active() && message >= WM_KEYFIRST && message <= WM_KEYLAST) return true;
        return (message >= WM_IME_STARTCOMPOSITION && message <= WM_IME_KEYLAST) || (message >= WM_IME_SETCONTEXT && message <= WM_IME_KEYUP) || message == WM_INPUTLANGCHANGE;
    }

    void HideTypingPopups(const MSG* message) {
        const ULONGLONG now = GetTickCount64();
        if (!AffectsTypingPopups(message->message) && message->hwnd == g_lastWindow && now - g_lastCheck < kCheckIntervalMs) return;
        g_lastWindow = message->hwnd;
        g_lastCheck = now;
        g_showOwnedPopups(g_defaultImeWindow(message->hwnd), FALSE);
    }

    template<class T>
    T Target(const BYTE* instruction, const std::size_t length) {
        return reinterpret_cast<T>(instruction + length + *reinterpret_cast<const std::int32_t*>(instruction + length - 4));
    }

    // The call goes to a `jmp [import]` stub.
    void* ImportBehindStub(const BYTE* stub) {
        if (stub[0] != 0xFF || stub[1] != 0x25) return nullptr;
        return *Target<void* const*>(stub, 6);
    }

    void* Export(const wchar_t* module, const char* name) {
        const HMODULE handle = GetModuleHandleW(module);
        return handle ? reinterpret_cast<void*>(GetProcAddress(handle, name)) : nullptr;
    }

    bool Lookup() {
        BYTE* site = ModuleScanner::FindPattern(kCallPattern, L"Paladins.exe");
        if (!site) return false;
        void* defaultImeWindow = ImportBehindStub(Target<const BYTE*>(site + kImeCallOffset, 5));
        void* showOwnedPopups = *Target<void* const*>(site + kShowCallOffset, 6);
        if (!defaultImeWindow || defaultImeWindow != Export(L"imm32.dll", "ImmGetDefaultIMEWnd") || showOwnedPopups != Export(L"user32.dll", "ShowOwnedPopups")) return false;
        g_defaultImeWindow = reinterpret_cast<DefaultImeWindowFn>(defaultImeWindow);
        g_showOwnedPopups = reinterpret_cast<ShowOwnedPopupsFn>(showOwnedPopups);
        std::memcpy(g_original, site, kCallSize);
        g_site = site;
        return true;
    }

    bool Write(const BYTE* bytes) {
        DWORD protection = 0;
        if (!VirtualProtect(g_site, kCallSize, PAGE_EXECUTE_READWRITE, &protection)) return false;
        std::memcpy(g_site, bytes, kCallSize);
        VirtualProtect(g_site, kCallSize, protection, &protection);
        FlushInstructionCache(GetCurrentProcess(), g_site, kCallSize);
        return true;
    }

    bool Patch(const bool enabled) {
        if (!enabled) return Write(g_original);
        BYTE call[kCallSize] = {0x48, 0x8D, 0x4C, 0x24, 0x30, 0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xD0, 0x0F, 0x1F, 0x40, 0x00};
        const auto target = reinterpret_cast<std::uintptr_t>(&HideTypingPopups);
        std::memcpy(call + 7, &target, sizeof(target));
        g_lastWindow = nullptr;
        return Write(call);
    }
} // namespace

namespace TypingPopups {
    void Update(const bool enabled) {
        if (enabled && !g_lookupDone) {
            g_lookupDone = true;
            Lookup();
        }
        if (enabled && !g_site) {
            g_status.store(Status::Unsupported, std::memory_order_relaxed);
            return;
        }
        if (enabled != g_patched && g_site && Patch(enabled)) g_patched = enabled;
        g_status.store(g_patched ? Status::Active : Status::Off, std::memory_order_relaxed);
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_relaxed);
    }
} // namespace TypingPopups
