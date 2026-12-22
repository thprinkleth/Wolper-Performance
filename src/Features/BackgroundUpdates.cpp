#include "BackgroundUpdates.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <intrin.h>
#include <memory>
#include <windows.h>

#include "IntervalSchedule.h"
#include "SDK.hpp"
#include "src/Game/GameContext.h"
#include "src/Hooks/DetourTransaction.h"
#include "src/Platform/ModuleScanner.h"

#pragma intrinsic(_ReturnAddress)

namespace {
    using BackgroundUpdates::Status;

    constexpr double kStreamingUpdatesPerSecond = 60.0;
    constexpr double kNavigationUpdatesPerSecond = 60.0;
    constexpr float kSoundUpdatesPerSecond = 120.f;
    constexpr double kDiscordUpdatesPerSecond = 20.0;
    constexpr double kSdkCallbacksPerSecond = 20.0;
    constexpr double kVivoxUpdatesPerSecond = 30.0;

    // Lets a call through once its interval has passed since the last one.
    // Game thread.
    class Pacer {
    public:
        bool Due(const double interval) {
            const double now = IntervalSchedule::Seconds();
            if (now < next_) return false;
            next_ = now + interval;
            return true;
        }

    private:
        double next_ = 0.0;
    };

    template<typename Function>
    bool Hook(const char* name, Function* original, Function detour) {
        if (!*original) return false;
        DetourTransaction transaction(name, DetourTransaction::Threads::All);
        transaction.Attach(original, detour);
        return transaction.Commit();
    }

    // ==================== Texture streaming ====================
    // UGameEngine::Tick calls the streaming managers' update
    // (FStreamingManagerCollection::UpdateResourceStreaming, 0x1404dc0a0)
    // every frame. It gathers the views and takes the texture streamer's next
    // step towards deciding which mip levels to load, partly on a worker
    // thread; a match capture showed 1.3% of the game thread there.
    // LimitedStreaming lets it run 60 times a second with the time of the
    // calls it skipped. Calls that ask to process everything at once, as
    // loading does, always run.
    constexpr char kStreamingPattern[] = "48 89 7C 24 20 41 56 48 83 EC 30 0F 29 74 24 20 45 8B F0 48 8B F9 0F 28 F1 E8 ? ? ? ? 8B 47 24 85 C0 0F 85";
    using StreamingUpdate = void (*)(void* streaming, float delta, std::uint32_t processEverything);

    StreamingUpdate g_originalStreaming = nullptr;
    // Game thread.
    bool g_paceStreaming = false;
    Pacer g_streamingPacer;
    float g_skippedStreamingTime = 0.f;

    void LimitedStreaming(void* streaming, const float delta, const std::uint32_t processEverything) {
        g_skippedStreamingTime += delta;
        if (g_paceStreaming && !processEverything && !g_streamingPacer.Due(1.0 / kStreamingUpdatesPerSecond)) return;
        const float elapsed = g_skippedStreamingTime;
        g_skippedStreamingTime = 0.f;
        g_originalStreaming(streaming, elapsed, processEverything);
    }

    // ==================== Navigation ====================
    // The engine updates the four worlds of its navigation library, the path
    // data bots move on with its moving obstacles, twice a frame
    // (0x1402bac60, from FEngineLoop::Tick and UGameEngine::Tick); a match
    // capture showed 1.4% of the game thread there. In an online match the
    // server runs the bots, so LimitedNavigation lets one update through 60
    // times a second there. The library takes the frame time from the engine
    // itself, so the skipped time is not made up.
    constexpr char kNavigationPattern[] = "48 83 EC 28 33 C9 E8 ? ? ? ? B9 01 00 00 00 E8 ? ? ? ? B9 02 00 00 00 E8 ? ? ? ? B9 03 00 00 00 E8";
    using NavigationUpdate = void (*)();

    NavigationUpdate g_originalNavigation = nullptr;
    // Game thread.
    bool g_paceNavigation = false;
    Pacer g_navigationPacer;

    void LimitedNavigation() {
        if (g_paceNavigation && !g_navigationPacer.Due(1.0 / kNavigationUpdatesPerSecond)) return;
        g_originalNavigation();
    }

