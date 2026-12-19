#include "AnimationLimiter.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <iterator>
#include <windows.h>

#include "IntervalSchedule.h"
#include "LocalActors.h"
#include "SDK.hpp"
#include "Sight.h"
#include "src/Hooks/DetourTransaction.h"
#include "src/Platform/ModuleScanner.h"

namespace {
    using AnimationLimiter::Status;

    using MeshTick = void (*)(USkeletalMeshComponent*, float);

    constexpr char kTickPattern[] = "48 8B C4 53 55 56 57 41 54 41 56 41 57 48 81 EC 00 01 00 00 48 8B D9 48 8B 0D ? ? ? ? 0F 29 70 B8 0F 29 78 A8 33 D2 0F 28 F9 E8 ? ? ? ? 33 FF 48 8B E8 44 8D 67 01 F3 0F 10 35 ? ? ? ? 48 85 C0 74 17 F3 0F 10 80 EC 04 00 00 8B CF F3 0F 5C C6 0F 2F 83 44 02 00 00 73 03 41 8B CC 81 A3 00 05 00 00 FF EF FF FF 48 8B 83 9C 02 00 00 41 23 CC C1 E1 0C 48 8B F3 89 BB E8 04 00 00";
    constexpr BYTE kAddDroppedTime[] = {0xF3, 0x0F, 0x58, 0xBB, 0xAC, 0x07, 0x00, 0x00};
    // inc [mesh + TickCount], then add eax, [actor + SkelMeshCompTickTag]:
    // the count the engine's tick optimization divides.
    constexpr BYTE kCountTick[] = {0xFF, 0x83, 0x9C, 0x07, 0x00, 0x00};
    constexpr BYTE kAddActorTag[] = {0x03, 0x82, 0xF4, 0x00, 0x00, 0x00};
    constexpr std::size_t kTickSearchBytes = 0x600;
    static_assert(offsetof(USkeletalMeshComponent, ComponentDroppedDeltaTime) == 0x7AC);
    static_assert(offsetof(USkeletalMeshComponent, TickCount) == 0x79C);
    static_assert(offsetof(USkeletalMeshComponent, AttachedToSkelComponent) == 0x29C);
    static_assert(offsetof(AActor, SkelMeshCompTickTag) == 0xF4);

    MeshTick g_originalTick = nullptr;
    bool g_lookupDone = false;
    bool g_hooked = false;
    // Whether the tick counts as RunWholeTick expects. Set before the hook.
    bool g_canRunWholeTicks = false;
    std::atomic<Status> g_status{Status::Off};
    std::atomic<float> g_interval{0.f};
    // Interval for meshes out of sight, never shorter than g_interval.
    std::atomic<float> g_unseenInterval{0.f};
    // In first person the game hides the player's own third-person body
    // (HiddenGame on its meshes) and still animates it every frame: about 400
    // bones, against 170 for the arms and weapon in view. This is the
    // interval for those hidden meshes; whatever else the player owns updates
    // every frame.
    std::atomic<float> g_ownHiddenInterval{0.f};
    std::atomic<double> g_frameSeconds{0.0};
    // Wall-clock length of the last frame.
    std::atomic<float> g_frameStep{0.f};

    bool HasPointer(const FPointer& pointer) {
        return *reinterpret_cast<void* const*>(&pointer) != nullptr;
    }

    bool BlocksMovement(const USkeletalMeshComponent* mesh, const AActor* owner) {
        return mesh->bAttached && owner->bCollideActors && mesh->BlockNonZeroExtent && (owner->CollisionComponent == mesh || mesh->AlwaysCheckCollision);
    }

    bool CanDropTick(const USkeletalMeshComponent* mesh, const AActor* owner) {
        if (owner->Physics == EPhysics::PHYS_RigidBody) return false;
        const USkeletalMesh* skeleton = mesh->SkeletalMesh;
        if (!mesh->bRequiredBonesUpToDate || !skeleton || skeleton->RefSkeleton.Num() != mesh->LocalAtoms.Num() || skeleton->RefSkeleton.Num() != mesh->SpaceBases.Num()) return false;
        if (mesh->RootMotionMode != ERootMotionMode::RMM_Ignore || mesh->PreviousRMM != ERootMotionMode::RMM_Ignore || mesh->RootMotionRotationMode != ERootMotionRotationMode::RMRM_Ignore) return false;
        if (mesh->bForceRefpose != mesh->bOldForceRefPose) return false;
        if (HasPointer(mesh->ClothSim) || HasPointer(mesh->SoftBodySim) || HasPointer(mesh->ApexClothing)) return false;
        return !BlocksMovement(mesh, owner);
    }

