#include "ProcessorHold.h"

#include <algorithm>
#include <atomic>
#include <windows.h>

#include "DedicatedCore.h"
#include "src/Hooks/DetourTransaction.h"
#include "FastClock.h"

namespace {
    using ProcessorHold::Status;

    // Sleep(0) and SleepEx(0) end in NtDelayExecution with no time to wait;
    // SwitchToThread and the yield PeekMessage makes after a hundred calls
    // that found nothing end in NtYieldExecution.
    using NtDelayExecution_t = LONG(NTAPI*)(BOOLEAN, PLARGE_INTEGER);
    using NtYieldExecution_t = LONG(NTAPI*)();

    constexpr LONG kStatusNoYieldPerformed = 0x40000024;

    // A thread that yields again within this time is in a waiting loop.
    constexpr LONGLONG kLoopGapMicroseconds = 50;
    // A waiting loop gets one real yield each time it has run this long, so a
    // thread it waits for on the same processor is never held up for longer.
    constexpr LONGLONG kLoopMicroseconds = 2000;

    NtDelayExecution_t g_delayExecution = nullptr;
    NtYieldExecution_t g_yieldExecution = nullptr;

    // Game thread.
    bool g_hooked = false;
    // A change that failed is not tried again every frame.
    bool g_failed = false;
    std::atomic<Status> g_status{Status::Off};

    struct YieldLoop {
        LONGLONG began = 0;
        LONGLONG last = 0;
    };
    thread_local YieldLoop t_loop;

    LONGLONG LoopGapTicks() {
        static const LONGLONG ticks = (std::max)(static_cast<LONGLONG>(FastClock::Frequency() * kLoopGapMicroseconds / 1'000'000), 1ll);
        return ticks;
    }

    LONGLONG LoopTicks() {
        static const LONGLONG ticks = (std::max)(static_cast<LONGLONG>(FastClock::Frequency() * kLoopMicroseconds / 1'000'000), 1ll);
        return ticks;
    }

    // Whether the calling thread's yield is left out.
    bool KeepsProcessor() {
        const DWORD thread = GetCurrentThreadId();
        if (thread != DedicatedCore::GameThread() && thread != DedicatedCore::RenderThread()) return false;
        const LONGLONG now = FastClock::Ticks();
        YieldLoop& loop = t_loop;
        if (now - loop.last > LoopGapTicks()) loop.began = now;
        loop.last = now;
        if (now - loop.began <= LoopTicks()) return true;
        loop.began = now;
        return false;
    }

    LONG NTAPI HookedDelayExecution(const BOOLEAN alertable, const PLARGE_INTEGER interval) {
        // An alertable sleep also runs the calls queued for the thread.
        if (!alertable && interval && interval->QuadPart == 0 && KeepsProcessor()) {
            YieldProcessor();
            return 0;
        }
        return g_delayExecution(alertable, interval);
    }

    LONG NTAPI HookedYieldExecution() {
        if (KeepsProcessor()) {
            YieldProcessor();
            return kStatusNoYieldPerformed;
        }
        return g_yieldExecution();
    }

    bool FindFunctions() {
        if (g_delayExecution) return true;
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (!ntdll) return false;
        const auto delayExecution = reinterpret_cast<NtDelayExecution_t>(GetProcAddress(ntdll, "NtDelayExecution"));
        const auto yieldExecution = reinterpret_cast<NtYieldExecution_t>(GetProcAddress(ntdll, "NtYieldExecution"));
        if (!delayExecution || !yieldExecution) return false;
        g_delayExecution = delayExecution;
        g_yieldExecution = yieldExecution;
        return true;
    }

    bool SetHooks(const bool attach) {
        DetourTransaction transaction("Performance processor hold", DetourTransaction::Threads::All);
        if (attach) {
            transaction.Attach(&g_delayExecution, HookedDelayExecution, "NtDelayExecution");
            transaction.Attach(&g_yieldExecution, HookedYieldExecution, "NtYieldExecution");
        } else {
            transaction.Detach(&g_delayExecution, HookedDelayExecution, "NtDelayExecution");
            transaction.Detach(&g_yieldExecution, HookedYieldExecution, "NtYieldExecution");
        }
        return transaction.Commit();
    }
} // namespace

namespace ProcessorHold {
    void Update(const bool enabled) {
        if (enabled != g_hooked && !g_failed) {
            if (FindFunctions() && SetHooks(enabled)) {
                g_hooked = enabled;
            } else {
                g_failed = true;
            }
        }
        g_status.store(g_hooked ? Status::Active : enabled ? Status::Unsupported : Status::Off, std::memory_order_relaxed);
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_relaxed);
    }
} // namespace ProcessorHold
