#include "AltTabAudio.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <windows.h>

#include "SDK.hpp"
#include "src/Game/GameContext.h"
#include "src/Hooks/DetourTransaction.h"
#include "src/Platform/ModuleScanner.h"

namespace {
    // Paladins sets this five-second fallback when it queues a line. The
    // normal end-of-sound callback can let the next line play sooner.
    constexpr float kTimeoutSeconds = 5.f;
    constexpr float kClockTolerance = 0.1f;
    constexpr float kActiveHoldFloorSeconds = 0.5f;
    // Ignore implausible counts, including a negative SDK count cast to size_t.
    constexpr std::size_t kMaxTrackedLines = 32;
    // Wwise constants verified against Paladins.exe's AK::SoundEngine exports.
    constexpr std::uint32_t kAkEndOfEvent = 1u;
    constexpr std::int32_t kAkCurveLinear = 4;
    constexpr std::int32_t kPreemptFadeMs = 40;
    // Give Wwise's RenderAudio thread time to register a newly posted ID before
    // polling Query::GetEventIDFromPlayingID for missed callbacks.
    constexpr std::uint64_t kQueryGraceMs = 500;
    // Hard upper bound for a single announcer clip so a stuck ID still recovers.
    constexpr std::uint64_t kMaxActiveLineMs = 10'000;
    // Drop queued lines that sat waiting too long while tabbed out so they do
    // not play late when focus returns.
    constexpr std::uint64_t kMaxQueuedAgeMs = 3'500;
    constexpr std::uint64_t kDuplicateSuppressMs = 1'500;
    // Sentinel packed in g_activeState while PostEvent is executing.
    constexpr std::uint32_t kPendingPlayingId = 0xFFFFFFFFu;

    static_assert(offsetof(ATgPlayerController, m_akAnnouncerQueue) == 0x155C);
    static_assert(offsetof(ATgPlayerController, m_fTimeToPlayQueuedAnnouncer) == 0x156C);

    // ATgPlayerController::PlayAnnouncerEvent(this, UAkEvent*, uint32_t bForce)
    // at 0x141194080 in Paladins.exe.
    constexpr char kPlayAnnouncerPattern[] = "48 89 5C 24 10 57 48 83 EC 50 48 8B FA 48 8B D9 45 85 C0 74 68 C7 05 ? ? ? ? 01 00 00 00";
    constexpr std::size_t kPlayingStoreOffset = 0x15;
    constexpr std::size_t kDirtyStoreOffset = 0x1F;
    constexpr std::size_t kGetDeviceCallOffset = 0x29;
    constexpr std::size_t kPostEventCallOffset = 0x6D;

    struct QueueView {
        void** data;
        std::int32_t count;
        std::int32_t max;
    };
    static_assert(sizeof(QueueView) == 16);

    // Wwise AkEventCallbackInfo layout (64-bit).
    struct AkEventCallbackInfo {
        void* cookie;
        std::uint64_t gameObjectId;
        std::uint32_t playingId;
        std::uint32_t eventId;
    };
    static_assert(offsetof(AkEventCallbackInfo, cookie) == 0x00);
    static_assert(offsetof(AkEventCallbackInfo, playingId) == 0x10);

    using PlayAnnouncerFn = void (*)(ATgPlayerController* controller, void* akSound, std::uint32_t force);
    using GetAkAudioDeviceFn = void* (*)();
    using AkCallbackFn = void (*)(std::uint32_t callbackType, const AkEventCallbackInfo* info);
    using PostEventFn = std::uint32_t (*)(void* device, void* akSound, void* actor, std::uint64_t boneName, std::uint32_t callbackFlags, AkCallbackFn callback, void* cookie, bool stopWhenAttachedToDestroyed, bool skipCheck);
    using StopPlayingIdFn = void (*)(std::uint32_t playingId, std::int32_t transitionMs, std::int32_t curve);
    using CancelEventCallbackFn = void (*)(std::uint32_t playingId);
    using GetEventIdFromPlayingIdFn = std::uint32_t (*)(std::uint32_t playingId);

    // Fallback wall-clock timer state (game thread only).
    struct PendingWait {
        const ATgPlayerController* owner = nullptr;
        int objectIndex = 0;
        std::size_t depth = 0;
        std::uint64_t sequence = 0;
        std::uint64_t started = 0;
        float budget = 0.f;
        float previous = 0.f;
    };

    // Per-slot enqueue timestamp for m_akAnnouncerQueue (game thread only).
    struct TrackedQueueEntry {
        const void* sound = nullptr;
        std::uint64_t enqueuedMs = 0;
    };

