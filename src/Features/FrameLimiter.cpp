#include "FrameLimiter.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <windows.h>

#include "GpuSync.h"
#include "src/Game/GameContext.h"
#include "src/Hooks/DetourTransaction.h"
#include "src/Platform/ModuleScanner.h"

namespace {
    using FrameLimiter::LowLatencyStatus;

    // FEngineLoop::Tick(FEngineLoop* this) at 0x140d1c340: runs once at the
    // very top of each game frame before message pumping, DirectInput mouse
    // polling, and world tick. Pacing here instead of right before Present
    // eliminates up to a full frame of input-to-photon latency.
    constexpr char kEngineTickPattern[] = "40 55 56 57 41 54 41 55 41 56 41 57 48 8B EC 48 81 EC 80 00 00 00 48 C7 45 A0 FE FF FF FF 48 89 9C 24 D8 00 00 00 0F 29 74 24 70 4C 8B F1 C7 45 40 01 00 00 00";
    using EngineTickFn = void (*)(void*);

    // FFrameEndSync::Sync(FFrameEndSync* this, UBOOL bAllowOneFrameThreadLag)
    // at 0x140d1c0f0: the last call of FEngineLoop::Tick, where the game
    // thread waits for the render thread before it starts the next frame.
    constexpr char kFrameEndSyncPattern[] = "40 55 56 57 48 83 EC 70 48 C7 44 24 20 FE FF FF FF 48 89 9C 24 98 00 00 00 8B EA 48 8B D9 48 63 41 10 48 8B 0C C1 48 8B 01 FF 50 18";
    using FrameEndSyncFn = void (*)(void*, int);

    // A timer can wake up to about a millisecond late, so the last stretch
    // of every wait spins.
    constexpr std::int64_t kSpinMicroseconds = 1000;
    // Spare time left at the end of the frame, so a frame that takes a little
    // longer keeps neither the render thread nor the GPU waiting.
    constexpr std::int64_t kSlackMarginMicroseconds = 500;
    constexpr std::int64_t kMinSlackWaitMicroseconds = 250;
    constexpr std::int64_t kMaxSlackWaitMicroseconds = 20'000;
    // A frame that ends with less spare time than this waited too long.
    constexpr std::int64_t kNoSlackMicroseconds = 100;
    // An estimate takes a measurement on its cautious side at once and
    // returns by this fraction of the gap per frame.
    constexpr std::int64_t kEstimateReturnDivisor = 20;
    // How much longer than the slowest recent game frame the render thread
    // has to wait for the GPU before the game thread gives up its one-frame
    // lead.
    constexpr std::int64_t kStepHeadroomMicroseconds = 1500;
    constexpr int kStepHoldoffFrames = 120;

    std::atomic<unsigned> g_targetFramesPerSecond{0};
    std::atomic<bool> g_lowLatency{false};
    std::atomic<bool> g_measureGameTime{false};
    std::atomic<bool> g_foreground{true};
    std::atomic<bool> g_engineTickHooked{false};
    std::atomic<double> g_gameTimeMs{0.0};
    std::atomic<double> g_inputWaitMs{0.0};
    std::atomic<bool> g_runsInStep{false};
    std::atomic<LowLatencyStatus> g_lowLatencyStatus{LowLatencyStatus::Off};

    EngineTickFn g_originalEngineTick = nullptr;
    bool g_hookAttempted = false;

    // Game thread only.
    FrameEndSyncFn g_originalFrameEndSync = nullptr;
    bool g_syncHookAttempted = false;
    bool g_syncHooked = false;
    bool g_timeSync = false;
    std::int64_t g_syncTicks = 0;
    // What the game asked of the last frame-end sync, and what it got.
    bool g_lagRequested = true;
    bool g_threadLag = true;
    // What a frame leaves the game thread for waiting and working, and the
    // slowest recent game frame.
    std::int64_t g_budget = 0;
    std::int64_t g_slowestGame = 0;
    std::int64_t g_slackWait = 0;
    // The game thread waits for the frame it just sent although the game
    // asked for the one-frame lag.
    bool g_inStep = false;
    std::int64_t g_gpuWaitLow = 0;
    int g_stepHoldoff = 0;
    double g_smoothedGameMs = 0.0;

