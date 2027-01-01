#include "FrameLimiter.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <windows.h>

#include "GpuSync.h"
#include "Proton.h"
#include "src/Game/GameContext.h"
#include "src/Hooks/DetourTransaction.h"
#include "FastClock.h"
#include "src/Platform/ModuleScanner.h"

namespace {
    using FrameLimiter::LowLatencyStatus;

    // FFrameEndSync::Sync(FFrameEndSync* this, UBOOL bAllowOneFrameThreadLag)
    // at 0x140d1c0f0, called once near the end of FEngineLoop::Tick: the game
    // thread waits for the render thread, then takes the window messages with
    // the key presses out of the queue (0x140d1cc9f), and the next tick polls
    // the mouse and runs the world. A wait right after the sync therefore
    // comes before all of the next frame's input; one at the top of the tick
    // would hold every key press back by its length.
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
    std::atomic<bool> g_pacesOnGameThread{false};
    std::atomic<double> g_gameTimeMs{0.0};
    std::atomic<double> g_inputWaitMs{0.0};
    std::atomic<bool> g_runsInStep{false};
    std::atomic<LowLatencyStatus> g_lowLatencyStatus{LowLatencyStatus::Off};

    // Game thread only.
    FrameEndSyncFn g_originalFrameEndSync = nullptr;
    bool g_syncHookAttempted = false;
    bool g_syncHooked = false;
    // Whether the frame-end hook has anything to do.
    bool g_active = false;
    std::int64_t g_syncTicks = 0;
    // When the waits before the current frame ended, or zero before the
    // first paced frame, and how long its low latency wait was.
    std::int64_t g_frameStart = 0;
    std::int64_t g_waited = 0;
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

    // Limiter state per pacing thread (game thread when hooked, presentation
    // thread on fallback), avoiding any cross-thread race on handoff.
    thread_local std::int64_t t_nextFrame = 0;
    thread_local unsigned t_pacedFramesPerSecond = 0;

    struct HandleCloser {
        void operator()(HANDLE handle) const {
            CloseHandle(handle);
        }
    };

    std::int64_t Now() {
        return FastClock::Ticks();
    }

    std::int64_t Frequency() {
        return FastClock::Frequency();
    }

