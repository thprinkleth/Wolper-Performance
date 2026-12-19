#include "MoveReplication.h"

#include <array>
#include <cstddef>
#include <windows.h>

#include "SDK.hpp"
#include "src/Game/GameContext.h"
#include "src/Platform/ModuleScanner.h"

namespace {
    // Every frame PlayerController::ReplicateMove records a move, simulates it
    // and merges it into the waiting one while its acceleration direction and
    // move state match, sending at most 45 merged moves a second. Moves that
    // cannot merge, such as during a movement ability or while moving without
    // input, are sent at once in pairs: at 800 FPS that is 400 DualServerMove
    // calls a second, more than the 24 KB/s the server accepts, and 800 moves
    // a second waiting for the server to acknowledge them. GetFreeMove drops
    // every waiting move once more than 100 wait, so the next server
    // correction has nothing to replay and the player snaps back. The
    // Shooting Range is its own server and never sends moves.
    //
    // LimitedReplicateMove runs ReplicateMove at most kSeparateMovesPerSecond
    // times a second while moves do not merge, handing it the skipped time,
    // and lets up to kMaximumWaitingMoves moves wait. Merged movement, jump
    // presses and dodges still update every frame.
    constexpr float kSeparateMoveInterval = 1.f / 250.f;
    constexpr std::size_t kEngineMoveLimit = 100;
    constexpr std::size_t kMaximumWaitingMoves = 1000;

    // ReplicateMove's virtual entry, which picks the state's move function.
    constexpr char kReplicateMovePattern[] = "48 89 5C 24 08 48 89 74 24 10 48 89 7C 24 18 55 48 8B EC 48 83 EC 60 48 8B 15 ? ? ? ? 49 8B F8 45 33 C0 0F 29 74 24 50 48 8B D9 41 0F B6 F1 0F 28 F1 E8";
    // Ends at the comparison with kEngineMoveLimit.
    constexpr char kGetFreeMovePattern[] = "48 89 74 24 20 57 48 83 EC 40 48 8B 81 0C 05 00 00 33 F6 48 8B F9 48 85 C0 0F 85 ? ? ? ? 48 89 5C 24 58 4C 89 74 24 60 4C 8B B7 04 05 00 00 8B CE 49 8B C6 4D 85 F6 74 ? 66 0F 1F 44 00 00 FF C1 83 F9 64 7F";
    static_assert(offsetof(APlayerController, SavedMoves) == 0x504);
    static_assert(offsetof(APlayerController, FreeMoves) == 0x50C);
    static_assert(offsetof(APlayerController, PendingMove) == 0x514);
    static_assert(offsetof(USavedMove, NextMove) == 0x60);

    // The vector and rotator are passed by value, as pointers to copies the
    // function may change.
    using ReplicateMoveFunction = void (*)(APlayerController*, float, FVector*, EDoubleClickDir, FRotator*);
    using GetFreeMoveFunction = USavedMove* (*)(APlayerController*);

    struct PatchedTable {
        void** vtable;
        ReplicateMoveFunction original;
    };

    // Time and view rotation of frames the local player's movement skipped.
    struct SkippedFrames {
        const APlayerController* controller = nullptr;
        float seconds = 0.f;
        FRotator rotation{};
    };

    // Game thread, like every ReplicateMove call.
    bool g_lookupDone = false;
    const BYTE* g_imageBegin = nullptr;
    const BYTE* g_imageEnd = nullptr;
    void* g_replicateMove = nullptr;
    GetFreeMoveFunction g_getFreeMove = nullptr;
    std::size_t g_slot = 0;
    std::array<PatchedTable, 8> g_tables{};
    std::size_t g_tableCount = 0;
    SkippedFrames g_skipped;
    // Whether the last waiting move failed to merge with the next one.
    bool g_separateMoves = false;

    ReplicateMoveFunction OriginalFor(const APlayerController* controller) {
        void** const vtable = *reinterpret_cast<void** const*>(controller);
        for (std::size_t i = 0; i < g_tableCount; ++i) {
            if (g_tables[i].vtable == vtable) return g_tables[i].original;
        }
        return nullptr;
    }

    // GetFreeMove constructs a move only while 100 or fewer wait and otherwise
    // drops them all. A free move handed to it first keeps them.
    void KeepWaitingMoves(APlayerController* controller) {
        if (!g_getFreeMove || controller->FreeMoves) return;
        std::size_t waiting = 0;
        for (const USavedMove* move = controller->SavedMoves; move && waiting <= kMaximumWaitingMoves; move = move->NextMove)
            ++waiting;
        if (waiting <= kEngineMoveLimit || waiting > kMaximumWaitingMoves) return;
        // With no waiting moves in view, GetFreeMove constructs a new one.
        USavedMove* const waitingMoves = controller->SavedMoves;
        controller->SavedMoves = nullptr;
        USavedMove* const move = g_getFreeMove(controller);
        controller->SavedMoves = waitingMoves;
        if (!move) return;
        move->NextMove = nullptr;
        controller->FreeMoves = move;
    }