    // Zero for a mesh that updates every frame.
    float IntervalFor(const USkeletalMeshComponent* mesh, const AActor* owner) {
        if (LocalActors::Owns(owner)) return mesh->HiddenGame && !mesh->bCastHiddenShadow ? g_ownHiddenInterval.load(std::memory_order_relaxed) : 0.f;
        const bool seen = Sight::Seen(mesh->LastRenderTime, owner->LastRenderTime);
        return (seen ? g_interval : g_unseenInterval).load(std::memory_order_relaxed);
    }

    // The interval the mesh's ticks are held to, or zero to leave them alone.
    //
    // The engine has a tick optimization of its own for most characters'
    // meshes (bUseTickOptimization): by distance and by how long a mesh went
    // undrawn, it animates the mesh on one tick in two to four and blends the
    // ticks between, still every frame. Such a mesh is taken over only where
    // that leaves it fewer updates than the engine gives it.
    float HeldInterval(const USkeletalMeshComponent* mesh, const AActor* owner) {
        const float interval = IntervalFor(mesh, owner);
        if (interval <= 0.f || !CanDropTick(mesh, owner)) return 0.f;
        const int engineDrops = mesh->SkipRateForTickAnimNodesAndGetBoneAtoms;
        if (engineDrops <= 1) return interval;
        return g_canRunWholeTicks && interval > static_cast<float>(engineDrops) * g_frameStep.load(std::memory_order_relaxed) ? interval : 0.f;
    }

    // The engine picks the ticks its optimization animates by a count of the
    // mesh's ticks plus a number of the actor the mesh hangs on. A count that
    // cancels that number makes this tick one of them, so a mesh held to an
    // interval gets a whole update each time.
    void RunWholeTick(USkeletalMeshComponent* mesh, const float delta) {
        const USkeletalMeshComponent* root = mesh->AttachedToSkelComponent ? mesh->AttachedToSkelComponent : mesh;
        mesh->TickCount = -1 - (root->Owner ? root->Owner->SkelMeshCompTickTag : 0);
        g_originalTick(mesh, delta);
    }

    void LimitedTick(USkeletalMeshComponent* mesh, const float delta) {
        const AActor* owner = mesh->Owner;
        const float interval = owner && delta > 0.f ? HeldInterval(mesh, owner) : 0.f;
        if (interval <= 0.f) {
            g_originalTick(mesh, delta);
            return;
        }
        const float sinceUpdate = mesh->ComponentDroppedDeltaTime + delta;
        if (IntervalSchedule::UpdatedThisInterval(owner, g_frameSeconds.load(std::memory_order_relaxed), interval, sinceUpdate)) {
            mesh->ComponentDroppedDeltaTime = sinceUpdate;
            return;
        }
        RunWholeTick(mesh, delta);
    }

    template<std::size_t Size>
    bool TickHas(const BYTE* tick, const BYTE (&bytes)[Size]) {
        const BYTE* end = tick + kTickSearchBytes;
        return std::search(tick, end, std::begin(bytes), std::end(bytes)) != end;
    }

    bool HookTick() {
        if (g_lookupDone) return g_hooked;
        g_lookupDone = true;
        BYTE* tick = ModuleScanner::FindPattern(kTickPattern, L"Paladins.exe");
        if (!tick || !TickHas(tick, kAddDroppedTime)) return false;
        g_canRunWholeTicks = TickHas(tick, kCountTick) && TickHas(tick, kAddActorTag);
        g_originalTick = reinterpret_cast<MeshTick>(tick);
        DetourTransaction transaction("Performance animation tick", DetourTransaction::Threads::All);
        transaction.Attach(&g_originalTick, LimitedTick);
        g_hooked = transaction.Commit();
        return g_hooked;
    }
} // namespace

namespace AnimationLimiter {
    void Update(const float updatesPerSecond, const bool outOfSight, const float hiddenBodyUpdatesPerSecond, const bool inMatch) {
        const bool limit = updatesPerSecond > 0.f || outOfSight || hiddenBodyUpdatesPerSecond > 0.f;
        if (limit && !HookTick()) {
            g_status.store(Status::Unsupported, std::memory_order_relaxed);
            return;
        }
        const double now = IntervalSchedule::Seconds();
        g_frameStep.store(static_cast<float>(now - g_frameSeconds.exchange(now, std::memory_order_relaxed)), std::memory_order_relaxed);
        const float interval = updatesPerSecond > 0.f && inMatch ? 1.f / updatesPerSecond : 0.f;
        g_interval.store(interval, std::memory_order_relaxed);
        g_unseenInterval.store(outOfSight && inMatch ? (std::max)(interval, 1.f / Sight::kUpdatesPerSecond) : interval, std::memory_order_relaxed);
        g_ownHiddenInterval.store(hiddenBodyUpdatesPerSecond > 0.f && inMatch ? 1.f / hiddenBodyUpdatesPerSecond : 0.f, std::memory_order_relaxed);
        g_status.store(!limit ? Status::Off : inMatch ? Status::Active : Status::Waiting, std::memory_order_relaxed);
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_relaxed);
    }
} // namespace AnimationLimiter
