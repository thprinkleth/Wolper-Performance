#include "Sight.h"

#include <atomic>

#include "SDK.hpp"
#include "src/Game/GameContext.h"

namespace {
    // Long enough to bridge the frames between a turn and the draws that
    // follow it.
    constexpr float kRecentSeconds = 0.25f;
    static_assert(offsetof(AWorldInfo, TimeSeconds) == 0x4EC);

    std::atomic<float> g_worldSeconds{0.f};
} // namespace

namespace Sight {
    void Refresh() {
        const AWorldInfo* world = GameContext::WorldInfo;
        g_worldSeconds.store(world ? world->TimeSeconds : 0.f, std::memory_order_relaxed);
    }

    bool Seen(const float lastRenderTime, const float ownerLastRenderTime) {
        const float drawn = lastRenderTime > 0.f ? lastRenderTime : ownerLastRenderTime;
        return drawn <= 0.f || g_worldSeconds.load(std::memory_order_relaxed) - drawn < kRecentSeconds;
    }
} // namespace Sight
