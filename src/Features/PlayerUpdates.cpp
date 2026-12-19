#include "PlayerUpdates.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <utility>

#include "SDK.hpp"
#include "src/Hooks/DetourTransaction.h"
#include "src/Platform/ModuleScanner.h"

namespace {
    using PlayerUpdates::Stats;
    using Clock = std::chrono::steady_clock;

    // ATgPawn::SmoothCorrection (0x141247fb0). Each time the server sends a
    // pawn a position other than the one the game had moved it to, the game
    // puts the pawn there and calls this with the position it had
    // (0x141262290).
    constexpr char kCorrectionPattern[] = "48 8B C4 57 48 81 EC A0 00 00 00 48 C7 44 24 20 FE FF FF FF 48 89 58 10 0F 29 70 E8 0F 29 78 D8 44 0F 29 40 C8 44 0F 29 48 B8 44 0F 29 50 A8 48 8B FA 48 8B D9 48 83 B9 8C 04 00 00 00";
    using Correction = void (*)(ATgPawn*, const FVector*);

    constexpr auto kWindow = std::chrono::seconds(1);
    // A player who stands still gets no updates, so only one who was moving
    // at an update is waited on for the next, and no longer than this.
    constexpr float kStandingSpeed = 1.0f;
    constexpr float kLongestGapSeconds = 1.0f;
    // Fewer updates in a window say nothing, and this many such windows in a
    // row leave nothing to show.
    constexpr int kFewestUpdates = 10;
    constexpr int kFewestOfOnePlayer = 5;
    constexpr int kQuietWindows = 5;

    struct Player {
        const ATgPawn* pawn = nullptr;
        Clock::time_point lastUpdate{};
        bool moving = false;
        // 0 before two counted updates in a row.
        float lastGapSeconds = 0.0f;
        int updates = 0;
        float gapSeconds = 0.0f;
    };

    struct Window {
        float jitterSeconds = 0.0f;
        int jitters = 0;
        float correction = 0.0f;
        float largestCorrection = 0.0f;
        int corrections = 0;
    };

    Correction g_originalCorrection = nullptr;
    std::atomic<bool> g_measuring{false};
    std::mutex g_latestMutex;
    Stats g_latest;

    // Game thread: the game takes in the server's packets there.
    std::array<Player, 16> g_players{};
    Window g_window;
    Clock::time_point g_windowStart{};
    int g_quietWindows = 0;
    bool g_lookupDone = false;
    bool g_hooked = false;

    float Length(const FVector& vector) {
        return std::sqrt(vector.X * vector.X + vector.Y * vector.Y + vector.Z * vector.Z);
    }

    // The pawn's entry, or the one unused the longest for a new pawn.
    Player& PlayerOf(const ATgPawn* pawn) {
        Player* oldest = g_players.data();
        for (Player& player : g_players) {
            if (player.pawn == pawn) return player;
            if (player.lastUpdate < oldest->lastUpdate) oldest = &player;
        }
        *oldest = {.pawn = pawn};
        return *oldest;
    }

    void Count(Player& player, const float gapSeconds, const float correction, const float teleport) {
        ++player.updates;
        player.gapSeconds += gapSeconds;
        if (player.lastGapSeconds > 0.0f) {
            g_window.jitterSeconds += std::abs(gapSeconds - player.lastGapSeconds);
            ++g_window.jitters;
        }
        player.lastGapSeconds = gapSeconds;
        // The game takes a larger one for a teleport, not a correction.
        if (correction > teleport) return;
        g_window.correction += correction;
        g_window.largestCorrection = (std::max)(g_window.largestCorrection, correction);
        ++g_window.corrections;
    }

    void Record(const ATgPawn* pawn, const FVector& before) {
        if (pawn->Role.GetValue() != ENetRole::ROLE_SimulatedProxy || !pawn->PlayerReplicationInfo) return;
        const Clock::time_point now = Clock::now();
        Player& player = PlayerOf(pawn);
        const float gapSeconds = std::chrono::duration<float>(now - player.lastUpdate).count();
        if (player.moving && gapSeconds <= kLongestGapSeconds) {
            const FVector& location = pawn->Location;
            Count(player, gapSeconds, Length({before.X - location.X, before.Y - location.Y, before.Z - location.Z}), pawn->m_fNoSmoothNetUpdateDist);
        } else {
            player.lastGapSeconds = 0.0f;
        }
        player.lastUpdate = now;
        player.moving = Length(pawn->Velocity) > kStandingSpeed;
    }

    void RecordedCorrection(ATgPawn* pawn, const FVector* before) {
        if (g_measuring.load(std::memory_order_relaxed)) Record(pawn, *before);
        g_originalCorrection(pawn, before);
    }

    bool HookCorrection() {
        if (g_lookupDone) return g_hooked;
        g_lookupDone = true;
        g_originalCorrection = reinterpret_cast<Correction>(ModuleScanner::FindPattern(kCorrectionPattern, L"Paladins.exe"));
        if (!g_originalCorrection) return false;
        DetourTransaction transaction("Performance player updates", DetourTransaction::Threads::All);
        transaction.Attach(&g_originalCorrection, RecordedCorrection);
        g_hooked = transaction.Commit();
        return g_hooked;
    }

    void Store(const Stats& stats) {
        std::lock_guard lock(g_latestMutex);
        g_latest = stats;
    }

    void Publish() {
        int updates = 0;
        float seconds = 0.0f;
        float lowest = 0.0f;
        for (Player& player : g_players) {
            updates += player.updates;
            seconds += player.gapSeconds;
            if (player.updates >= kFewestOfOnePlayer && player.gapSeconds > 0.0f) {
                const float perSecond = static_cast<float>(player.updates) / player.gapSeconds;
                lowest = lowest > 0.0f ? (std::min)(lowest, perSecond) : perSecond;
            }
            player.updates = 0;
            player.gapSeconds = 0.0f;
        }
        const Window window = std::exchange(g_window, {});
        if (updates < kFewestUpdates || seconds <= 0.0f) {
            if (++g_quietWindows == kQuietWindows) Store({});
            return;
        }
        g_quietWindows = 0;
        const float perSecond = static_cast<float>(updates) / seconds;
        Store({
            .known = true,
            .perSecond = perSecond,
            .lowestPerSecond = lowest > 0.0f ? lowest : perSecond,
            .jitterMs = window.jitters > 0 ? window.jitterSeconds * 1000.0f / static_cast<float>(window.jitters) : 0.0f,
            .correction = window.corrections > 0 ? window.correction / static_cast<float>(window.corrections) : 0.0f,
            .largestCorrection = window.largestCorrection,
        });
    }
} // namespace

namespace PlayerUpdates {
    void Update(const bool enabled, const bool inMatch) {
        const bool measure = enabled && inMatch && HookCorrection();
        if (measure != g_measuring.load(std::memory_order_relaxed)) {
            g_players = {};
            g_window = {};
            g_quietWindows = 0;
            g_windowStart = Clock::now();
            g_measuring.store(measure, std::memory_order_relaxed);
            if (!measure) Store({});
        }
        if (!measure) return;
        const Clock::time_point now = Clock::now();
        if (now - g_windowStart < kWindow) return;
        g_windowStart = now;
        Publish();
    }

    Stats Latest() {
        std::lock_guard lock(g_latestMutex);
        return g_latest;
    }
} // namespace PlayerUpdates