    // ==================== Sound positions ====================
    // UAkAudioDevice's update (0x140c887e0) hands Wwise the position of every
    // sound-emitting component every frame through 0x140c87680: its owner's
    // location, or the location of the bone it sits on. A map holds about a
    // thousand of them and most never move; a match capture showed 3.5% of
    // the game thread there. Wwise keeps the last position it was given and
    // only uses it when it mixes its next audio buffer, every 10 to 20 ms.
    // So LimitedSoundPosition hands a component's position over when it
    // changed, at most 120 times a second, and otherwise once every second or
    // two. Sound events and the listener do not go through it.
    //
    // This loop is also where a component gets its first position: registering
    // it (0x140c86da0) only adds it to the device's list and registers its
    // game object with Wwise, and the game posts the component's first sounds
    // in that same frame. A sound that reads its position once, when it
    // starts, then plays from the world's origin if the hand-over is skipped,
    // which misplaced some champions' ability sounds. So a component passes
    // its first updates after every registration.
    constexpr char kSoundLoopPattern[] = "4C 8D 86 8C 00 00 00 48 8D 96 80 00 00 00 4D 8B CF 49 8B CD E8";
    constexpr std::size_t kSoundCallOffset = 20;
    constexpr std::size_t kCallSize = 5;
    constexpr char kSoundRegisterPattern[] = "48 85 D2 0F 84 ? ? ? ? 48 89 54 24 10 57 48 83 EC 50 48 C7 44 24 20 FE FF FF FF 48 89 5C 24 60 48 8B DA 48 8B F9 8B 82 98 00 00 00 A8 02 0F 85 ? ? ? ? 83 C8 02 89 82 98 00 00 00";
    using SoundPosition = void (*)(void* device, const FVector* location, const FRotator* rotation, const void* component);
    using SoundRegister = void (*)(void* device, void* component);

    SoundPosition g_originalSoundPosition = nullptr;
    SoundRegister g_originalSoundRegister = nullptr;
    const void* g_soundLoopReturn = nullptr;
    IntervalSchedule::Skipper g_soundSkipper;
    std::atomic<bool> g_limitSounds{false};
    // Seconds since the hooks went in, refreshed every frame.
    std::atomic<float> g_soundSeconds{0.f};
    double g_soundClockStart = 0.0;

    // What Wwise was last given for a component.
    struct SentPosition {
        const void* component;
        FVector location;
        FRotator rotation;
        float sentAt;
        // When the update loop last came by with it; a destroyed component's
        // slot is free again after kForgetSeconds.
        float seenAt;
        // Hand-overs that pass whatever the position.
        std::uint8_t freshPasses;
    };
    // After a registration: that frame's hand-over and the next.
    constexpr std::uint8_t kFreshPasses = 2;
    constexpr float kRefreshSeconds = 1.f;
    constexpr float kForgetSeconds = 5.f;
    constexpr std::size_t kSentSlots = 4096;
    constexpr std::size_t kSentProbes = 8;
    // Only the update loop touches the table, and the engine never runs two
    // of its passes at once.
    std::unique_ptr<SentPosition[]> g_sent;

    // Registrations the update loop has not seen yet. Registering happens on
    // the game thread while the loop can run on a helper thread, so they
    // reach it through a ring that only the loop reads.
    constexpr std::uint64_t kRegisteredSlots = 64;
    std::array<std::atomic<const void*>, kRegisteredSlots> g_registered{};
    std::atomic<std::uint64_t> g_registeredCount{0};
    SRWLOCK g_registerLock = SRWLOCK_INIT;
    // Update loop only.
    std::uint64_t g_registeredSeen = 0;

    void RegisteredSoundComponent(void* device, void* component) {
        // Noted before the component joins the device's list, so the loop
        // knows of the registration by the time it meets the component.
        AcquireSRWLockExclusive(&g_registerLock);
        const std::uint64_t count = g_registeredCount.load(std::memory_order_relaxed);
        g_registered[count % kRegisteredSlots].store(component, std::memory_order_relaxed);
        g_registeredCount.store(count + 1, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_registerLock);
        g_originalSoundRegister(device, component);
    }

