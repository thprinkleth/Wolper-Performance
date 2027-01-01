#include "WindowsScheduling.h"
#include "DedicatedCore.h"

#include <algorithm>
#include <atomic>
#include <windows.h>

namespace {
    using PerformanceProduct::GamePriority;

    // Multimedia Class Scheduler Service (avrt.dll), loaded on demand so it
    // adds zero startup cost when turned off.
    using AvSetMmThreadCharacteristicsW_t = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
    using AvRevertMmThreadCharacteristics_t = BOOL(WINAPI*)(HANDLE);
    using AvSetMmThreadPriority_t = BOOL(WINAPI*)(HANDLE, int);
    constexpr int kAvrtPriorityHigh = 1;

    // High-resolution system timer (0.5 ms, finer than the game's 1.0 ms
    // timeBeginPeriod) reduces Sleep / WaitForSingleObject wake-up jitter.
    using NtQueryTimerResolution_t = LONG(NTAPI*)(PULONG, PULONG, PULONG);
    using NtSetTimerResolution_t = LONG(NTAPI*)(ULONG, BOOLEAN, PULONG);
    constexpr ULONG kTargetTimerResolution100Ns = 5000; // 0.5 ms

    struct TimerApi {
        NtQueryTimerResolution_t query = nullptr;
        NtSetTimerResolution_t set = nullptr;
    };

    const TimerApi& Timer() {
        static const TimerApi api = [] {
            TimerApi loaded;
            if (const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
                loaded.query = reinterpret_cast<NtQueryTimerResolution_t>(GetProcAddress(ntdll, "NtQueryTimerResolution"));
                loaded.set = reinterpret_cast<NtSetTimerResolution_t>(GetProcAddress(ntdll, "NtSetTimerResolution"));
            }
            return loaded;
        }();
        return api;
    }

    class HighResTimerScope {
    public:
        ~HighResTimerScope() {
            Release();
        }

        void Apply(const bool enabled) {
            if (enabled == active_) return;
            if (!enabled) {
                Release();
                return;
            }
            const TimerApi& api = Timer();
            if (!api.set) return;
            ULONG desired = kTargetTimerResolution100Ns;
            if (api.query) {
                ULONG coarsest = 0;
                ULONG finest = 0;
                ULONG current = 0;
                if (api.query(&coarsest, &finest, &current) == 0 && finest > 0) {
                    desired = (std::max)(finest, kTargetTimerResolution100Ns);
                }
            }
            ULONG actual = 0;
            if (api.set(desired, TRUE, &actual) == 0) {
                requested_ = desired;
                active_ = true;
            }
        }

    private:
        void Release() {
            if (!active_) return;
            if (const auto set = Timer().set) {
                ULONG actual = 0;
                set(requested_, FALSE, &actual);
            }
            active_ = false;
        }

        ULONG requested_ = kTargetTimerResolution100Ns;
        bool active_ = false;
    };

    struct AvrtApi {
        AvSetMmThreadCharacteristicsW_t setCharacteristics = nullptr;
        AvRevertMmThreadCharacteristics_t revert = nullptr;
        AvSetMmThreadPriority_t setPriority = nullptr;
    };

