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
    // What the vtable's trigger and wait slots hold now.
    void* g_appliedTrigger = nullptr;
    void* g_appliedWait = nullptr;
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

    // ==================== Render command hand-off ====================
    // The game thread hands the render thread its work through a ring buffer
    // and signals the buffer's event after every command; the render thread
    // sleeps on that event whenever the buffer runs empty, so most signals
    // wake a thread that has to fall asleep again a moment later. With the
    // hand-off on, the render thread watches the buffer's write pointer for
    // a moment before it sleeps, and the game thread signals only while the
    // render thread may be asleep. Each side orders its own write before it
    // reads the other's, so one of them always sees the other, and the
    // engine's own 16 ms limit on the sleep stays in place.
    constexpr std::size_t kBufferWritePointer = 0x10;
    constexpr std::size_t kBufferAlignment = 0x24;
    constexpr std::size_t kBufferEvent = 0x28;
    // Watching ten times as long gained nothing more at 1,500 FPS and kept
    // the render thread busy under a frame rate limit.
    constexpr LONGLONG kWatchMicroseconds = 50;

    using WaitForRead_t = void (*)(BYTE*, BYTE**, std::uint32_t, DWORD);
    WaitForRead_t g_originalWaitForRead = nullptr;
    // Both are set before the hook is attached, then only read.
    BYTE* g_commandBuffer = nullptr;
    LONGLONG g_watchTicks = 0;
    bool g_handOffHooked = false;
    std::atomic<bool> g_handOff{false};
    // Starts set: the render thread can be inside the engine's own wait when
    // the hook is attached. On a line of its own, since the game thread
    // reads it for every command.
    alignas(64) std::atomic<bool> g_renderMayBlock{true};

    BYTE* WritePointer(const BYTE* buffer) {
        return *reinterpret_cast<BYTE* const volatile*>(buffer + kBufferWritePointer);
    }

    EngineEvent* CommandEvent() {
        return *reinterpret_cast<EngineEvent* const volatile*>(g_commandBuffer + kBufferEvent);
    }

    void WatchedWaitForRead(BYTE* buffer, BYTE** readPointer, const std::uint32_t size, const DWORD milliseconds) {
        const EngineEvent* event = buffer == g_commandBuffer && g_handOff.load(std::memory_order_relaxed) ? CommandEvent() : nullptr;
        if (!event || event->vtable != g_eventVtable.load(std::memory_order_relaxed)) {
            // The engine's wait compares the pointers again after this store.
            if (buffer == g_commandBuffer && !g_renderMayBlock.load(std::memory_order_relaxed)) g_renderMayBlock.store(true, std::memory_order_seq_cst);
            g_originalWaitForRead(buffer, readPointer, size, milliseconds);
            return;
        }
        if (g_renderMayBlock.load(std::memory_order_relaxed)) g_renderMayBlock.store(false, std::memory_order_release);

        const BYTE* read = *readPointer;
        if (size) {
            const std::uint32_t alignment = *reinterpret_cast<const std::uint32_t*>(buffer + kBufferAlignment);
            read += (size - 1 + alignment) & ~(alignment - 1);
        }
        const LONGLONG watchEnd = Ticks() + g_watchTicks;
        do {
            if (WritePointer(buffer) != read) return;
            for (int pause = 0; pause < 8; ++pause)
                _mm_pause();
        } while (Ticks() < watchEnd);

        g_renderMayBlock.store(true, std::memory_order_seq_cst);
        if (WritePointer(buffer) == read) WaitForSingleObject(event->handle, milliseconds);
        g_renderMayBlock.store(false, std::memory_order_release);
    }

    // Whether a signal for this event can be left out: it is the command
    // buffer's, and the render thread will look at the buffer again before
    // it sleeps. The caller has already published its write pointer; the
    // fence orders that store before the read of the render thread's flag.
    bool RenderThreadWatches(const EngineEvent* event) {
        if (!g_handOff.load(std::memory_order_relaxed) || event != CommandEvent()) return false;
        _mm_mfence();
        return !g_renderMayBlock.load(std::memory_order_seq_cst);
    }

    void HandOffTrigger(EngineEvent* event) {
        if (!RenderThreadWatches(event)) SetEvent(event->handle);
    }

    void FastTrigger(EngineEvent* event) {
        if (RenderThreadWatches(event)) return;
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

    // The render loop's only call of FRingBuffer::WaitForRead names the
    // command buffer: lea rcx, [buffer]; mov r9d, 16; mov r8d, edi; call.
    // The function's bytes are compared whole, since the offsets above and
    // the event's wait slot are read from them.
    bool FindCommandBuffer() {
        static constexpr BYTE kWaitForRead[]{0x4C, 0x8B, 0x12, 0x45, 0x85, 0xC0, 0x74, 0x14, 0x8B, 0x51, 0x24, 0x41, 0xFF, 0xC8, 0x8D, 0x42, 0xFF, 0x44, 0x03, 0xC2, 0xF7, 0xD0, 0x4C, 0x23, 0xC0, 0x4D, 0x03, 0xD0, 0x48, 0x8B, 0x41, 0x10, 0x4C, 0x3B, 0xD0, 0x75, 0x13, 0x48, 0x8B, 0x49, 0x28, 0x48, 0x85, 0xC9, 0x74, 0x0A, 0x48, 0x8B, 0x01, 0x41, 0x8B, 0xD1, 0x48, 0xFF, 0x60, 0x28, 0xF3, 0xC3};
        auto* site = static_cast<BYTE*>(ModuleScanner::FindPattern("48 8D 0D ? ? ? ? 41 B9 10 00 00 00 44 8B C7 E8 ? ? ? ?", L"Paladins.exe"));
        if (!site) return false;
        BYTE* waitForRead = RipTarget<BYTE>(site + 16, 5);
        if (std::memcmp(waitForRead, kWaitForRead, sizeof(kWaitForRead)) != 0) return false;
        g_commandBuffer = RipTarget<BYTE>(site, 7);
        g_originalWaitForRead = reinterpret_cast<WaitForRead_t>(waitForRead);
        return true;
    }

    bool HookWaitForRead() {
        if (g_handOffHooked) return true;
        DetourTransaction transaction("Performance render command hand-off");
        transaction.Attach(&g_originalWaitForRead, WatchedWaitForRead);
        g_handOffHooked = transaction.Commit();
        return g_handOffHooked;
    }

    void ApplyEvents(const FastEvents mode, const int awakeMicroseconds, const bool handOff) {
        g_spinAllThreads.store(mode == FastEvents::AllThreads, std::memory_order_relaxed);
        g_awakeTicks.store(g_ticksPerSecond * awakeMicroseconds / 1000000, std::memory_order_relaxed);
        if (!g_eventVtable.load(std::memory_order_acquire)) return;

        const bool fast = mode != FastEvents::Off;
        const bool watch = handOff && g_commandBuffer && HookWaitForRead();
        void* trigger = fast ? reinterpret_cast<void*>(FastTrigger) : watch ? reinterpret_cast<void*>(HandOffTrigger) : g_originalTrigger;
        void* wait = fast ? reinterpret_cast<void*>(FastWait) : g_originalWait;
        if ((trigger != g_appliedTrigger || wait != g_appliedWait) && WriteEventSlots(trigger, wait)) {
            g_appliedTrigger = trigger;
            g_appliedWait = wait;
        }
        // Signals are left out only once the trigger that decides it is in place.
        g_handOff.store(watch && g_appliedTrigger == trigger, std::memory_order_release);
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
            g_watchTicks = frequency.QuadPart * kWatchMicroseconds / 1000000;
            g_originalTrigger = g_appliedTrigger = vtable[kTriggerSlot];
            g_originalWait = g_appliedWait = vtable[kWaitSlot];
            FindCommandBuffer();
            g_eventVtable.store(vtable, std::memory_order_release);
        }
        g_lookupDone.store(true, std::memory_order_release);
    }
} // namespace

namespace EngineOptions {
    void Update(const EngineSwitch asyncTick, const FastEvents fastEvents, const int awakeMicroseconds, const bool renderHandOff) {
        g_gameThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
        const bool needed = asyncTick != EngineSwitch::GameDefault || fastEvents != FastEvents::Off || renderHandOff;
        if (!g_lookupDone.load(std::memory_order_relaxed) && (g_lookupRequested.load(std::memory_order_acquire) || needed)) Lookup();
        if (!g_lookupDone.load(std::memory_order_relaxed)) return;
        ApplyAsyncTick(asyncTick);
        ApplyEvents(fastEvents, awakeMicroseconds, renderHandOff);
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

    bool HasRenderHandOff() {
        return HasFastEvents() && g_commandBuffer != nullptr;
    }

    bool RenderHandOffActive() {
        return g_handOff.load(std::memory_order_relaxed);
    }

    const void* EventWaitFunction() {
        return reinterpret_cast<const void*>(&FastWait);
    }
} // namespace EngineOptions