    // The component's slot. A new one starts with one pass, taking the place
    // of a forgotten component or, with none in reach, of another component,
    // whose next position then counts as new too.
    SentPosition& SentSlot(const void* component, const float now) {
        const std::size_t home = static_cast<std::size_t>(((reinterpret_cast<std::uintptr_t>(component) >> 4) * 0x9E3779B97F4A7C15ull) >> 40);
        SentPosition* reusable = nullptr;
        for (std::size_t probe = 0; probe < kSentProbes; ++probe) {
            SentPosition& slot = g_sent[(home + probe) % kSentSlots];
            if (slot.component == component) return slot;
            if (!reusable && (!slot.component || now - slot.seenAt > kForgetSeconds)) reusable = &slot;
        }
        if (!reusable) reusable = &g_sent[home % kSentSlots];
        *reusable = {.component = component, .freshPasses = 1};
        return *reusable;
    }

    void ForgetSentPositions() {
        std::fill_n(g_sent.get(), kSentSlots, SentPosition{});
    }

    void NoteRegistrations(const std::uint64_t count, const float now) {
        if (count - g_registeredSeen > kRegisteredSlots) {
            ForgetSentPositions();
        } else {
            for (std::uint64_t i = g_registeredSeen; i != count; ++i) {
                SentPosition& slot = SentSlot(g_registered[i % kRegisteredSlots].load(std::memory_order_relaxed), now);
                slot.freshPasses = kFreshPasses;
                slot.seenAt = now;
            }
            // Registrations that lapped the ring meanwhile replaced entries
            // before they were read.
            if (g_registeredCount.load(std::memory_order_acquire) - g_registeredSeen > kRegisteredSlots) ForgetSentPositions();
        }
        g_registeredSeen = count;
    }

    // Whether Wwise can keep what it has for the component. Update loop.
    bool KeepsSentPosition(const void* component, const FVector& location, const FRotator& rotation) {
        const float now = g_soundSeconds.load(std::memory_order_relaxed);
        const std::uint64_t registered = g_registeredCount.load(std::memory_order_acquire);
        if (registered != g_registeredSeen) NoteRegistrations(registered, now);
        SentPosition& sent = SentSlot(component, now);
        sent.seenAt = now;
        if (sent.freshPasses > 0) {
            --sent.freshPasses;
        } else {
            // Member by member: the two memcmp calls per component were 1.5%
            // of the game thread in a match.
            const bool moved = sent.location.X != location.X || sent.location.Y != location.Y || sent.location.Z != location.Z || sent.rotation.Pitch != rotation.Pitch || sent.rotation.Yaw != rotation.Yaw || sent.rotation.Roll != rotation.Roll;
            // The refreshes of resting components spread over a second.
            const float refresh = kRefreshSeconds * static_cast<float>(1.0 + IntervalSchedule::IntervalStart(component));
            if (moved ? g_soundSkipper.Skip(component) : now - sent.sentAt < refresh) return true;
        }
        sent.location = location;
        sent.rotation = rotation;
        sent.sentAt = now;
        return false;
    }

    void LimitedSoundPosition(void* device, const FVector* location, const FRotator* rotation, const void* component) {
        if (_ReturnAddress() == g_soundLoopReturn && g_limitSounds.load(std::memory_order_relaxed) && KeepsSentPosition(component, *location, *rotation)) return;
        g_originalSoundPosition(device, location, rotation, component);
    }

    // ==================== Sound occlusion ====================
    // Every frame the player controller's tick (0x1411a1830) checks whether
    // one other character is in line of sight, with up to four traces
    // (0x141250930), and sets that character's OcclusionLOS sound parameter,
    // which muffles what is behind a wall. It takes the characters in turn,
    // one a frame; a match capture showed 2% of the game thread there at 700
    // FPS. LimitedOcclusionCheck runs 240 checks a second, as the game does
    // at 240 FPS.
    constexpr char kOcclusionPattern[] = "40 57 41 56 48 83 EC 48 83 79 0C 00 4C 8B F2 48 8B F9 0F 84 ? ? ? ? 48 8D 8A D8 07 00 00 48 8B 01 FF 50 20";
    constexpr double kOcclusionChecksPerSecond = 240.0;
    using OcclusionCheck = void (*)(void* turn, void* controller);