    // Limiter state (owned by whichever thread paces: game thread when hooked,
    // presentation thread on fallback).
    std::int64_t g_nextFrame = 0;
    unsigned g_pacedFramesPerSecond = 0;

    struct HandleCloser {
        void operator()(HANDLE handle) const {
            CloseHandle(handle);
        }
    };

    std::int64_t Now() {
        LARGE_INTEGER counter;
        QueryPerformanceCounter(&counter);
        return counter.QuadPart;
    }

    std::int64_t Frequency() {
        static const std::int64_t frequency = [] {
            LARGE_INTEGER value;
            QueryPerformanceFrequency(&value);
            return value.QuadPart;
        }();
        return frequency;
    }

    HANDLE HighResTimer() {
        thread_local const std::unique_ptr<void, HandleCloser> timer(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS));
        return timer.get();
    }

    void SleepFor(const std::int64_t ticks) {
        if (HANDLE timer = HighResTimer()) {
            // Negative due times are relative, in 100 ns units.
            LARGE_INTEGER due;
            due.QuadPart = -(ticks * 10'000'000 / Frequency());
            if (SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0)) {
                WaitForSingleObject(timer, INFINITE);
                return;
            }
        }
        Sleep(static_cast<DWORD>(ticks * 1000 / Frequency()));
    }

    // The engine opens the login screen on frame 60, so a menu limit on the frames
    // before it only delays startup.
    bool DuringStartup() {
        constexpr std::uint64_t kLoginScreenFrame = 60;
        if (!GameContext::FrameCounterAddr) return false;
        return *reinterpret_cast<const volatile std::uint64_t*>(GameContext::FrameCounterAddr) <= kLoginScreenFrame;
    }

    std::int64_t TicksFromMicroseconds(const std::int64_t microseconds) {
        return Frequency() * microseconds / 1'000'000;
    }

    void WaitUntil(const std::int64_t deadline) {
        const std::int64_t spinTicks = TicksFromMicroseconds(kSpinMicroseconds);
        for (std::int64_t remaining = deadline - Now(); remaining > spinTicks; remaining = deadline - Now()) {
            SleepFor(remaining - spinTicks);
        }
        while (Now() < deadline) {
            YieldProcessor();
        }
    }

    void PaceFrameRate(const unsigned framesPerSecond) {
        if (framesPerSecond == 0 || DuringStartup()) {
            g_nextFrame = 0;
            return;
        }
        const std::int64_t interval = Frequency() / framesPerSecond;
        const std::int64_t now = Now();
        // A frame more than one interval late starts a new schedule instead
        // of letting the following frames rush to catch up.
        if (framesPerSecond != g_pacedFramesPerSecond || g_nextFrame == 0 || now - g_nextFrame > interval) {
            g_pacedFramesPerSecond = framesPerSecond;
            g_nextFrame = now;
        }
        WaitUntil(g_nextFrame);
        g_nextFrame += interval;
    }

    bool NoSlack(const std::int64_t slack) {
        return slack <= TicksFromMicroseconds(kNoSlackMicroseconds);
    }

    // One uneven frame keeps an estimate on its cautious side for a while.
    std::int64_t FollowLow(const std::int64_t estimate, const std::int64_t measured) {
        return measured < estimate ? measured : estimate + (measured - estimate) / kEstimateReturnDivisor;
    }

    std::int64_t FollowHigh(const std::int64_t estimate, const std::int64_t measured) {
        return measured > estimate ? measured : estimate + (measured - estimate) / kEstimateReturnDivisor;
    }

    std::int64_t SlackWaitFor(const std::int64_t spare) {
        return std::clamp<std::int64_t>(spare - TicksFromMicroseconds(kSlackMarginMicroseconds), 0, TicksFromMicroseconds(kMaxSlackWaitMicroseconds));
    }

    // Moves the frame's spare time, what its budget leaves after the slowest
    // recent game frame, from its end to the start of the next frame, before
    // the game reads input.
    //
    // With the one-frame lag the game thread works a frame ahead of the render
    // thread. While the render thread waits for the GPU longer than that game
    // frame takes, both threads fit into one GPU frame one after the other, so
    // the lead only adds a frame of delay and the game thread gives it up.
    void UpdatePacing(const std::int64_t waited, const std::int64_t gameTicks) {
        // With the lag the game thread ends its frame waiting for the render
        // thread to finish the frame before, so that whole wait is slack.
        // Without it the wait also covers the render thread's work on this
        // frame, and only the render thread's own wait for the GPU is slack.
        const std::int64_t gpuWait = GpuSync::TakeFrameWaitTicks();
        const std::int64_t slack = g_threadLag ? g_syncTicks : gpuWait;
        g_slowestGame = FollowHigh(g_slowestGame, gameTicks);
        // Without slack the wait was too long by an unknown amount.
        const std::int64_t backOff = (std::max)(TicksFromMicroseconds(kSlackMarginMicroseconds), waited / 4);
        g_budget = FollowLow(g_budget, NoSlack(slack) ? waited + gameTicks - backOff : waited + slack + gameTicks);
        const std::int64_t spare = g_budget - g_slowestGame;
        g_slackWait = SlackWaitFor(spare);

        if (!g_lagRequested) {
            g_inStep = false;
            return;
        }
        if (g_inStep) {
            // A game frame that no longer fits needs the lead back.
            if (spare >= 0) return;
            g_inStep = false;
            g_stepHoldoff = kStepHoldoffFrames;
            g_budget = 0;
            g_gpuWaitLow = 0;
            g_slackWait = 0;
            return;
        }
        g_gpuWaitLow = FollowLow(g_gpuWaitLow, gpuWait);
        if (g_stepHoldoff > 0) {
            --g_stepHoldoff;
            return;
        }
        if (g_gpuWaitLow - g_slowestGame < TicksFromMicroseconds(kStepHeadroomMicroseconds)) return;
        g_inStep = true;
        // In step the budget is what the render thread spent waiting for the GPU.
        g_budget = g_gpuWaitLow;
        g_slackWait = SlackWaitFor(g_budget - g_slowestGame);
    }

    void HookedFrameEndSync(void* frameEndSync, const int allowOneFrameThreadLag) {
        if (!g_timeSync) {
            g_originalFrameEndSync(frameEndSync, allowOneFrameThreadLag);
            return;
        }
        g_lagRequested = allowOneFrameThreadLag != 0;
        g_threadLag = g_lagRequested && !g_inStep;
        const std::int64_t start = Now();
        g_originalFrameEndSync(frameEndSync, g_threadLag ? allowOneFrameThreadLag : 0);
        g_syncTicks = Now() - start;
    }

    void HookedEngineTick(void* engineLoop) {
        const bool lowLatency = g_lowLatency.load(std::memory_order_relaxed);
        const unsigned targetFps = g_targetFramesPerSecond.load(std::memory_order_relaxed);
        const bool paceSlack = lowLatency && g_foreground.load(std::memory_order_relaxed) && !DuringStartup();

        std::int64_t waited = 0;
        if (paceSlack && g_slackWait >= TicksFromMicroseconds(kMinSlackWaitMicroseconds)) {
            waited = g_slackWait;
            WaitUntil(Now() + waited);
        }
        if (targetFps > 0) PaceFrameRate(targetFps);

        const bool measure = lowLatency || g_measureGameTime.load(std::memory_order_relaxed);
        g_syncTicks = 0;
        const std::int64_t start = measure ? Now() : 0;
        g_originalEngineTick(engineLoop);
        const std::int64_t gameTicks = measure ? Now() - start - g_syncTicks : 0;
        if (measure) {
            const double activeMs = static_cast<double>(gameTicks) * 1000.0 / static_cast<double>(Frequency());
            if (activeMs > 0.0 && activeMs < 500.0) {
                g_smoothedGameMs = g_smoothedGameMs <= 0.0 ? activeMs : g_smoothedGameMs + (activeMs - g_smoothedGameMs) * 0.15;
                g_gameTimeMs.store(g_smoothedGameMs, std::memory_order_relaxed);
            }
        }
        if (!paceSlack) {
            g_slackWait = 0;
            g_inStep = false;
            g_inputWaitMs.store(0.0, std::memory_order_relaxed);
            g_runsInStep.store(false, std::memory_order_relaxed);
            return;
        }

        UpdatePacing(waited, gameTicks);
        const double waitedMs = static_cast<double>(waited) * 1000.0 / static_cast<double>(Frequency());
        const double shownMs = g_inputWaitMs.load(std::memory_order_relaxed);
        g_inputWaitMs.store(shownMs + (waitedMs - shownMs) * 0.15, std::memory_order_relaxed);
        g_runsInStep.store(g_inStep, std::memory_order_relaxed);
    }

    bool EnsureEngineTickHook() {
        if (g_hookAttempted) return g_engineTickHooked.load(std::memory_order_relaxed);
        g_hookAttempted = true;
        g_originalEngineTick = reinterpret_cast<EngineTickFn>(ModuleScanner::FindPattern(kEngineTickPattern, L"Paladins.exe"));
        if (!g_originalEngineTick) return false;
        DetourTransaction transaction("Performance frame pacer", DetourTransaction::Threads::All);
        transaction.Attach(&g_originalEngineTick, HookedEngineTick);
        const bool hooked = transaction.Commit();
        g_engineTickHooked.store(hooked, std::memory_order_release);
        return hooked;
    }

    bool EnsureFrameEndSyncHook() {
        if (g_syncHookAttempted) return g_syncHooked;
        g_syncHookAttempted = true;
        g_originalFrameEndSync = reinterpret_cast<FrameEndSyncFn>(ModuleScanner::FindPattern(kFrameEndSyncPattern, L"Paladins.exe"));
        if (!g_originalFrameEndSync) return false;
        DetourTransaction transaction("Performance frame end sync", DetourTransaction::Threads::All);
        transaction.Attach(&g_originalFrameEndSync, HookedFrameEndSync);
        g_syncHooked = transaction.Commit();
        return g_syncHooked;
    }
} // namespace

