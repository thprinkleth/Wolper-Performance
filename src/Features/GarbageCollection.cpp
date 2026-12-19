#include "GarbageCollection.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <windows.h>

#include "SDK.hpp"
#include "src/Game/GameContext.h"

namespace {
    using GarbageCollection::Status;
    using PerformanceProduct::MemoryCleanup;

    // UWorld::Tick collects garbage once its purge timer passes
    // GEngine->TimeBetweenPurgingPendingKillObjects, which the game's config
    // sets to 30 seconds. A 5-minute match capture showed each collection
    // holding the game thread for 25 to 29 ms. The engine reads the field on
    // every tick, so writing it moves the next collection.
    static_assert(offsetof(UEngine, TimeBetweenPurgingPendingKillObjects) == 0x6C0);
    constexpr float kRarelySeconds = 300.f;

    // Smart sets an interval the timer never reaches in a match and starts
    // each collection itself through AWorldInfo::ForceGarbageCollection,
    // which sets the timer to the interval plus one second (exact in a float),
    // so the next world tick collects. Garbage must not pile up: a collection
    // also compacts the levels' actor lists, and putting it off until the
    // match ended made late rounds unplayable.
    constexpr float kDeferredSeconds = 86400.f;
    // Collections never come closer together than this.
    constexpr double kShortestWait = 15.0;
    // From here a frame rate well above the match's usual one, which fights
    // rarely have, also counts as a quiet moment.
    constexpr double kCalmAfter = 60.0;
    constexpr double kLongestWait = 120.0;
    // Calm: the recent frame time is below this share of the usual one.
    constexpr double kCalmFrameShare = 0.85;
    // Seconds that the recent and the usual frame time average over.
    constexpr double kRecentSeconds = 0.5;
    constexpr double kUsualSeconds = 20.0;
    static_assert(offsetof(ATgRepInfo_Game, r_eGameTimerState) == 0x30C);

    // Game thread.
    UEngine* g_engine = nullptr;
    float g_gameInterval = 0.f; // Restored when the change ends.
    bool g_applied = false;
    std::atomic<Status> g_status{Status::Off};

    // Smart's timing in the current match, in seconds; zero until known.
    struct SmartTiming {
        double lastCollection = 0.0;
        double lastUpdate = 0.0;
        double recentFrame = 0.0;
        double usualFrame = 0.0;
    };
    SmartTiming g_smart;

    double Seconds() {
        static const double perTick = [] {
            LARGE_INTEGER frequency;
            QueryPerformanceFrequency(&frequency);
            return 1.0 / static_cast<double>(frequency.QuadPart);
        }();
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        return static_cast<double>(now.QuadPart) * perTick;
    }

    void Restore() {
        if (g_applied) g_engine->TimeBetweenPurgingPendingKillObjects = g_gameInterval;
        g_applied = false;
    }

    // Waiting to respawn, between rounds, or with the game in the background.
    bool OutOfTheFight(const bool foreground) {
        if (!foreground) return true;
        const APlayerController* controller = GameContext::LocalController;
        const APawn* pawn = controller ? controller->Pawn : nullptr;
        if (!pawn || pawn->Health < 1) return true;
        const AWorldInfo* world = GameContext::WorldInfo;
        AGameReplicationInfo* game = world ? world->GRI : nullptr;
        if (!game || !game->IsA(ATgRepInfo_Game::StaticClass())) return false;
        switch (static_cast<ATgRepInfo_Game*>(game)->r_eGameTimerState) {
            case EGameTimerState::TGMTS_WAITING_FOR_PLAYERS:
            case EGameTimerState::TGMTS_SETUP:
            case EGameTimerState::TGMTS_MISSION_COMPLETE:
            case EGameTimerState::TGMTS_MISSION_PAUSED:
            case EGameTimerState::TGMTS_ROUND_COMPLETE:
                return true;
            default:
                return false;
        }
    }

    void CollectWhenQuiet(const bool foreground) {
        const double now = Seconds();
        SmartTiming& timing = g_smart;
        if (timing.lastUpdate == 0.0) {
            // Loading into the match collected garbage.
            timing.lastCollection = now;
            timing.lastUpdate = now;
            return;
        }
        const double frame = now - timing.lastUpdate;
        timing.lastUpdate = now;
        if (timing.usualFrame == 0.0) timing.recentFrame = timing.usualFrame = frame;
        timing.recentFrame += (frame - timing.recentFrame) * std::min(1.0, frame / kRecentSeconds);
        timing.usualFrame += (frame - timing.usualFrame) * std::min(1.0, frame / kUsualSeconds);

        const double waited = now - timing.lastCollection;
        if (waited < kShortestWait) return;
        const bool calm = waited >= kCalmAfter && timing.recentFrame < timing.usualFrame * kCalmFrameShare;
        if (waited < kLongestWait && !calm && !OutOfTheFight(foreground)) return;
        AWorldInfo* world = GameContext::WorldInfo;
        if (!world) return;
        world->ForceGarbageCollection(false);
        timing.lastCollection = now;
    }
} // namespace

namespace GarbageCollection {
    void Update(const MemoryCleanup cleanup, const bool inMatch, const bool foreground) {
        UEngine* engine = GameContext::Engine;
        if (engine != g_engine) {
            // The old engine object is gone along with the value it held.
            g_applied = false;
            g_engine = engine;
        }
        const bool change = cleanup != MemoryCleanup::GameDefault;
        if (!change || !inMatch || !engine) {
            Restore();
            g_smart = {};
            g_status.store(change ? Status::Waiting : Status::Off, std::memory_order_relaxed);
            return;
        }
        if (!g_applied) {
            // A game that never collects on a timer has nothing to move.
            if (engine->TimeBetweenPurgingPendingKillObjects <= 0.f) {
                g_status.store(Status::Unsupported, std::memory_order_relaxed);
                return;
            }
            g_gameInterval = engine->TimeBetweenPurgingPendingKillObjects;
            g_applied = true;
        }
        if (cleanup == MemoryCleanup::Smart) {
            engine->TimeBetweenPurgingPendingKillObjects = kDeferredSeconds;
            CollectWhenQuiet(foreground);
        } else {
            engine->TimeBetweenPurgingPendingKillObjects = kRarelySeconds;
        }
        g_status.store(Status::Active, std::memory_order_relaxed);
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_relaxed);
    }
} // namespace GarbageCollection
