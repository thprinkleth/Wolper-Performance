#include "PerformanceState.h"

#include <algorithm>
#include <iterator>

#include "Features/Proton.h"

namespace PerformanceProduct {
    State state;

    namespace {
        // Minimal is only the dedicated cores, the option with by far the largest
        // gain in testing. Recommended adds the options that change nothing the
        // player sees and leave other programs alone, the HUD's redraw options
        // among them; HUD, animation, and lighting rates stay at every frame in
        // every profile. Maximum adds everything else that raises FPS: it moves
        // the user's other programs, simplifies effects, and uses the faster
        // allocator.
        // No profile uses fast thread wake-up (worse lows in match records), the
        // threading switches (no gain in testing), Modern display mode (lower
        // input delay, not FPS), High priority (can stutter streams or Discord),
        // or keeps textures loaded (doubles the game's memory).
        BoostSettings BasePreset(const BoostProfile profile) {
            switch (profile) {
                case BoostProfile::Minimal:
                    return {
                        .dedicatedCore = true,
                        .dedicatedRenderCore = true,
                    };
                case BoostProfile::Recommended:
                    return {
                        .dedicatedCore = true,
                        .dedicatedRenderCore = true,
                        .cacheCores = true,
                        .hudAtScreenRate = true,
                        .reuseUnchangedHud = true,
                        .reuseHudPicture = true,
                        .outOfSight = true,
                        .reuseBounds = true,
                        .memoryCleanup = MemoryCleanup::Smart,
                        .fasterCleanup = true,
                        .fasterDecals = true,
                        .gamePriority = GamePriority::AboveNormal,
                        .fullSpeedInBackground = true,
                        .gameScheduling = true,
                        .holdProcessor = true,
                        .backgroundUsageChecks = true,
                        .fewerPopupChecks = true,
                        .fewerBackgroundUpdates = true,
                        .fewerHelperJobs = true,
                        .scriptCallCache = true,
                        .scriptVariables = true,
                        .fasterControllerPolling = true,
                        .fewerServerLookups = true,
                        .fasterGpuSync = true,
                        .d3d11StateCache = true,
                        .spinLocks = true,
                        .renderHandOff = true,
                        .lowLatency = true,
                    };
                case BoostProfile::Maximum:
                    return {
                        .dedicatedCore = true,
                        .dedicatedRenderCore = true,
                        .cacheCores = true,
                        .clearReservedCores = true,
                        .hudAtScreenRate = true,
                        .reuseUnchangedHud = true,
                        .reuseHudPicture = true,
                        .outOfSight = true,
                        .ownHiddenBody = true,
                        .reuseBounds = true,
                        .ambientMapEffects = true,
                        .stripVisualClutter = true,
                        .skipDepthPrePass = true,
                        .memoryCleanup = MemoryCleanup::Smart,
                        .fasterCleanup = true,
                        .fasterDecals = true,
                        .fastAllocator = true,
                        .gamePriority = GamePriority::AboveNormal,
                        .fullSpeedInBackground = true,
                        .gameScheduling = true,
                        .holdProcessor = true,
                        .backgroundUsageChecks = true,
                        .fewerPopupChecks = true,
                        .fewerBackgroundUpdates = true,
                        .fewerHelperJobs = true,
                        .scriptCallCache = true,
                        .scriptVariables = true,
                        .fasterControllerPolling = true,
                        .fewerServerLookups = true,
                        .fasterGpuSync = true,
                        .d3d11StateCache = true,
                        .spinLocks = true,
                        .renderHandOff = true,
                        .lowLatency = true,
                    };
                default:
                    return {};
            }
        }
    } // namespace

    BoostSettings BoostPreset(const BoostProfile profile) {
        BoostSettings boost = BasePreset(profile);
        Proton::Adapt(boost, profile);
        return boost;
    }

    float UpdatesPerSecond(const UpdateRate rate, const unsigned monitorHertz) {
        constexpr unsigned kAssumedHertz = 60;
        constexpr float kDivisors[] = {0.f, 1.f, 2.f, 4.f};
        const int index = static_cast<int>(rate);
        if (index < 0 || index >= static_cast<int>(std::size(kDivisors))) return 0.f;
        const float divisor = kDivisors[index];
        if (divisor == 0.f) return 0.f;
        return static_cast<float>(monitorHertz ? monitorHertz : kAssumedHertz) / divisor;
    }

    // What the hidden body's animation triggers, such as footsteps, then comes
    // no later than it does at 120 FPS.
    float HiddenBodyUpdatesPerSecond(const unsigned monitorHertz) {
        constexpr unsigned kFewestUpdates = 120;
        return static_cast<float>((std::max)(monitorHertz, kFewestUpdates));
    }

    BoostProfile SavedBoostProfile(const int value, const BoostProfile retired) {
        switch (value) {
            case 1:
            case 2:
                return retired;
            case static_cast<int>(BoostProfile::Maximum):
            case static_cast<int>(BoostProfile::Custom):
            case static_cast<int>(BoostProfile::Recommended):
            case static_cast<int>(BoostProfile::Minimal):
                return static_cast<BoostProfile>(value);
            default:
                return BoostProfile::Off;
        }
    }
} // namespace PerformanceProduct
