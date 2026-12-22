#include "AnimationLimiter.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <intrin.h>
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

    // ==================== Bounds of meshes that kept their pose ====================
    // Whenever a skeletal mesh moves, the engine works its bounds out again
    // from every body of its physics asset: 4% of the game thread in a match,
    // for every character on every frame. A mesh that has not been animated,
    // turned, or scaled since keeps its shape, so its bounds only move with
    // it: the last box is carried along with the mesh, and worked out again
    // after kBoundsSeconds at the latest.
    using UpdateBounds = void (*)(USkeletalMeshComponent*);

    constexpr char kUpdateBoundsPattern[] = "40 55 53 48 8D 6C 24 B8 48 81 EC 48 01 00 00 48 8B D9 48 8B 0D ? ? ? ? E8 ? ? ? ? 85 C0 74 1F 83 BB E4 04 00 00 05 7E 16 48 8B 43 78 48 85 C0 74 0D 80 B8 BC 00 00 00 0A 0F 84";
    constexpr double kBoundsSeconds = 1.0 / 30.0;
    constexpr int kBoundsSlotBits = 11;
    constexpr std::size_t kSampledBones = 8;
    constexpr std::uint64_t kMix = 0x9E3779B97F4A7C15ull;
    static_assert(sizeof(FBoneAtom) == 4 * sizeof(std::uint64_t));
    static_assert(offsetof(USkeletalMeshComponent, Bounds) == 0xA0);
    static_assert(offsetof(USkeletalMeshComponent, LocalToWorld) == 0xD0);
    static_assert(offsetof(USkeletalMeshComponent, ParentAnimComponent) == 0x3A8);
    static_assert(offsetof(FMatrix, WPlane) == 12 * sizeof(float));

    // One per mesh, found by its address; two meshes that share a slot take
    // it from each other and get the engine's bounds. Ticks and bounds
    // updates run on the game thread and on its helpers.
    struct alignas(64) PoseBounds {
        std::atomic_flag busy;
        const USkeletalMeshComponent* mesh = nullptr;
        // A new number whenever the mesh is animated or takes the slot.
        std::uint64_t pose = 0;
        // The mesh's pose, and that of the mesh whose bones it follows, that
        // the box below was worked out for; zero for none.
        std::uint64_t boxPose = 0;
        std::uint64_t boxParentPose = 0;
        // The followed mesh's pose at this mesh's last animated tick.
        std::uint64_t tickParentPose = 0;
        // BoundsInputs the box was worked out from.
        std::uint64_t inputs = 0;
        double seconds = 0.0;
        // Bounds origin from the mesh's position.
        float offset[3]{};
        FVector extent{};
        float radius = 0.f;
        // The mesh's turn and scale the box was worked out for.
        float axes[12]{};
    };

    class SlotLock {
    public:
        explicit SlotLock(PoseBounds& slot) : slot_(slot) {
            while (slot_.busy.test_and_set(std::memory_order_acquire))
                _mm_pause();
        }
        ~SlotLock() {
            slot_.busy.clear(std::memory_order_release);
        }
        SlotLock(const SlotLock&) = delete;
        SlotLock& operator=(const SlotLock&) = delete;

    private:
        PoseBounds& slot_;
    };

    UpdateBounds g_originalUpdateBounds = nullptr;
    bool g_boundsLookupDone = false;
    std::atomic<bool> g_carryBounds{false};
    std::atomic<std::uint64_t> g_poses{0};
    PoseBounds g_poseBounds[std::size_t{1} << kBoundsSlotBits];

    PoseBounds& BoundsSlot(const USkeletalMeshComponent* mesh) {
        return g_poseBounds[((reinterpret_cast<std::uintptr_t>(mesh) >> 4) * kMix) >> (64 - kBoundsSlotBits)];
    }

    std::uint64_t NewPose() {
        return g_poses.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    // Zero for a mesh without a slot.
    std::uint64_t PoseOf(const USkeletalMeshComponent* mesh) {
        PoseBounds& slot = BoundsSlot(mesh);
        SlotLock lock(slot);
        return slot.mesh == mesh ? slot.pose : 0;
    }

    // Before the engine animates the mesh. A mesh that follows another's
    // bones takes them over in its own tick, and only changes when that
    // mesh did.
    void PoseChanges(const USkeletalMeshComponent* mesh) {
        if (!g_carryBounds.load(std::memory_order_relaxed)) return;
        const USkeletalMeshComponent* parent = mesh->ParentAnimComponent;
        const std::uint64_t parentPose = parent ? PoseOf(parent) : 0;
        PoseBounds& slot = BoundsSlot(mesh);
        SlotLock lock(slot);
        if (slot.mesh != mesh || (parentPose && slot.tickParentPose == parentPose)) return;
        slot.tickParentPose = parentPose;
        slot.pose = NewPose();
    }

    // Whether the engine measures the mesh from the bodies of a physics
    // asset. It gives a hidden mesh, and one set to fixed bounds, its
    // skeleton's box, and one set to its parent's bounds a copy of them, all
    // for next to nothing; a thrown body it measures as the bodies fall.
    bool MeasuredFromBodies(const USkeletalMeshComponent* mesh, const USkeletalMeshComponent* parent) {
        const AActor* owner = mesh->Owner;
        if (owner && owner->Physics == EPhysics::PHYS_RigidBody) return false;
        const bool hidden = mesh->HiddenGame || (owner && owner->bHidden && !mesh->bIgnoreOwnerHidden);
        if ((hidden && !mesh->bCastHiddenShadow) || mesh->bComponentUseFixedSkelBounds) return false;
        if (!parent) return mesh->PhysicsAsset != nullptr;
        return !parent->bComponentUseFixedSkelBounds && !mesh->bUseBoundsFromParentAnimComponent && (mesh->PhysicsAsset || parent->PhysicsAsset);
    }

    std::uint64_t Mixed(const std::uint64_t inputs, const std::uint64_t value) {
        return (inputs ^ value) * kMix;
    }

    std::uint64_t MixedBones(std::uint64_t inputs, const USkeletalMeshComponent* mesh) {
        const std::size_t count = mesh->SpaceBases.Num();
        inputs = Mixed(inputs, count);
        const std::size_t step = (std::max)(count / kSampledBones, std::size_t{1});
        for (std::size_t bone = 0; bone < count; bone += step) {
            std::uint64_t words[sizeof(FBoneAtom) / sizeof(std::uint64_t)];
            std::memcpy(words, &mesh->SpaceBases[bone], sizeof(words));
            for (const std::uint64_t word : words)
                inputs = Mixed(inputs, word);
        }
        return inputs;
    }

    // What the measured box depends on besides the mesh's pose number, turn,
    // and scale. The game also sets a pose outside the mesh's tick, as when
    // a body is put back on its feet; that shows in the bones themselves.
    std::uint64_t BoundsInputs(const USkeletalMeshComponent* mesh, const USkeletalMeshComponent* parent) {
        std::uint64_t inputs = Mixed(reinterpret_cast<std::uintptr_t>(mesh->SkeletalMesh), reinterpret_cast<std::uintptr_t>(mesh->PhysicsAsset));
        inputs = MixedBones(Mixed(inputs, mesh->bHasValidBodies), mesh);
        if (parent) inputs = MixedBones(Mixed(inputs, reinterpret_cast<std::uintptr_t>(parent->PhysicsAsset)), parent);
        return inputs;
    }

    void CarriedUpdateBounds(USkeletalMeshComponent* mesh) {
        // A mesh that follows another's bones changes shape with that one.
        const USkeletalMeshComponent* parent = mesh->ParentAnimComponent;
        if (!g_carryBounds.load(std::memory_order_relaxed) || !MeasuredFromBodies(mesh, parent)) {
            g_originalUpdateBounds(mesh);
            return;
        }
        const std::uint64_t parentPose = parent ? PoseOf(parent) : 0;
        const FPlane& position = mesh->LocalToWorld.WPlane;
        const std::uint64_t inputs = BoundsInputs(mesh, parent);
        const double now = g_frameSeconds.load(std::memory_order_relaxed);
        PoseBounds& slot = BoundsSlot(mesh);
        std::uint64_t pose = 0;
        {
            SlotLock lock(slot);
            if (slot.mesh != mesh) {
                slot.mesh = mesh;
                slot.pose = NewPose();
                slot.boxPose = 0;
                slot.tickParentPose = 0;
            }
            pose = slot.pose;
            const bool samePose = slot.boxPose == pose && (!parent || parentPose) && slot.boxParentPose == parentPose;
            if (samePose && slot.inputs == inputs && now - slot.seconds < kBoundsSeconds && std::memcmp(slot.axes, &mesh->LocalToWorld, sizeof(slot.axes)) == 0) {
                mesh->Bounds.Origin.X = position.X + slot.offset[0];
                mesh->Bounds.Origin.Y = position.Y + slot.offset[1];
                mesh->Bounds.Origin.Z = position.Z + slot.offset[2];
                mesh->Bounds.BoxExtent = slot.extent;
                mesh->Bounds.SphereRadius = slot.radius;
                return;
            }
        }
        g_originalUpdateBounds(mesh);
        SlotLock lock(slot);
        // Not if the slot went to another mesh or the mesh was animated meanwhile.
        if (slot.mesh != mesh || slot.pose != pose) return;
        slot.boxPose = pose;
        slot.boxParentPose = parentPose;
        slot.inputs = inputs;
        slot.offset[0] = mesh->Bounds.Origin.X - position.X;
        slot.offset[1] = mesh->Bounds.Origin.Y - position.Y;
        slot.offset[2] = mesh->Bounds.Origin.Z - position.Z;
        slot.extent = mesh->Bounds.BoxExtent;
        slot.radius = mesh->Bounds.SphereRadius;
        std::memcpy(slot.axes, &mesh->LocalToWorld, sizeof(slot.axes));
        slot.seconds = now;
    }

    void LimitedTick(USkeletalMeshComponent* mesh, const float delta) {
        const AActor* owner = mesh->Owner;
        const float interval = owner && delta > 0.f ? HeldInterval(mesh, owner) : 0.f;
        if (interval <= 0.f) {
            PoseChanges(mesh);
            g_originalTick(mesh, delta);
            return;
        }
        const float sinceUpdate = mesh->ComponentDroppedDeltaTime + delta;
        if (IntervalSchedule::UpdatedThisInterval(owner, g_frameSeconds.load(std::memory_order_relaxed), interval, sinceUpdate)) {
            mesh->ComponentDroppedDeltaTime = sinceUpdate;
            return;
        }
        PoseChanges(mesh);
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

    void HookBounds() {
        if (g_boundsLookupDone) return;
        g_boundsLookupDone = true;
        g_originalUpdateBounds = reinterpret_cast<UpdateBounds>(ModuleScanner::FindPattern(kUpdateBoundsPattern, L"Paladins.exe"));
        if (!g_originalUpdateBounds) return;
        DetourTransaction transaction("Performance mesh bounds", DetourTransaction::Threads::All);
        transaction.Attach(&g_originalUpdateBounds, CarriedUpdateBounds);
        if (!transaction.Commit()) g_originalUpdateBounds = nullptr;
    }
} // namespace

namespace AnimationLimiter {
    void Update(const float updatesPerSecond, const bool outOfSight, const float hiddenBodyUpdatesPerSecond, const bool reuseBounds, const bool inMatch) {
        const bool limit = updatesPerSecond > 0.f || outOfSight || hiddenBodyUpdatesPerSecond > 0.f;
        if (limit && !HookTick()) {
            g_status.store(Status::Unsupported, std::memory_order_relaxed);
            return;
        }
        // Only a mesh whose ticks are held keeps its pose between frames.
        if (limit && reuseBounds) HookBounds();
        g_carryBounds.store(limit && reuseBounds && inMatch && g_originalUpdateBounds, std::memory_order_relaxed);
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