namespace FrameLimiter {
    void Update(const unsigned framesPerSecond, const bool lowLatency, const bool measureGameTime, const bool foreground) {
        g_targetFramesPerSecond.store(framesPerSecond, std::memory_order_relaxed);
        g_lowLatency.store(lowLatency, std::memory_order_relaxed);
        g_measureGameTime.store(measureGameTime, std::memory_order_relaxed);
        g_foreground.store(foreground, std::memory_order_relaxed);

        const bool timeSync = lowLatency || measureGameTime;
        const bool hooked = (framesPerSecond > 0 || timeSync) && EnsureEngineTickHook();
        g_timeSync = hooked && timeSync && EnsureFrameEndSyncHook();
        if (!timeSync) {
            g_gameTimeMs.store(0.0, std::memory_order_relaxed);
        }
        g_lowLatencyStatus.store(!lowLatency ? LowLatencyStatus::Off : g_timeSync ? LowLatencyStatus::Active : LowLatencyStatus::Unsupported, std::memory_order_relaxed);
    }

    void OnPresent() {
        // When FEngineLoop::Tick is hooked, pacing runs on the game thread
        // before input sampling; this path only activates as a fallback.
        if (g_engineTickHooked.load(std::memory_order_acquire)) return;
        PaceFrameRate(g_targetFramesPerSecond.load(std::memory_order_relaxed));
    }

    double GameTimeMs() {
        return g_gameTimeMs.load(std::memory_order_relaxed);
    }

    double InputWaitMs() {
        return g_inputWaitMs.load(std::memory_order_relaxed);
    }

    bool RunsInStep() {
        return g_runsInStep.load(std::memory_order_relaxed);
    }

    LowLatencyStatus CurrentLowLatencyStatus() {
        return g_lowLatencyStatus.load(std::memory_order_relaxed);
    }
} // namespace FrameLimiter