    OcclusionCheck g_originalOcclusion = nullptr;
    // Game thread.
    bool g_paceOcclusion = false;
    Pacer g_occlusionPacer;

    void LimitedOcclusionCheck(void* turn, void* controller) {
        if (g_paceOcclusion && !g_occlusionPacer.Due(1.0 / kOcclusionChecksPerSecond)) return;
        g_originalOcclusion(turn, controller);
    }

    // ==================== Discord ====================
    // The online subsystem's tick ends by running the Discord SDK's callbacks
    // every frame (0x140d2e030 jumps to the core's run_callbacks); a match
    // capture showed 0.5% of the game thread in the SDK. LimitedDiscord runs
    // them 20 times a second. Nothing waits on their result.
    constexpr char kDiscordPattern[] = "48 8B 05 ? ? ? ? 48 85 C0 74 07 48 8B C8 48 FF 60 08 F3 C3";
    using DiscordCallbacks = int (*)(void* context);

    DiscordCallbacks g_originalDiscord = nullptr;
    // Game thread.
    bool g_paceDiscord = false;
    Pacer g_discordPacer;

    int LimitedDiscord(void* context) {
        if (g_paceDiscord && !g_discordPacer.Due(1.0 / kDiscordUpdatesPerSecond)) return 0;
        return g_originalDiscord(context);
    }

    // ==================== Epic Online Services / Steam / Vivox ====================
    // Like Discord, the EOS SDK (EOS_Platform_Tick), Steamworks
    // (SteamAPI_RunCallbacks), and Vivox voice polling (0x1400ffab0) run on
    // the game thread every single frame. Pacing them to 20–30 Hz in matches
    // avoids 1000 Hz IPC/mutex polling without affecting voice or overlays.
    using EosPlatformTickFn = void (*)(void*);
    using SteamRunCallbacksFn = void (*)();
    using VivoxPollFn = void (*)(void*);

    constexpr char kVivoxPollPattern[] = "48 89 5C 24 08 57 48 83 EC 20 48 8B D9 48 8D 4C 24 38 33 FF 48 89 7C 24 38 E8 ? ? ? ? 48 8B 44 24 38 48 85 C0 74";

    EosPlatformTickFn g_originalEosTick = nullptr;
    SteamRunCallbacksFn g_originalSteamCallbacks = nullptr;
    VivoxPollFn g_originalVivoxPoll = nullptr;
    bool g_paceSdks = false;
    Pacer g_eosPacer;
    Pacer g_steamPacer;
    Pacer g_vivoxPacer;

    void LimitedEosTick(void* platform) {
        if (g_paceSdks && !g_eosPacer.Due(1.0 / kSdkCallbacksPerSecond)) return;
        g_originalEosTick(platform);
    }

    void LimitedSteamCallbacks() {
        if (g_paceSdks && !g_steamPacer.Due(1.0 / kSdkCallbacksPerSecond)) return;
        g_originalSteamCallbacks();
    }

    void LimitedVivoxPoll(void* voice) {
        if (g_paceSdks && !g_vivoxPacer.Due(1.0 / kVivoxUpdatesPerSecond)) return;
        g_originalVivoxPoll(voice);
    }

    template<typename Function>
    Function ExportFromModule(const wchar_t* moduleName, const char* procName) {
        const HMODULE module = GetModuleHandleW(moduleName);
        return module ? reinterpret_cast<Function>(GetProcAddress(module, procName)) : nullptr;
    }

    // ==================== Lookup ====================
    std::atomic<Status> g_status{Status::Off};

    constexpr int kParts = 5;

    // Game thread.
    bool g_lookupDone = false;
    // How many of the core engine parts are hooked.
    int g_installed = 0;