    const AvrtApi& Avrt() {
        static const AvrtApi api = [] {
            AvrtApi loaded;
            if (HMODULE avrt = LoadLibraryExW(L"avrt.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
                loaded.setCharacteristics = reinterpret_cast<AvSetMmThreadCharacteristicsW_t>(GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW"));
                loaded.revert = reinterpret_cast<AvRevertMmThreadCharacteristics_t>(GetProcAddress(avrt, "AvRevertMmThreadCharacteristics"));
                loaded.setPriority = reinterpret_cast<AvSetMmThreadPriority_t>(GetProcAddress(avrt, "AvSetMmThreadPriority"));
            }
            return loaded;
        }();
        return api;
    }

    // Per-thread RAII handle for MMCSS "Games" registration.
    class MmcssScope {
    public:
        ~MmcssScope() {
            Revert();
        }

        bool Apply(const bool enabled) {
            if (enabled == applied_) return handle_ != nullptr;
            applied_ = enabled;
            if (!enabled) {
                Revert();
                return false;
            }
            const AvrtApi& api = Avrt();
            if (!api.setCharacteristics || !api.revert) return false;
            DWORD taskIndex = 0;
            handle_ = api.setCharacteristics(L"Games", &taskIndex);
            if (handle_ && api.setPriority) api.setPriority(handle_, kAvrtPriorityHigh);
            return handle_ != nullptr;
        }

        bool Active() const {
            return handle_ != nullptr;
        }

    private:
        void Revert() {
            if (!handle_) return;
            if (const auto revert = Avrt().revert) revert(handle_);
            handle_ = nullptr;
        }

        HANDLE handle_ = nullptr;
        bool applied_ = false;
    };

    // Game thread.
    GamePriority g_appliedPriority = GamePriority::Default;
    // The thread that draws, and what the game gave it before the first
    // change; it is known once the game has presented a frame.
    DWORD g_renderThread = 0;
    int g_renderOriginal = THREAD_PRIORITY_NORMAL;
    GamePriority g_renderPriority = GamePriority::Default;
    bool g_fullSpeedApplied = false;
    std::atomic<bool> g_fullSpeedFailed{false};
    std::atomic<bool> g_gameSchedulingWanted{false};
    std::atomic<bool> g_gameSchedulingActive{false};
    std::atomic<bool> g_gameSchedulingFailed{false};
    HighResTimerScope g_highResTimer;
    thread_local MmcssScope t_mmcss;

    int DesiredPriority(const GamePriority priority, const int original) {
        return priority == GamePriority::High ? THREAD_PRIORITY_HIGHEST : priority == GamePriority::AboveNormal ? THREAD_PRIORITY_ABOVE_NORMAL : original;
    }

    void ApplyPriority(const GamePriority priority) {
        // Captured before the first change, so Default restores whatever
        // priority the game gave its thread.
        static const int original = [] {
            const int current = GetThreadPriority(GetCurrentThread());
            return current == THREAD_PRIORITY_ERROR_RETURN ? THREAD_PRIORITY_NORMAL : current;
        }();
        if (priority != g_appliedPriority && SetThreadPriority(GetCurrentThread(), DesiredPriority(priority, original))) g_appliedPriority = priority;

        const DWORD renderThread = DedicatedCore::RenderThread();
        if (!renderThread || renderThread == GetCurrentThreadId() || (renderThread == g_renderThread && priority == g_renderPriority)) return;
        const HANDLE thread = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, renderThread);
        if (!thread) return;
        if (GetProcessIdOfThread(thread) != GetCurrentProcessId()) {
            CloseHandle(thread);
            return;
        }
        if (renderThread != g_renderThread) {
            const int current = GetThreadPriority(thread);
            g_renderOriginal = current == THREAD_PRIORITY_ERROR_RETURN ? THREAD_PRIORITY_NORMAL : current;
            g_renderThread = renderThread;
            g_renderPriority = GamePriority::Default;
        }
        if (SetThreadPriority(thread, DesiredPriority(priority, g_renderOriginal))) g_renderPriority = priority;
        CloseHandle(thread);
    }

    // EcoQoS lowers clock speed and, on CPUs with efficiency cores, prefers
    // those cores. Windows applies it on its own to windows that are not in
    // focus. A set control bit with a clear state bit opts out; no control
    // bits hands the decision back to Windows.
    void ApplyFullSpeed(const bool fullSpeed) {
        if (fullSpeed == g_fullSpeedApplied) return;
        PROCESS_POWER_THROTTLING_STATE state{};
        state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        state.ControlMask = fullSpeed ? PROCESS_POWER_THROTTLING_EXECUTION_SPEED : 0;
        state.StateMask = 0;
        const bool applied = SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));
        g_fullSpeedFailed.store(fullSpeed && !applied, std::memory_order_relaxed);
        // Not retried: a PC that rejects it (seen with an AMD CPU) rejects it
        // every time.
        g_fullSpeedApplied = fullSpeed;
    }
} // namespace

namespace WindowsScheduling {
    void Update(const GamePriority priority, const bool fullSpeedInBackground, const bool gameScheduling) {
        ApplyPriority(priority);
        ApplyFullSpeed(fullSpeedInBackground);
        g_gameSchedulingWanted.store(gameScheduling, std::memory_order_relaxed);
        g_highResTimer.Apply(gameScheduling);
        const bool active = t_mmcss.Apply(gameScheduling);
        g_gameSchedulingActive.store(active, std::memory_order_relaxed);
        g_gameSchedulingFailed.store(gameScheduling && !active, std::memory_order_relaxed);
    }

    void OnPresent() {
        // Avoid double-registering if the game renders on its main thread.
        if (GetCurrentThreadId() == DedicatedCore::GameThread()) return;
        t_mmcss.Apply(g_gameSchedulingWanted.load(std::memory_order_relaxed));
    }

    bool FullSpeedFailed() {
        return g_fullSpeedFailed.load(std::memory_order_relaxed);
    }

    bool GameSchedulingActive() {
        return g_gameSchedulingActive.load(std::memory_order_relaxed);
    }

    bool GameSchedulingFailed() {
        return g_gameSchedulingFailed.load(std::memory_order_relaxed);
    }
} // namespace WindowsScheduling