    PendingWait g_wait;

    // Hook pointers and static engine globals (written once before hook commit).
    PlayAnnouncerFn g_originalPlayAnnouncer = nullptr;
    GetAkAudioDeviceFn g_getAkAudioDevice = nullptr;
    PostEventFn g_postEvent = nullptr;
    volatile LONG* g_announcerPlaying = nullptr;
    volatile LONG* g_announcerDirty = nullptr;
    StopPlayingIdFn g_stopPlayingId = nullptr;
    CancelEventCallbackFn g_cancelEventCallback = nullptr;
    GetEventIdFromPlayingIdFn g_getEventIdFromPlayingId = nullptr;

    bool g_hookAttempted = false;
    bool g_hookInstalled = false;
    std::atomic<bool> g_hookActive{false};

    // Packs (generation << 32) | playingId so the game thread and Wwise audio
    // thread coordinate end-of-event callbacks lock-free with zero UObject access.
    std::atomic<std::uint64_t> g_activeState{0};
    std::atomic<std::uint64_t> g_activeStartMs{0};
    std::uint32_t g_nextGeneration = 0;
    const void* g_activeSound = nullptr;

    // Game-thread tracking for queue pruning and focus transitions.
    const ATgPlayerController* g_trackedController = nullptr;
    int g_trackedObjectIndex = 0;
    std::array<TrackedQueueEntry, kMaxTrackedLines> g_trackedQueue{};
    std::size_t g_trackedCount = 0;
    bool g_wasForeground = true;
    bool g_currentForeground = true;

    constexpr std::uint64_t PackState(const std::uint32_t generation, const std::uint32_t playingId) {
        return (static_cast<std::uint64_t>(generation) << 32) | static_cast<std::uint64_t>(playingId);
    }

    constexpr std::uint32_t StateGeneration(const std::uint64_t state) {
        return static_cast<std::uint32_t>(state >> 32);
    }

    constexpr std::uint32_t StatePlayingId(const std::uint64_t state) {
        return static_cast<std::uint32_t>(state & 0xFFFFFFFFu);
    }

    std::uint32_t NextGeneration() {
        ++g_nextGeneration;
        if (g_nextGeneration == 0) ++g_nextGeneration;
        return g_nextGeneration;
    }

    bool MatchesMovDwordRipOne(const BYTE* instruction) {
        return instruction[0] == 0xC7 && instruction[1] == 0x05 && instruction[6] == 0x01 && instruction[7] == 0x00 && instruction[8] == 0x00 && instruction[9] == 0x00;
    }

    template<typename T>
    T RipTarget(const BYTE* instruction, const std::size_t length, const std::size_t dispOffset) {
        std::int32_t disp = 0;
        std::memcpy(&disp, instruction + dispOffset, sizeof(disp));
        return reinterpret_cast<T>(const_cast<BYTE*>(instruction + length + disp));
    }

    void ClearEnginePlayingFlag() {
        if (g_announcerPlaying) InterlockedExchange(g_announcerPlaying, 0);
        if (g_announcerDirty) InterlockedExchange(g_announcerDirty, 1);
    }

    // Once this timer runs out the game counts the line as over, even while
    // it still plays, and the next line would cut it off.
    void HoldFallbackTimer(ATgPlayerController* controller) {
        float& timer = controller->m_fTimeToPlayQueuedAnnouncer;
        if (std::isfinite(timer) && timer < kActiveHoldFloorSeconds) timer = kActiveHoldFloorSeconds;
    }

    void StopWwiseLine(const std::uint32_t playingId) {
        if (playingId == 0 || playingId == kPendingPlayingId) return;
        if (g_cancelEventCallback) g_cancelEventCallback(playingId);
        if (g_stopPlayingId) g_stopPlayingId(playingId, kPreemptFadeMs, kAkCurveLinear);
    }

    // Runs on Wwise's audio callback thread: touches only atomics and the
    // process-lifetime engine globals, never any UObject pointer.
    void OnAnnouncerEnd(const std::uint32_t callbackType, const AkEventCallbackInfo* info) {
        if (callbackType != kAkEndOfEvent || !info) return;
        const auto cookieGen = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(info->cookie));
        if (cookieGen == 0) return;