    bool CanSkip(const APlayerController* controller, const EDoubleClickDir doubleClick) {
        return g_separateMoves && controller->Role == ENetRole::ROLE_AutonomousProxy && controller->Pawn && !controller->bPressedJump && doubleClick == EDoubleClickDir::DCLICK_None;
    }

    void LimitedReplicateMove(APlayerController* controller, const float deltaTime, FVector* acceleration, const EDoubleClickDir doubleClick, FRotator* deltaRotation) {
        const ReplicateMoveFunction original = OriginalFor(controller);
        if (controller != g_skipped.controller) {
            g_skipped = {.controller = controller};
            g_separateMoves = false;
        }
        g_skipped.seconds += deltaTime;
        g_skipped.rotation.Pitch += deltaRotation->Pitch;
        g_skipped.rotation.Yaw += deltaRotation->Yaw;
        g_skipped.rotation.Roll += deltaRotation->Roll;
        if (CanSkip(controller, doubleClick) && g_skipped.seconds < kSeparateMoveInterval) return;

        const float seconds = g_skipped.seconds;
        FRotator rotation = g_skipped.rotation;
        g_skipped.seconds = 0.f;
        g_skipped.rotation = {};
        KeepWaitingMoves(controller);
        const USavedMove* const pending = controller->PendingMove;
        original(controller, seconds, acceleration, doubleClick, &rotation);
        // A waiting move that merged goes to the front of the free list; one
        // that did not was sent.
        if (pending) g_separateMoves = controller->FreeMoves != pending;
    }

    bool InImage(const void* address) {
        const auto* byte = static_cast<const BYTE*>(address);
        return byte >= g_imageBegin && byte < g_imageEnd;
    }

    bool Lookup() {
        if (g_lookupDone) return g_replicateMove != nullptr;
        g_lookupDone = true;
        const auto* base = reinterpret_cast<const BYTE*>(GetModuleHandleW(L"Paladins.exe"));
        if (!base) return false;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
        g_imageBegin = base;
        g_imageEnd = base + nt->OptionalHeader.SizeOfImage;
        g_replicateMove = ModuleScanner::FindPattern(kReplicateMovePattern, L"Paladins.exe");
        g_getFreeMove = reinterpret_cast<GetFreeMoveFunction>(ModuleScanner::FindPattern(kGetFreeMovePattern, L"Paladins.exe"));
        return g_replicateMove != nullptr;
    }

    // Slot 0 is the destructor, so zero means not found.
    std::size_t FindSlot(void** vtable) {
        constexpr std::size_t kSearchedSlots = 1024;
        for (std::size_t i = 1; i < kSearchedSlots && InImage(&vtable[i]); ++i) {
            if (vtable[i] == g_replicateMove) return i;
        }
        return 0;
    }

    bool WriteSlot(void** vtable, void* function) {
        DWORD protection = 0;
        if (!VirtualProtect(&vtable[g_slot], sizeof(void*), PAGE_READWRITE, &protection)) return false;
        InterlockedExchangePointer(&vtable[g_slot], function);
        VirtualProtect(&vtable[g_slot], sizeof(void*), protection, &protection);
        return true;
    }

    // Controller classes that override ReplicateMove keep their own. A class
    // whose slot was restored is patched again.
    void PatchTableOf(const APlayerController* controller) {
        auto* const hook = reinterpret_cast<void*>(LimitedReplicateMove);
        void** const vtable = *reinterpret_cast<void** const*>(controller);
        if (!InImage(vtable)) return;
        if (OriginalFor(controller)) {
            if (vtable[g_slot] != hook) WriteSlot(vtable, hook);
            return;
        }
        if (!g_slot) g_slot = FindSlot(vtable);
        if (!g_slot || vtable[g_slot] != g_replicateMove || g_tableCount == g_tables.size()) return;
        g_tables[g_tableCount++] = {vtable, reinterpret_cast<ReplicateMoveFunction>(g_replicateMove)};
        WriteSlot(vtable, hook);
    }
} // namespace

namespace MoveReplication {
    void Update() {
        const APlayerController* controller = GameContext::LocalController;
        if (!controller || !Lookup()) return;
        PatchTableOf(controller);
    }
} // namespace MoveReplication
