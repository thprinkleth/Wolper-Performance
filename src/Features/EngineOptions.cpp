#include "EngineOptions.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <intrin.h>
#include <windows.h>

#include "src/Hooks/DetourTransaction.h"
#include "src/Platform/ModuleScanner.h"

namespace {
    using PerformanceProduct::EngineSwitch;
    using PerformanceProduct::FastEvents;

    struct Image {
        BYTE* base = nullptr;
        std::size_t size = 0;
    };

    Image GameImage() {
        auto* base = reinterpret_cast<BYTE*>(GetModuleHandleW(L"Paladins.exe"));
        if (!base) return {};
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
        return {base, nt->OptionalHeader.SizeOfImage};
    }

    template<class T>
    T* RipTarget(BYTE* instruction, const std::size_t length) {
        return reinterpret_cast<T*>(instruction + length + *reinterpret_cast<const std::int32_t*>(instruction + length - 4));
    }

    std::atomic<DWORD> g_gameThread{0};

    // ==================== Parallel actor tick ====================
    // The engine parses -ASYNCTICK= into this flag and reads it every frame.
    // A tick task must finish under the value it started with, so changes are
    // applied only at the game thread's message pump, after the world tick has
    // waited for all of its tasks.
    std::atomic<volatile LONG*> g_asyncTick{nullptr};
    std::atomic<LONG> g_launchAsyncTick{1};
    std::atomic<int> g_requestedAsyncTick{-1};

