#include "LocalActors.h"

#include <atomic>

#include "SDK.hpp"
#include "src/Game/GameContext.h"

namespace {
    // Only compared, never dereferenced.
    std::atomic<const AActor*> g_pawn{nullptr};
    std::atomic<const AActor*> g_controller{nullptr};
    std::atomic<const AActor*> g_viewTarget{nullptr};

    bool IsLocal(const AActor* actor) {
        return actor && (actor == g_pawn.load(std::memory_order_relaxed) || actor == g_controller.load(std::memory_order_relaxed) || actor == g_viewTarget.load(std::memory_order_relaxed));
    }
} // namespace

namespace LocalActors {
    void Refresh() {
        const APlayerController* controller = GameContext::LocalController;
        g_pawn.store(GameContext::LocalPawn, std::memory_order_relaxed);
        g_controller.store(controller, std::memory_order_relaxed);
        g_viewTarget.store(controller ? controller->ViewTarget : nullptr, std::memory_order_relaxed);
    }

    bool Owns(const AActor* actor) {
        return IsLocal(actor) || IsLocal(actor->Owner) || IsLocal(actor->Instigator) || IsLocal(actor->Base);
    }
} // namespace LocalActors
