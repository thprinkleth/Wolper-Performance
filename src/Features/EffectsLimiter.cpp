#include "EffectsLimiter.h"

#include <atomic>
#include <windows.h>

#include "IntervalSchedule.h"
#include "LocalActors.h"
#include "SDK.hpp"
#include "Sight.h"
#include "src/Hooks/DetourTransaction.h"
#include "src/Platform/ModuleScanner.h"

namespace {
    using EffectsLimiter::Status;

    // UParticleSystemComponent::Tick (0x140a6e530, shared by the game's own
    // particle component) moves, spawns, and kills every particle of a
    // system and hands the result to the graphics thread; a match capture
    // showed 2.2% of the game thread there. LimitedTick skips calls for other
    // actors' systems out of sight (30 Hz) and optionally decorative map
    // emitters (AEmitter, 15 Hz), passing accumulated time so effects keep
    // their speed and density while combat effects stay full rate.
    constexpr char kTickPattern[] = "48 8B C4 55 56 57 41 54 41 55 41 56 41 57 48 8D 6C 24 A0 48 81 EC 60 01 00 00 48 C7 44 24 70 FE FF FF FF 48 89 58 10 0F 29 70 B8 0F 29 78 A8 44 0F 29 40 98 44 0F 29 48 88 44 0F 29 90 78 FF FF FF 44 0F 29 98 68 FF FF FF 44 0F 29 A0 58 FF FF FF 44 0F 29 A8 48 FF FF FF 44 0F 29 B0 38 FF FF FF 44 0F 29 B8 28 FF FF FF 44 0F 28 F9 48 8B F1 0F 57 C0 F2 0F 11 85 B0 00 00 00 45 33 F6 48 8B 05 ? ? ? ? 48 85 C0 75 ? E8 ? ? ? ? 85 C0 75 ? 8D 50 08 B9 A8 00 00 00 E8";
    constexpr float kAmbientMapEffectsPerSecond = 15.f;
    static_assert(offsetof(UActorComponent, Owner) == 0x78);
    using ParticleTick = void (*)(UParticleSystemComponent*, float);

    ParticleTick g_originalTick = nullptr;
    IntervalSchedule::Skipper g_skipper;
    IntervalSchedule::Skipper g_ambientSkipper;
    std::atomic<bool> g_limitAmbient{false};
    std::atomic<UClass*> g_emitterClass{nullptr};
    std::atomic<Status> g_status{Status::Off};

    // Game thread.
    bool g_lookupDone = false;
    bool g_hooked = false;

    bool IsAmbientMapEmitter(const AActor* owner) {
        UClass* const emitterClass = g_emitterClass.load(std::memory_order_relaxed);
        if (!emitterClass) return false;
        // Exact class or subclass of AEmitter (placed decorative map particles,
        // never pawns, weapons, or projectiles).
        for (const UStruct* cls = owner->Class; cls; cls = static_cast<const UStruct*>(cls->SuperField)) {
            if (cls == emitterClass) return true;
        }
        return false;
    }

    void LimitedTick(UParticleSystemComponent* system, float delta) {
        const AActor* owner = system->Owner;
        if (owner && !LocalActors::Owns(owner)) {
            if (g_limitAmbient.load(std::memory_order_relaxed) && IsAmbientMapEmitter(owner)) {
                if (g_ambientSkipper.Skip(system, delta, true)) return;
            } else if (g_skipper.Skip(system, delta, Sight::Seen(system->LastRenderTime, owner->LastRenderTime))) {
                return;
            }
        }
        g_originalTick(system, delta);
    }

    bool HookTick() {
        if (g_lookupDone) return g_hooked;
        g_lookupDone = true;
        g_originalTick = reinterpret_cast<ParticleTick>(ModuleScanner::FindPattern(kTickPattern, L"Paladins.exe"));
        if (!g_originalTick) return false;
        DetourTransaction transaction("Performance particle tick", DetourTransaction::Threads::All);
        transaction.Attach(&g_originalTick, LimitedTick);
        g_hooked = transaction.Commit();
        return g_hooked;
    }
} // namespace

namespace EffectsLimiter {
    // Visible combat effects always update every frame; slowing them made
    // fights hard to read. Decorative map emitters (AEmitter) can be paced
    // independently.
    void Update(const bool outOfSight, const bool ambientMapEffects, const bool inMatch) {
        const bool any = outOfSight || ambientMapEffects;
        if (any && !HookTick()) {
            g_status.store(Status::Unsupported, std::memory_order_relaxed);
            return;
        }
        if (ambientMapEffects && !g_emitterClass.load(std::memory_order_relaxed)) {
            g_emitterClass.store(AEmitter::StaticClass(), std::memory_order_relaxed);
        }
        g_limitAmbient.store(ambientMapEffects && inMatch, std::memory_order_relaxed);
        g_skipper.BeginFrame(0.f, outOfSight && inMatch ? 1.f / Sight::kUpdatesPerSecond : 0.f);
        g_ambientSkipper.BeginFrame(ambientMapEffects && inMatch ? 1.f / kAmbientMapEffectsPerSecond : 0.f, 0.f);
        g_status.store(!any ? Status::Off : inMatch ? Status::Active : Status::Waiting, std::memory_order_relaxed);
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_relaxed);
    }
} // namespace EffectsLimiter