        std::uint64_t current = g_activeState.load(std::memory_order_acquire);
        for (;;) {
            if (StateGeneration(current) != cookieGen) return;
            const std::uint32_t activeId = StatePlayingId(current);
            if (activeId == 0) return;
            if (activeId != kPendingPlayingId && info->playingId != 0 && activeId != info->playingId) return;
            if (g_activeState.compare_exchange_weak(current, PackState(cookieGen, 0), std::memory_order_acq_rel, std::memory_order_acquire)) {
                ClearEnginePlayingFlag();
                return;
            }
        }
    }

    bool ReadQueueView(const ATgPlayerController* controller, QueueView& view) {
        static_assert(sizeof(controller->m_akAnnouncerQueue) == sizeof(QueueView));
        std::memcpy(&view, &controller->m_akAnnouncerQueue, sizeof(view));
        return view.data != nullptr && view.count >= 0 && view.count <= view.max && static_cast<std::size_t>(view.count) <= kMaxTrackedLines;
    }

    void WriteQueueCount(ATgPlayerController* controller, const std::int32_t newCount) {
        QueueView view{};
        std::memcpy(&view, &controller->m_akAnnouncerQueue, sizeof(view));
        view.count = newCount;
        std::memcpy(&controller->m_akAnnouncerQueue, &view, sizeof(view));
    }

    void ResetTrackedQueue(const ATgPlayerController* controller) {
        g_trackedController = controller;
        g_trackedObjectIndex = controller ? controller->ObjectInternalInteger : 0;
        g_trackedCount = 0;
    }

    void SyncTrackedQueue(const ATgPlayerController* controller, const QueueView& view, const std::uint64_t now) {
        if (g_trackedController != controller || g_trackedObjectIndex != controller->ObjectInternalInteger) {
            ResetTrackedQueue(controller);
        }
        const auto count = static_cast<std::size_t>(view.count);
        std::array<TrackedQueueEntry, kMaxTrackedLines> rebuilt{};
        std::array<bool, kMaxTrackedLines> used{};
        for (std::size_t i = 0; i < count; ++i) {
            const void* sound = view.data[i];
            std::uint64_t stamp = now;
            for (std::size_t j = 0; j < g_trackedCount; ++j) {
                if (!used[j] && g_trackedQueue[j].sound == sound) {
                    used[j] = true;
                    stamp = g_trackedQueue[j].enqueuedMs;
                    break;
                }
            }
            rebuilt[i] = {sound, stamp};
        }
        g_trackedQueue = rebuilt;
        g_trackedCount = count;
    }

    void PruneStaleQueue(ATgPlayerController* controller, const std::uint64_t now) {
        QueueView view{};
        if (!ReadQueueView(controller, view) || view.count == 0) {
            g_trackedCount = 0;
            return;
        }
        SyncTrackedQueue(controller, view, now);

        std::size_t write = 0;
        for (std::size_t read = 0; read < g_trackedCount; ++read) {
            const std::uint64_t enqueued = g_trackedQueue[read].enqueuedMs;
            const std::uint64_t age = now >= enqueued ? now - enqueued : 0;
            if (age <= kMaxQueuedAgeMs) {
                view.data[write] = view.data[read];
                g_trackedQueue[write] = g_trackedQueue[read];
                ++write;
            }
        }
        if (write != g_trackedCount) {
            WriteQueueCount(controller, static_cast<std::int32_t>(write));
            g_trackedCount = write;
        }
    }

    void HookedPlayAnnouncer(ATgPlayerController* controller, void* akSound, const std::uint32_t force) {
        if (!g_hookActive.load(std::memory_order_acquire)) {
            g_originalPlayAnnouncer(controller, akSound, force);
            return;
        }
        if (!controller || !akSound) return;

        if (force == 0) {
            const std::uint64_t now = GetTickCount64();
            QueueView view{};
            if (ReadQueueView(controller, view)) {
                // Suppress back-to-back duplicate enqueues and immediate echoes
                // of the line already playing while unfocused.
                if (view.count > 0 && view.data[view.count - 1] == akSound) return;
                const std::uint32_t activeId = StatePlayingId(g_activeState.load(std::memory_order_acquire));
                if (!g_currentForeground && activeId != 0 && g_activeSound == akSound) {
                    const std::uint64_t startMs = g_activeStartMs.load(std::memory_order_relaxed);
                    if (now >= startMs && now - startMs < kDuplicateSuppressMs) return;
                }
            }
            g_originalPlayAnnouncer(controller, akSound, 0);
            if (ReadQueueView(controller, view)) {
                SyncTrackedQueue(controller, view, now);
                if (g_trackedCount > 0) g_trackedQueue[g_trackedCount - 1].enqueuedMs = now;
            }
            return;
        }

        // Forced playback: invalidate stale callbacks first, fade out any active
        // announcer line so voices never talk over each other, then post with
        // our generation cookie.
        const std::uint32_t generation = NextGeneration();
        const std::uint64_t previous = g_activeState.exchange(PackState(generation, kPendingPlayingId), std::memory_order_acq_rel);
        StopWwiseLine(StatePlayingId(previous));

        InterlockedExchange(g_announcerPlaying, 1);
        InterlockedExchange(g_announcerDirty, 1);

        void* const device = g_getAkAudioDevice();
        if (!device) {
            std::uint64_t expected = PackState(generation, kPendingPlayingId);
            if (g_activeState.compare_exchange_strong(expected, PackState(generation, 0), std::memory_order_acq_rel)) {
                ClearEnginePlayingFlag();
            }
            g_activeSound = nullptr;
            return;
        }

        const std::uint64_t now = GetTickCount64();
        g_activeStartMs.store(now, std::memory_order_relaxed);
        g_activeSound = akSound;
        const std::uint32_t playingId = g_postEvent(device, akSound, controller, 0, kAkEndOfEvent, &OnAnnouncerEnd, reinterpret_cast<void*>(static_cast<std::uintptr_t>(generation)), false, false);

        std::uint64_t expected = PackState(generation, kPendingPlayingId);
        if (playingId == 0) {
            if (g_activeState.compare_exchange_strong(expected, PackState(generation, 0), std::memory_order_acq_rel)) {
                ClearEnginePlayingFlag();
            }
            g_activeSound = nullptr;
        } else {
            // If OnAnnouncerEnd already completed synchronously, CAS fails and
            // leaves the state at 0 rather than reviving a finished ID.
            g_activeState.compare_exchange_strong(expected, PackState(generation, playingId), std::memory_order_acq_rel);
            HoldFallbackTimer(controller);
        }
    }

    bool InstallHook() {
        g_hookAttempted = true;
        const BYTE* const fn = ModuleScanner::FindPattern(kPlayAnnouncerPattern, L"Paladins.exe");
        if (!fn) return false;
        if (!MatchesMovDwordRipOne(fn + kPlayingStoreOffset) || !MatchesMovDwordRipOne(fn + kDirtyStoreOffset)) return false;
        if (fn[kGetDeviceCallOffset] != 0xE8 || fn[kPostEventCallOffset] != 0xE8) return false;

        const HMODULE gameModule = GetModuleHandleW(L"Paladins.exe");
        if (!gameModule) return false;
        const auto stopId = reinterpret_cast<StopPlayingIdFn>(GetProcAddress(gameModule, "?StopPlayingID@SoundEngine@AK@@YAXKJW4AkCurveInterpolation@@@Z"));
        const auto cancelCb = reinterpret_cast<CancelEventCallbackFn>(GetProcAddress(gameModule, "?CancelEventCallback@SoundEngine@AK@@YAXK@Z"));
        const auto queryEvent = reinterpret_cast<GetEventIdFromPlayingIdFn>(GetProcAddress(gameModule, "?GetEventIDFromPlayingID@Query@SoundEngine@AK@@YAKK@Z"));
        if (!stopId || !cancelCb || !queryEvent) return false;

        g_announcerPlaying = RipTarget<volatile LONG*>(fn + kPlayingStoreOffset, 10, 2);
        g_announcerDirty = RipTarget<volatile LONG*>(fn + kDirtyStoreOffset, 10, 2);
        g_getAkAudioDevice = RipTarget<GetAkAudioDeviceFn>(fn + kGetDeviceCallOffset, 5, 1);
        g_postEvent = RipTarget<PostEventFn>(fn + kPostEventCallOffset, 5, 1);
        g_stopPlayingId = stopId;
        g_cancelEventCallback = cancelCb;
        g_getEventIdFromPlayingId = queryEvent;
        g_originalPlayAnnouncer = reinterpret_cast<PlayAnnouncerFn>(const_cast<BYTE*>(fn));

        DetourTransaction transaction("Performance announcer audio sync", DetourTransaction::Threads::All);
        transaction.Attach(&g_originalPlayAnnouncer, HookedPlayAnnouncer);
        g_hookInstalled = transaction.Commit();
        return g_hookInstalled;
    }

    void UpdateTimerFallback(const std::uint64_t sequence, const bool foreground, const bool inMatch) {
        // A gap can mean the setting was switched off. Discard the old
        // deadline before looking at another queue or controller.
        if (g_wait.owner && (!inMatch || sequence != g_wait.sequence + 1)) g_wait = {};
        if (!inMatch || (foreground && !g_wait.owner)) return;

        APlayerController* const local = GameContext::LocalController;
        if (!local || !local->IsA(ATgPlayerController::StaticClass())) {
            g_wait = {};
            return;
        }
        auto* const controller = static_cast<ATgPlayerController*>(local);
        const auto depth = controller->m_akAnnouncerQueue.Num();
        float& timer = controller->m_fTimeToPlayQueuedAnnouncer;
        if (depth == 0 || depth > kMaxTrackedLines || !std::isfinite(timer) || timer <= 0.f || timer > kTimeoutSeconds) {
            g_wait = {};
            return;
        }

        const std::uint64_t now = GetTickCount64();
        const int index = controller->ObjectInternalInteger;
        if (g_wait.owner != controller || g_wait.objectIndex != index || depth < g_wait.depth || now < g_wait.started || (depth == g_wait.depth && timer > g_wait.previous + kClockTolerance)) {
            g_wait = foreground ? PendingWait{} : PendingWait{controller, index, depth, sequence, now, timer, timer};
            return;
        }

        // Game time can pause or be clamped while unfocused. Compare against
        // the original deadline, never subtract time the engine already ran.
        // Further enqueues must not postpone a missed callback indefinitely.
        const float elapsed = static_cast<float>(now - g_wait.started) / 1000.f;
        const float left = (std::max)(0.f, g_wait.budget - elapsed);
        if (timer - left > kClockTolerance || left == 0.f) timer = left;
        if (foreground || timer <= 0.f) {
            g_wait = {};
        } else {
            g_wait.sequence = sequence;
            g_wait.depth = depth;
            g_wait.previous = timer;
        }
    }

    void UpdateHooked(const bool foreground, const bool inMatch) {
        const bool justReturned = !g_wasForeground && foreground;
        g_wasForeground = foreground;
        g_currentForeground = foreground;

        if (!inMatch) {
            g_trackedCount = 0;
            g_trackedController = nullptr;
            return;
        }

        APlayerController* const local = GameContext::LocalController;
        ATgPlayerController* const controller = (local && local->IsA(ATgPlayerController::StaticClass())) ? static_cast<ATgPlayerController*>(local) : nullptr;
        const std::uint64_t state = g_activeState.load(std::memory_order_acquire);
        const std::uint32_t activeId = StatePlayingId(state);
        const bool hasActive = activeId != 0 && activeId != kPendingPlayingId;
        const std::size_t depth = controller ? controller->m_akAnnouncerQueue.Num() : 0;

        if (!hasActive && depth == 0 && g_trackedCount == 0) return;

        const std::uint64_t now = GetTickCount64();

        if (hasActive) {
            const std::uint64_t startMs = g_activeStartMs.load(std::memory_order_relaxed);
            const std::uint64_t elapsed = now >= startMs ? now - startMs : 0;
            bool finished = false;
            bool timedOut = false;

            if (elapsed >= kQueryGraceMs && g_getEventIdFromPlayingId(activeId) == 0) {
                finished = true;
            } else if (elapsed >= kMaxActiveLineMs) {
                timedOut = true;
            }

            if (finished || timedOut) {
                std::uint64_t expected = state;
                if (g_activeState.compare_exchange_strong(expected, PackState(StateGeneration(state), 0), std::memory_order_acq_rel)) {
                    if (timedOut) StopWwiseLine(activeId);
                    ClearEnginePlayingFlag();
                    g_activeSound = nullptr;
                }
            } else if (controller) {
                HoldFallbackTimer(controller);
            }
        }

        if (depth == 0 || depth > kMaxTrackedLines) {
            g_trackedCount = 0;
        } else if (!foreground || justReturned) {
            PruneStaleQueue(controller, now);
        }
    }
} // namespace

namespace AltTabAudio {
    void Update(const std::uint64_t sequence, const bool foreground, const bool inMatch, const bool enabled) {
        if (!enabled) {
            if (g_hookActive.load(std::memory_order_relaxed)) g_hookActive.store(false, std::memory_order_release);
            if (g_wait.owner) g_wait = {};
            if (g_trackedCount != 0) g_trackedCount = 0;
            g_trackedController = nullptr;
            g_wasForeground = true;
            g_currentForeground = true;
            return;
        }

        if (inMatch && !g_hookAttempted) InstallHook();

        if (g_hookInstalled) {
            if (!g_hookActive.load(std::memory_order_relaxed)) g_hookActive.store(true, std::memory_order_release);
            UpdateHooked(foreground, inMatch);
            return;
        }

        UpdateTimerFallback(sequence, foreground, inMatch);
    }
} // namespace AltTabAudio