    HANDLE HighResTimer() {
        thread_local const std::unique_ptr<void, HandleCloser> timer(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS));
        return timer.get();
    }

    void SleepFor(const std::int64_t ticks) {
        if (ticks <= 0) return;
        if (HANDLE timer = HighResTimer()) {
            // Negative due times are relative, in 100 ns units.
            LARGE_INTEGER due;
            due.QuadPart = (std::min)(-(ticks * 10'000'000 / Frequency()), LONGLONG{-1});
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
        if (Proton::Active() && !g_foreground.load(std::memory_order_relaxed)) {
            // Precision while tabbed out isn't worth a millisecond of busy
            // waiting on every background frame.
            const auto remaining = deadline - Now();
            if (remaining > 0) SleepFor(remaining);
            return;
        }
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
            t_nextFrame = 0;
            return;
        }
        const std::int64_t interval = Frequency() / framesPerSecond;
        const std::int64_t now = Now();
        // A frame more than one interval late starts a new schedule instead
        // of letting the following frames rush to catch up.
        if (framesPerSecond != t_pacedFramesPerSecond || t_nextFrame == 0 || now - t_nextFrame > interval) {
            t_pacedFramesPerSecond = framesPerSecond;
            t_nextFrame = now;
        }
        WaitUntil(t_nextFrame);
        t_nextFrame += interval;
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

    // Ends the frame whose work took `gameTicks` and waits out what the next
    // one has to wait, before any of its input is read.
    void PaceNextFrame(const std::int64_t gameTicks) {
        const bool lowLatency = g_lowLatency.load(std::memory_order_relaxed);
        if (lowLatency || g_measureGameTime.load(std::memory_order_relaxed)) {
            const double activeMs = static_cast<double>(gameTicks) * 1000.0 / static_cast<double>(Frequency());
            if (activeMs > 0.0 && activeMs < 500.0) {
                g_smoothedGameMs = g_smoothedGameMs <= 0.0 ? activeMs : g_smoothedGameMs + (activeMs - g_smoothedGameMs) * 0.15;
                g_gameTimeMs.store(g_smoothedGameMs, std::memory_order_relaxed);
            }
        }

        if (lowLatency && g_foreground.load(std::memory_order_relaxed) && !DuringStartup()) {
            UpdatePacing(g_waited, gameTicks);
            const double waitedMs = static_cast<double>(g_waited) * 1000.0 / static_cast<double>(Frequency());
            const double shownMs = g_inputWaitMs.load(std::memory_order_relaxed);
            g_inputWaitMs.store(shownMs + (waitedMs - shownMs) * 0.15, std::memory_order_relaxed);
            g_runsInStep.store(g_inStep, std::memory_order_relaxed);
            g_waited = g_slackWait >= TicksFromMicroseconds(kMinSlackWaitMicroseconds) ? g_slackWait : 0;
            if (g_waited > 0) WaitUntil(Now() + g_waited);
        } else {
            g_slackWait = 0;
            g_waited = 0;
            g_inStep = false;
            g_inputWaitMs.store(0.0, std::memory_order_relaxed);
            g_runsInStep.store(false, std::memory_order_relaxed);
        }
        PaceFrameRate(g_targetFramesPerSecond.load(std::memory_order_relaxed));
    }

    void HookedFrameEndSync(void* frameEndSync, const int allowOneFrameThreadLag) {
        if (!g_active) {
            g_frameStart = 0;
            g_originalFrameEndSync(frameEndSync, allowOneFrameThreadLag);
            return;
        }
        g_lagRequested = allowOneFrameThreadLag != 0;
        g_threadLag = g_lagRequested && !g_inStep;
        const std::int64_t start = Now();
        g_originalFrameEndSync(frameEndSync, g_threadLag ? allowOneFrameThreadLag : 0);
        g_syncTicks = Now() - start;
        // The first paced frame has no start to measure from.
        PaceNextFrame(g_frameStart ? start - g_frameStart : 0);
        g_frameStart = Now();
    }

    bool EnsureFrameEndSyncHook() {
        if (g_syncHookAttempted) return g_syncHooked;
        g_syncHookAttempted = true;
        g_originalFrameEndSync = reinterpret_cast<FrameEndSyncFn>(ModuleScanner::FindPattern(kFrameEndSyncPattern, L"Paladins.exe"));
        if (!g_originalFrameEndSync) return false;
        DetourTransaction transaction("Performance frame pacer", DetourTransaction::Threads::All);
        transaction.Attach(&g_originalFrameEndSync, HookedFrameEndSync);
        g_syncHooked = transaction.Commit();
        g_pacesOnGameThread.store(g_syncHooked, std::memory_order_release);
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
        // Use the Present fallback for a background-only cap under Wine.
        // Once the game hook has been requested, keep using that path.
        const bool hookForCap = framesPerSecond > 0 && (foreground || g_syncHooked || !Proton::Active());
        g_active = (hookForCap || timeSync) && EnsureFrameEndSyncHook();
        if (!timeSync) {
            g_gameTimeMs.store(0.0, std::memory_order_relaxed);
        }
        g_lowLatencyStatus.store(!lowLatency ? LowLatencyStatus::Off : g_active ? LowLatencyStatus::Active : LowLatencyStatus::Unsupported, std::memory_order_relaxed);
    }

    void OnPresent() {
        // With the frame-end sync hooked, pacing runs on the game thread
        // before input sampling; this path only activates as a fallback.
        if (g_pacesOnGameThread.load(std::memory_order_acquire)) return;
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
