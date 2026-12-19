#include "PositionSmoothing.h"

#include <cstddef>
#include <windows.h>

#include "SDK.hpp"
#include "src/Game/GameContext.h"

namespace {
    // A position from the server moves a pawn at once, and ATgPawn's tick
    // (0x1412483e0) lets its mesh follow over m_fSmoothNetUpdateTime. A shot
    // is tested against the pawn and only its head or body against the mesh,
    // so a shorter time also draws a player closer to where shots land.
    static_assert(offsetof(ATgPawn, m_fSmoothNetUpdateTime) == 0x2980);

    // Pawns that joined since the last pass get the time within this long.
    constexpr ULONGLONG kPassEveryMs = 250;
    constexpr int kMostPawns = 512;

    // Game thread.
    float g_applied = PositionSmoothing::GameSeconds;
    ULONGLONG g_lastPass = 0;

    // A replay or a spectated match is only watched, and plays smoother with
    // the game's own time.
    bool Playing() {
        const APlayerController* controller = GameContext::LocalController;
        if (!controller || controller->IsA(ATgDemoRecSpectator::StaticClass())) return false;
        const ATgRepInfo_Player* own = GameContext::ReplicationInfo;
        return own && !own->bOnlySpectator;
    }

    void SetOnOtherPawns(const float seconds) {
        const AWorldInfo* world = GameContext::WorldInfo;
        if (!world) return;
        ATgPawn* const local = static_cast<ATgPawn*>(GameContext::LocalPawn);
        int visited = 0;
        for (APawn* pawn = world->PawnList; pawn && visited++ < kMostPawns; pawn = pawn->NextPawn) {
            if (pawn == local || !pawn->IsA(ATgPawn::StaticClass())) continue;
            static_cast<ATgPawn*>(pawn)->m_fSmoothNetUpdateTime = seconds;
        }
    }
} // namespace

namespace PositionSmoothing {
    void Update(float seconds, const bool inMatch) {
        if (!inMatch) {
            // The pawns of a finished match are gone with whatever they had.
            g_applied = GameSeconds;
            return;
        }
        if (!Playing()) seconds = GameSeconds;
        if (seconds == GameSeconds && g_applied == GameSeconds) return;
        const ULONGLONG now = GetTickCount64();
        if (seconds == g_applied && now - g_lastPass < kPassEveryMs) return;
        g_lastPass = now;
        g_applied = seconds;
        SetOnOtherPawns(seconds);
    }
} // namespace PositionSmoothing