    using PeekMessageW_t = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT, UINT);
    PeekMessageW_t g_originalPeekMessageW = ::PeekMessageW;
    bool g_pumpHooked = false;

    volatile LONG* FindAsyncTickFlag(const Image& image) {
        static constexpr wchar_t kSwitch[] = L"ASYNCTICK=";
        const auto* switchBytes = reinterpret_cast<const BYTE*>(kSwitch);
        BYTE* const end = image.base + image.size;
        BYTE* text = std::search(image.base, end, switchBytes, switchBytes + sizeof(kSwitch));
        if (text == end) return nullptr;
        // lea rdx, [rip+ASYNCTICK=] ... mov dword ptr [rip+flag], eax
        for (BYTE* at = image.base; at + 0x40 < end; ++at) {
            if (at[0] != 0x48 || at[1] != 0x8D || at[2] != 0x15 || RipTarget<BYTE>(at, 7) != text) continue;
            for (BYTE* store = at + 7; store < at + 0x40; ++store) {
                if (store[0] == 0x89 && store[1] == 0x05) return RipTarget<volatile LONG>(store, 6);
            }
        }
        return nullptr;
    }

    BOOL WINAPI HookedPeekMessageW(const LPMSG message, const HWND window, const UINT filterMin, const UINT filterMax, const UINT removeFlags) {
        if (g_requestedAsyncTick.load(std::memory_order_relaxed) >= 0 && GetCurrentThreadId() == g_gameThread.load(std::memory_order_relaxed)) {
            const int requested = g_requestedAsyncTick.exchange(-1, std::memory_order_acq_rel);
            if (requested >= 0) InterlockedExchange(g_asyncTick.load(std::memory_order_acquire), requested);
        }
        return g_originalPeekMessageW(message, window, filterMin, filterMax, removeFlags);
    }

    bool HookPump() {
        if (g_pumpHooked) return true;
        DetourTransaction transaction("Performance async tick pump");
        transaction.Attach(&g_originalPeekMessageW, HookedPeekMessageW);
        g_pumpHooked = transaction.Commit();
        return g_pumpHooked;
    }

    LONG SwitchValue(const EngineSwitch setting, const LONG gameDefault) {
        return setting == EngineSwitch::On ? 1 : setting == EngineSwitch::Off ? 0 : gameDefault;
    }

    void ApplyAsyncTick(const EngineSwitch setting) {
        volatile LONG* flag = g_asyncTick.load(std::memory_order_acquire);
        if (!flag) return;
        const LONG desired = SwitchValue(setting, g_launchAsyncTick.load(std::memory_order_relaxed));
        if (*flag != desired && HookPump()) g_requestedAsyncTick.store(desired, std::memory_order_release);
    }

    // ==================== Fast engine events ====================
    // FEventWin is {vtable, HANDLE}; Trigger and Wait are one-line kernel calls.
    // The replacements keep the kernel event as the only state, so manual- and
    // auto-reset semantics are unchanged. Wait spins before blocking: a short
    // worker task then hands back without a sleep and wake-up, and its
    // SetEvent finds no blocked waiter to wake. Pulse, Lock, and Unlock are left
    // alone because a spinning waiter is not blocked and would miss a pulse.
    //
    // A thread spins for the awake time while its waits keep ending within
    // it, so the workers the game hands a task every frame never sleep between
    // frames. A wait that outlasts it drops that thread back to the short spin
    // until work arrives quickly again.
    struct EngineEvent {
        void** vtable;
        HANDLE handle;
    };
    constexpr int kTriggerSlot = 2;
    constexpr int kResetSlot = 3;
    constexpr int kWaitSlot = 5;
    constexpr LONGLONG kSpinMicroseconds = 40;
    constexpr LONGLONG kPollMicroseconds = 8;
    constexpr LONGLONG kSlowestPollMicroseconds = 128;

    std::atomic<void**> g_eventVtable{nullptr};
    void* g_originalTrigger = nullptr;
    void* g_originalWait = nullptr;
    LONGLONG g_ticksPerSecond = 0;
    LONGLONG g_spinTicks = 0;
    LONGLONG g_pollTicks = 0;
    LONGLONG g_slowestPollTicks = 0;
    LONGLONG g_ticksPerMillisecond = 1;
    std::atomic<LONGLONG> g_awakeTicks{0};
    // Whether this thread's last wait ended within the awake time.
    thread_local bool t_awake = true;
    bool g_fastEventsApplied = false;
    // Otherwise only the game thread spins; workers waiting for new work sleep.
    std::atomic<bool> g_spinAllThreads{false};
    // Trigger counts per handle bucket, so spinning reads memory instead of
    // making a syscall. Collisions only cause an extra check.
    std::atomic<std::uint32_t> g_triggerHints[4096];

    std::atomic<std::uint32_t>& TriggerHint(const HANDLE handle) {
        return g_triggerHints[(reinterpret_cast<std::uintptr_t>(handle) >> 2) & 4095];
    }

    LONGLONG Ticks() {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        return now.QuadPart;
    }

    void FastTrigger(EngineEvent* event) {
        SetEvent(event->handle);
        TriggerHint(event->handle).fetch_add(1, std::memory_order_release);
    }

    int FastWait(EngineEvent* event, const DWORD milliseconds) {
        const HANDLE handle = event->handle;
        if (!g_spinAllThreads.load(std::memory_order_relaxed) && GetCurrentThreadId() != g_gameThread.load(std::memory_order_relaxed)) return WaitForSingleObject(handle, milliseconds) == WAIT_OBJECT_0;
        auto& hint = TriggerHint(handle);
        std::uint32_t seen = hint.load(std::memory_order_acquire);
        if (WaitForSingleObject(handle, 0) == WAIT_OBJECT_0) return TRUE;
        if (milliseconds == 0) return FALSE;

        const LONGLONG start = Ticks();
        const LONGLONG awakeTicks = g_awakeTicks.load(std::memory_order_relaxed);
        LONGLONG spinEnd = start + (t_awake ? (std::max)(awakeTicks, g_spinTicks) : g_spinTicks);
        if (milliseconds != INFINITE) spinEnd = (std::min)(spinEnd, start + LONGLONG(milliseconds) * g_ticksPerMillisecond);
        LONGLONG pollTicks = g_pollTicks;
        LONGLONG nextPoll = start + pollTicks;
        for (LONGLONG now = Ticks(); now < spinEnd; now = Ticks()) {
            for (int pause = 0; pause < 16; ++pause)
                _mm_pause();
            const std::uint32_t current = hint.load(std::memory_order_acquire);
            if (current == seen && now < nextPoll) continue;
            // An unhinted poll only catches an event set without our Trigger,
            // so a long spin makes them rarer.
            if (current == seen) pollTicks = (std::min)(pollTicks * 2, g_slowestPollTicks);
            seen = current;
            nextPoll = now + pollTicks;
            if (WaitForSingleObject(handle, 0) != WAIT_OBJECT_0) continue;
            t_awake = true;
            return TRUE;
        }

        DWORD remaining = INFINITE;
        if (milliseconds != INFINITE) {
            const LONGLONG elapsed = (Ticks() - start) / g_ticksPerMillisecond;
            remaining = elapsed >= LONGLONG(milliseconds) ? 0 : milliseconds - DWORD(elapsed);
        }
        const bool signaled = WaitForSingleObject(handle, remaining) == WAIT_OBJECT_0;
        t_awake = signaled && Ticks() - start < awakeTicks;
        return signaled;
    }

    // mov rcx, [rcx+8]; jmp [rip+import]
    bool JumpsThroughImport(const void* function, const char* name) {
        const auto* bytes = static_cast<const BYTE*>(function);
        static constexpr BYTE kStub[]{0x48, 0x8B, 0x49, 0x08, 0x48, 0xFF, 0x25};
        if (std::memcmp(bytes, kStub, sizeof(kStub)) != 0) return false;
        const auto* import = reinterpret_cast<void* const*>(bytes + 11 + *reinterpret_cast<const std::int32_t*>(bytes + 7));
        return *import == reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), name));
    }

    void** FindEventVtable(const Image& image) {
        const BYTE* wait = ModuleScanner::FindPattern("48 83 EC 28 48 8B 49 08 FF 15 ? ? ? ? 33 C9 85 C0 0F 94 C1 8B C1 48 83 C4 28 C3", L"Paladins.exe");
        if (!wait) return nullptr;
        for (auto** slot = reinterpret_cast<void**>(image.base); slot + 1 <= reinterpret_cast<void**>(image.base + image.size); ++slot) {
            if (*slot != wait) continue;
            void** vtable = slot - kWaitSlot;
            if (reinterpret_cast<BYTE*>(vtable) >= image.base && JumpsThroughImport(vtable[kTriggerSlot], "SetEvent") && JumpsThroughImport(vtable[kResetSlot], "ResetEvent")) return vtable;
        }
        return nullptr;
    }

    bool WriteEventSlots(void* trigger, void* wait) {
        void** vtable = g_eventVtable.load(std::memory_order_acquire);
        DWORD protection = 0;
        if (!VirtualProtect(&vtable[kTriggerSlot], sizeof(void*) * (kWaitSlot - kTriggerSlot + 1), PAGE_READWRITE, &protection)) return false;
        InterlockedExchangePointer(&vtable[kWaitSlot], wait);
        InterlockedExchangePointer(&vtable[kTriggerSlot], trigger);
        VirtualProtect(&vtable[kTriggerSlot], sizeof(void*) * (kWaitSlot - kTriggerSlot + 1), protection, &protection);
        return true;
    }

    void ApplyFastEvents(const FastEvents mode, const int awakeMicroseconds) {
        g_spinAllThreads.store(mode == FastEvents::AllThreads, std::memory_order_relaxed);
        g_awakeTicks.store(g_ticksPerSecond * awakeMicroseconds / 1000000, std::memory_order_relaxed);
        const bool desired = mode != FastEvents::Off;
        if (desired == g_fastEventsApplied || !g_eventVtable.load(std::memory_order_acquire)) return;
        if (WriteEventSlots(desired ? reinterpret_cast<void*>(FastTrigger) : g_originalTrigger, desired ? reinterpret_cast<void*>(FastWait) : g_originalWait)) g_fastEventsApplied = desired;
    }

    // ==================== Lookup ====================
    std::atomic<bool> g_lookupRequested{false};
    std::atomic<bool> g_lookupDone{false};

    void Lookup() {
        const Image image = GameImage();
        if (!image.base) {
            g_lookupDone.store(true, std::memory_order_release);
            return;
        }
        if (volatile LONG* flag = FindAsyncTickFlag(image)) {
            g_launchAsyncTick.store(*flag, std::memory_order_relaxed);
            g_asyncTick.store(flag, std::memory_order_release);
        }
        if (void** vtable = FindEventVtable(image)) {
            LARGE_INTEGER frequency;
            QueryPerformanceFrequency(&frequency);
            g_ticksPerSecond = frequency.QuadPart;
            g_ticksPerMillisecond = (std::max)(LONGLONG(1), frequency.QuadPart / 1000);
            g_spinTicks = frequency.QuadPart * kSpinMicroseconds / 1000000;
            g_pollTicks = frequency.QuadPart * kPollMicroseconds / 1000000;
            g_slowestPollTicks = frequency.QuadPart * kSlowestPollMicroseconds / 1000000;
            g_originalTrigger = vtable[kTriggerSlot];
            g_originalWait = vtable[kWaitSlot];
            g_eventVtable.store(vtable, std::memory_order_release);
        }
        g_lookupDone.store(true, std::memory_order_release);
    }
} // namespace

namespace EngineOptions {
    void Update(const EngineSwitch asyncTick, const FastEvents fastEvents, const int awakeMicroseconds) {
        g_gameThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
        const bool needed = asyncTick != EngineSwitch::GameDefault || fastEvents != FastEvents::Off;
        if (!g_lookupDone.load(std::memory_order_relaxed) && (g_lookupRequested.load(std::memory_order_acquire) || needed)) Lookup();
        if (!g_lookupDone.load(std::memory_order_relaxed)) return;
        ApplyAsyncTick(asyncTick);
        ApplyFastEvents(fastEvents, awakeMicroseconds);
    }

    void RequestLookup() {
        g_lookupRequested.store(true, std::memory_order_release);
    }

    bool LookupDone() {
        return g_lookupDone.load(std::memory_order_acquire);
    }

    bool HasAsyncTick() {
        return g_asyncTick.load(std::memory_order_acquire) != nullptr;
    }

    bool AsyncTickByDefault() {
        return g_launchAsyncTick.load(std::memory_order_relaxed) != 0;
    }

    bool HasFastEvents() {
        return g_eventVtable.load(std::memory_order_acquire) != nullptr;
    }
} // namespace EngineOptions
