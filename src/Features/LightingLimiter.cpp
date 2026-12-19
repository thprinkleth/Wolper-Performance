#include "LightingLimiter.h"

#include <atomic>
#include <cstdint>
#include <windows.h>

#include "IntervalSchedule.h"
#include "LocalActors.h"
#include "SDK.hpp"
#include "Sight.h"
#include "src/Hooks/DetourTransaction.h"
#include "src/Platform/ModuleScanner.h"

namespace {
    using LightingLimiter::Status;

    // Every character, weapon, projectile, and deployable carries a dynamic
    // light environment whose tick blends its lighting toward the
    // surroundings and, while the lighting changes, as it does for anything
    // moving, rebuilds its lights for the graphics thread. A match capture
    // showed 2.4% of the game thread there, much of it handing those updates
    // to the graphics thread.
    //
    // The dynamic and particle light environment ticks (0x1402a7130,
    // 0x1402a71d0) both end in a call to the shared state tick
    // (0x1402a6970, FDynamicLightEnvironmentState::Tick), whose state starts
    // with its component. LimitedStateTick skips calls for components of
    // other actors and passes the skipped time to the next one, so lighting
    // still blends at the game's speed.
    constexpr char kComponentTickPattern[] = "40 53 48 83 EC 30 0F 29 74 24 20 48 8B D9 0F 28 F1 E8 ? ? ? ? F6 83 88 00 00 00 01 74 ? F6 83 80 00 00 00 04 75 ? F7 83 FC 00 00 00 00 02 00 00 74 ? 80 BB 84 00 00 00 04 74 ? B2 04 48 8B CB E8 ? ? ? ? 48 8B 8B A8 00 00 00 0F 28 CE E8";
    constexpr std::size_t kStateTickCall = 0x51;
    static_assert(offsetof(UDynamicLightEnvironmentComponent, State) == 0xA8);
    static_assert(offsetof(UActorComponent, Owner) == 0x78);

    struct LightEnvironmentState {
        UDynamicLightEnvironmentComponent* component;
    };
    using StateTick = void (*)(LightEnvironmentState*, float);

    StateTick g_originalTick = nullptr;
    IntervalSchedule::Skipper g_skipper;
    std::atomic<Status> g_status{Status::Off};

    // Game thread.
    bool g_lookupDone = false;
    bool g_hooked = false;

    void LimitedStateTick(LightEnvironmentState* state, float delta) {
        const UDynamicLightEnvironmentComponent* component = state->component;
        const AActor* owner = component ? component->Owner : nullptr;
        // A light environment draws nothing itself; its actor's time counts.
        if (owner && !LocalActors::Owns(owner) && g_skipper.Skip(component, delta, Sight::Seen(owner->LastRenderTime, 0.f))) return;
        g_originalTick(state, delta);
    }

    // The pattern matches both component ticks; either leads to the state tick.
    StateTick FindStateTick() {
        const BYTE* componentTick = ModuleScanner::FindPattern(kComponentTickPattern, L"Paladins.exe");
        if (!componentTick) return nullptr;
        const BYTE* call = componentTick + kStateTickCall;
        return reinterpret_cast<StateTick>(const_cast<BYTE*>(call + 5 + *reinterpret_cast<const std::int32_t*>(call + 1)));
    }

    bool HookTick() {
        if (g_lookupDone) return g_hooked;
        g_lookupDone = true;
        g_originalTick = FindStateTick();
        if (!g_originalTick) return false;
        DetourTransaction transaction("Performance lighting tick", DetourTransaction::Threads::All);
        transaction.Attach(&g_originalTick, LimitedStateTick);
        g_hooked = transaction.Commit();
        return g_hooked;
    }
} // namespace

namespace LightingLimiter {
    void Update(const float updatesPerSecond, const bool outOfSight, const bool inMatch) {
        const bool limit = updatesPerSecond > 0.f || outOfSight;
        if (limit && !HookTick()) {
            g_status.store(Status::Unsupported, std::memory_order_relaxed);
            return;
        }
        g_skipper.BeginFrame(updatesPerSecond > 0.f && inMatch ? 1.f / updatesPerSecond : 0.f, outOfSight && inMatch ? 1.f / Sight::kUpdatesPerSecond : 0.f);
        g_status.store(!limit ? Status::Off : inMatch ? Status::Active : Status::Waiting, std::memory_order_relaxed);
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_relaxed);
    }
} // namespace LightingLimiter