    // Sound positions are only held back once registrations are seen too.
    bool HookSoundPositions() {
        if (const BYTE* loop = ModuleScanner::FindPattern(kSoundLoopPattern, L"Paladins.exe")) {
            const BYTE* call = loop + kSoundCallOffset;
            g_soundLoopReturn = call + kCallSize;
            g_originalSoundPosition = reinterpret_cast<SoundPosition>(const_cast<BYTE*>(call + kCallSize + *reinterpret_cast<const std::int32_t*>(call + 1)));
        }
        g_originalSoundRegister = reinterpret_cast<SoundRegister>(ModuleScanner::FindPattern(kSoundRegisterPattern, L"Paladins.exe"));
        if (!g_originalSoundPosition || !g_originalSoundRegister) return false;
        g_sent = std::make_unique<SentPosition[]>(kSentSlots);
        g_soundClockStart = IntervalSchedule::Seconds();
        if (!Hook("Performance sound registrations", &g_originalSoundRegister, RegisteredSoundComponent)) return false;
        return Hook("Performance sound positions", &g_originalSoundPosition, LimitedSoundPosition);
    }

    void Install() {
        g_lookupDone = true;
        g_originalStreaming = reinterpret_cast<StreamingUpdate>(ModuleScanner::FindPattern(kStreamingPattern, L"Paladins.exe"));
        g_originalNavigation = reinterpret_cast<NavigationUpdate>(ModuleScanner::FindPattern(kNavigationPattern, L"Paladins.exe"));
        g_originalDiscord = reinterpret_cast<DiscordCallbacks>(ModuleScanner::FindPattern(kDiscordPattern, L"Paladins.exe"));
        g_originalOcclusion = reinterpret_cast<OcclusionCheck>(ModuleScanner::FindPattern(kOcclusionPattern, L"Paladins.exe"));
        g_installed += Hook("Performance texture streaming", &g_originalStreaming, LimitedStreaming);
        g_installed += Hook("Performance navigation", &g_originalNavigation, LimitedNavigation);
        g_installed += HookSoundPositions();
        g_installed += Hook("Performance Discord callbacks", &g_originalDiscord, LimitedDiscord);
        g_installed += Hook("Performance sound occlusion", &g_originalOcclusion, LimitedOcclusionCheck);

        // Optional third-party SDK hooks: Epic/Steam/Vivox may not all be
        // loaded depending on the launcher, so they do not mark Partial.
        g_originalEosTick = ExportFromModule<EosPlatformTickFn>(L"EOSSDK-Win64-Shipping.dll", "EOS_Platform_Tick");
        g_originalSteamCallbacks = ExportFromModule<SteamRunCallbacksFn>(L"steam_api64.dll", "SteamAPI_RunCallbacks");
        g_originalVivoxPoll = reinterpret_cast<VivoxPollFn>(ModuleScanner::FindPattern(kVivoxPollPattern, L"Paladins.exe"));
        Hook("Performance EOS tick", &g_originalEosTick, LimitedEosTick);
        Hook("Performance Steam callbacks", &g_originalSteamCallbacks, LimitedSteamCallbacks);
        Hook("Performance Vivox poll", &g_originalVivoxPoll, LimitedVivoxPoll);
    }

    bool OnlineMatch() {
        const AWorldInfo* world = GameContext::WorldInfo;
        return world && world->NetMode.GetValue() == ENetMode::NM_Client;
    }
} // namespace

namespace BackgroundUpdates {
    void Update(const bool enabled, const bool inMatch) {
        if (enabled && !g_lookupDone) Install();
        const bool limit = enabled && inMatch;
        g_paceStreaming = limit;
        g_paceNavigation = limit && OnlineMatch();
        g_paceDiscord = limit;
        g_paceSdks = limit;
        g_paceOcclusion = limit;
        g_soundSkipper.BeginFrame(limit ? 1.f / kSoundUpdatesPerSecond : 0.f, 0.f);
        if (g_sent) g_soundSeconds.store(static_cast<float>(IntervalSchedule::Seconds() - g_soundClockStart), std::memory_order_relaxed);
        g_limitSounds.store(limit && g_sent, std::memory_order_relaxed);
        Status status = Status::Off;
        if (enabled) status = g_installed == 0 ? Status::Unsupported : g_installed < kParts ? Status::Partial : inMatch ? Status::Active : Status::Waiting;
        g_status.store(status, std::memory_order_relaxed);
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_relaxed);
    }
} // namespace BackgroundUpdates
