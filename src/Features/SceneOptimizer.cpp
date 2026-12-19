#include "SceneOptimizer.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <dxgi.h>
#include <windows.h>
#include <wrl/client.h>

#include "src/Hooks/DetourTransaction.h"
#include "src/Platform/ModuleScanner.h"

namespace {
    using PerformanceProduct::EngineSwitch;
    using SceneOptimizer::Status;
    using SceneOptimizer::TextureStatus;

    // Entries in Paladins's FSystemSettings table are 44 bytes wide, starting
    // with {const wchar_t* name, void* valuePtr}. Anchoring on
    // L"OneFrameThreadLag" (unique in .rdata) finds the exact table in one
    // scan and avoids duplicate-string misses for short names like "Bloom".
    constexpr std::size_t kEntryStride = 44;

    // FSceneRenderer::FSceneRenderer (0x1409b9a94) calls GetEarlyZPassMode()
    // (0x1403b1310 -> `mov eax, [rip+GEarlyZPassMode]; ret`) and stores the
    // result at [FSceneRenderer+0xEC]. Setting GEarlyZPassMode to 0 (DDM_None)
    // skips RenderPrePassView while keeping the depth clear, base-pass depth
    // writes (DepthWrite=TRUE, CF_LessEqual), and post-base-pass occlusion.
    constexpr char kEarlyZCallSitePattern[] = "49 8B 4D 10 48 8B 01 FF 50 30 89 86 E8 00 00 00 E8 ? ? ? ? 89 86 EC 00 00 00 8B 56 28 83 E2 04 33 C9 48 0B CA 75 06 89 8E EC 00 00 00";
    constexpr std::size_t kEarlyZCallOffset = 16;

    // RHIGetTextureMemoryStats (0x140ca3ce0) opens with cmp [GTexturePoolSize], 0
    // and reports no budget for zero or less. The streamer asks on every
    // update, and without a budget it never drops texture detail to fit one.
    // The game derives the value, in bytes, from TexturePoolSize whenever it
    // applies its settings: 150 to 900 MB by texture detail.
    constexpr char kTextureBudgetPattern[] = "83 3D ? ? ? ? 00 7E 2C 8B 05 ? ? ? ? 89 02 8B 0D ? ? ? ? B8 00 00 00 00 2B 0D ? ? ? ? 0F 49 C1 41 89 00";
    // With every texture held at full detail a match needs far more than the
    // game's largest budget, so smaller graphics cards keep the budget.
    constexpr std::uint64_t kVideoMemoryForAllTextures = 4ull << 30;

    struct Image {
        BYTE* base = nullptr;
        std::size_t size = 0;
    };

    Image GameImage() {
        auto* base = reinterpret_cast<BYTE*>(GetModuleHandleW(L"Paladins.exe"));
        if (!base) return {};
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
        return {base, nt->OptionalHeader.SizeOfImage};
    }

    bool InImage(const Image& image, const void* ptr, const std::size_t bytes = sizeof(void*)) {
        const auto* at = static_cast<const BYTE*>(ptr);
        return at >= image.base && at + bytes <= image.base + image.size;
    }

    bool LooksLikeSettingName(const Image& image, const wchar_t* text) {
        if (!InImage(image, text, sizeof(wchar_t) * 2)) return false;
        const wchar_t first = text[0];
        return (first >= L'A' && first <= L'Z') || (first >= L'a' && first <= L'z');
    }

    // FSystemSettings::SaveToIni (0x1403e2db0) writes every table value to
    // the player's ChaosSystemSettings.ini whenever a video option, the
    // resolution, or the window mode changes. A value written here would then
    // stay in that file and apply without this product loaded.
    constexpr char kSaveSettingsPattern[] = "48 8B C4 48 89 50 10 55 41 54 41 55 41 56 41 57 48 8B EC 48 83 EC 50 48 C7 45 E0 FE FF FF FF 48 89 58 08 48 89 70 18 48 89 78 20 48 8B FA 4C 8B F9 45 33 E4 45 8B F4 48 8D 35 ? ? ? ? 48 8D 1D ? ? ? ? 4C 8D 2D ? ? ? ? 0F 1F 40 00 8B 4E F8 83 E9 02";
    using SaveSettings = void (*)(void* settings, void* section);

    template<typename T>
    struct SettingSlot {
        const wchar_t* name = nullptr;
        volatile T* target = nullptr;
        // The game's own value: what it held before the first write, or what
        // the game has written over ours since.
        T original{};
        T applied{};
        bool active = false;
        bool showingGameValue = false;

        void Apply(const T desired) {
            if (!target) return;
            TrackGameValue();
            Write(desired);
        }

        void Restore() {
            if (!active) return;
            if (*target == applied) *target = original;
            active = false;
        }

        void ShowGameValue() {
            if (!active || *target != applied) return;
            *target = original;
            showingGameValue = true;
        }

        void ShowAppliedValue() {
            if (!showingGameValue) return;
            *target = applied;
            showingGameValue = false;
        }

    private:
        void TrackGameValue() {
            if (!active || *target != applied) original = *target;
        }

        void Write(const T desired) {
            if (*target != desired) *target = desired;
            applied = desired;
            active = true;
        }
    };

    // Camera effects, shadows, and dynamic lighting. Nothing here may let the
    // player see more than others do: no culling, draw distance, or detail
    // level, which drop distant props; no fog, foliage leaves, or fractured
    // meshes; and no distortion, which draws stealthed champions. Decals stay
    // on: sprays and ability ground markers are decals.
    SettingSlot<std::int32_t> g_depthOfField{L"DepthOfField"};
    SettingSlot<std::int32_t> g_ragdolling{L"bAllowRagdolling"};
    SettingSlot<std::int32_t> g_speedTreeWind{L"SpeedTreeWind"};
    SettingSlot<std::int32_t> g_lensFlares{L"LensFlares"};
    SettingSlot<std::int32_t> g_radialBlur{L"AllowRadialBlur"};
    SettingSlot<std::int32_t> g_screenDoorFade{L"AllowScreenDoorFade"};
    SettingSlot<std::int32_t> g_screenDoorLodFade{L"AllowScreenDoorLODFading"};
    SettingSlot<std::int32_t> g_motionBlur{L"MotionBlur"};
    SettingSlot<std::int32_t> g_motionBlurSkinning{L"MotionBlurSkinning"};
    SettingSlot<std::int32_t> g_bloom{L"Bloom"};
    SettingSlot<std::int32_t> g_ambientOcclusion{L"AmbientOcclusion"};
    SettingSlot<std::int32_t> g_lightShafts{L"bAllowLightShafts"};
    SettingSlot<std::int32_t> g_imageReflections{L"AllowImageReflections"};
    SettingSlot<std::int32_t> g_imageReflectionShadowing{L"AllowImageReflectionShadowing"};
    SettingSlot<std::int32_t> g_subsurfaceScattering{L"AllowSubsurfaceScattering"};
    SettingSlot<std::int32_t> g_fxaaQuality{L"FXAAQuality"};
    SettingSlot<std::int32_t> g_dynamicShadows{L"DynamicShadows"};
    SettingSlot<std::int32_t> g_lightEnvShadows{L"LightEnvironmentShadows"};
    SettingSlot<std::int32_t> g_wholeSceneShadows{L"bAllowWholeSceneDominantShadows"};
    SettingSlot<std::int32_t> g_fgShadowsOnWorld{L"bEnableForegroundShadowsOnWorld"};
    SettingSlot<std::int32_t> g_fgSelfShadowing{L"bEnableForegroundSelfShadowing"};
    SettingSlot<std::int32_t> g_dynamicLights{L"DynamicLights"};
    SettingSlot<std::int32_t> g_compositeDynamicLights{L"CompositeDynamicLights"};
    SettingSlot<std::int32_t> g_shSecondaryLighting{L"SHSecondaryLighting"};

    // Background peripheral SDK global.
    SettingSlot<std::int32_t> g_logitechLed{L"AllowLogitechLedSdk"};

    // Engine Early-Z depth pre-pass mode (outside FSystemSettings table).
    SettingSlot<std::int32_t> g_earlyZPassMode{L"EarlyZPassMode"};

    // Only the end of the engine tick reads this, passing it to the frame-end
    // sync every frame, so a write on the game thread applies from the next
    // frame. Switching mid-frame is safe: the sync then waits either for the
    // previous frame's fence or for the one it just started.
    SettingSlot<std::int32_t> g_oneFrameThreadLag{L"OneFrameThreadLag"};

    // Textures drawn in the last five minutes stay at full detail.
    SettingSlot<std::int32_t> g_onlyStreamInTextures{L"OnlyStreamInTextures"};
    // Outside the table.
    SettingSlot<std::int32_t> g_textureBudget{L"TextureBudget"};

    bool g_tableLookupDone = false;
    bool g_saveHookDone = false;
    std::atomic<bool> g_lookupRequested{false};
    // The game's own OneFrameThreadLag for the menu; -1 while unknown.
    std::atomic<int> g_gameThreadLag{-1};
    bool g_earlyZLookupDone = false;
    bool g_textureLookupDone = false;
    bool g_enoughVideoMemory = false;
    SaveSettings g_originalSave = nullptr;
    std::atomic<Status> g_clutterStatus{Status::Off};
    std::atomic<Status> g_depthPrePassStatus{Status::Off};
    std::atomic<TextureStatus> g_textureStatus{TextureStatus::Off};

    template<typename Visitor>
    void ForEachTableSlot(Visitor&& visit) {
        visit(g_depthOfField);
        visit(g_ragdolling);
        visit(g_speedTreeWind);
        visit(g_lensFlares);
        visit(g_radialBlur);
        visit(g_screenDoorFade);
        visit(g_screenDoorLodFade);
        visit(g_motionBlur);
        visit(g_motionBlurSkinning);
        visit(g_bloom);
        visit(g_ambientOcclusion);
        visit(g_lightShafts);
        visit(g_imageReflections);
        visit(g_imageReflectionShadowing);
        visit(g_subsurfaceScattering);
        visit(g_fxaaQuality);
        visit(g_dynamicShadows);
        visit(g_lightEnvShadows);
        visit(g_wholeSceneShadows);
        visit(g_fgShadowsOnWorld);
        visit(g_fgSelfShadowing);
        visit(g_dynamicLights);
        visit(g_compositeDynamicLights);
        visit(g_shSecondaryLighting);

        visit(g_logitechLed);
        visit(g_oneFrameThreadLag);
        visit(g_onlyStreamInTextures);
    }

    template<typename T>
    void MatchSlot(SettingSlot<T>& slot, const wchar_t* name, void* value) {
        if (!slot.target && std::wcscmp(name, slot.name) == 0) slot.target = static_cast<volatile T*>(value);
    }

    void RegisterEntry(const wchar_t* name, void* value) {
        ForEachTableSlot([&](auto& slot) { MatchSlot(slot, name, value); });
    }

    void SaveGameValues(void* settings, void* section) {
        ForEachTableSlot([](auto& slot) { slot.ShowGameValue(); });
        g_originalSave(settings, section);
        ForEachTableSlot([](auto& slot) { slot.ShowAppliedValue(); });
    }

    bool HookSettingsSave() {
        g_originalSave = reinterpret_cast<SaveSettings>(ModuleScanner::FindPattern(kSaveSettingsPattern, L"Paladins.exe"));
        if (!g_originalSave) return false;
        DetourTransaction transaction("Performance settings save", DetourTransaction::Threads::All);
        transaction.Attach(&g_originalSave, SaveGameValues);
        return transaction.Commit();
    }

    // No table value is changed unless saves can be kept free of it.
    void ProtectSaves() {
        g_saveHookDone = true;
        if (HookSettingsSave()) return;
        ForEachTableSlot([](auto& slot) { slot.target = nullptr; });
    }

    void LookupTable() {
        g_tableLookupDone = true;
        const Image image = GameImage();
        if (!image.base) return;

        static constexpr wchar_t kAnchor[] = L"OneFrameThreadLag";
        const auto* anchorBytes = reinterpret_cast<const BYTE*>(kAnchor);
        BYTE* const end = image.base + image.size;
        BYTE* anchorName = std::search(image.base, end, anchorBytes, anchorBytes + sizeof(kAnchor));
        if (anchorName == end) return;

        BYTE* anchorEntry = nullptr;
        for (BYTE* at = image.base; at + 2 * sizeof(void*) <= end; at += 4) {
            if (*reinterpret_cast<BYTE* const*>(at) != anchorName) continue;
            auto* value = *reinterpret_cast<BYTE* const*>(at + sizeof(void*));
            if (InImage(image, value, sizeof(std::int32_t))) {
                anchorEntry = at;
                break;
            }
        }
        if (!anchorEntry) return;

        // Walk to the first entry of the table, then scan forward across all entries.
        BYTE* start = anchorEntry;
        while (start >= image.base + kEntryStride) {
            const auto* prevName = *reinterpret_cast<const wchar_t* const*>(start - kEntryStride);
            auto* prevValue = *reinterpret_cast<void* const*>(start - kEntryStride + sizeof(void*));
            if (!LooksLikeSettingName(image, prevName) || !InImage(image, prevValue, sizeof(std::int32_t))) break;
            start -= kEntryStride;
        }

        constexpr std::size_t kMaxEntries = 256;
        BYTE* current = start;
        for (std::size_t i = 0; i < kMaxEntries && current + 2 * sizeof(void*) <= end; ++i, current += kEntryStride) {
            const auto* name = *reinterpret_cast<const wchar_t* const*>(current);
            auto* value = *reinterpret_cast<void* const*>(current + sizeof(void*));
            if (!LooksLikeSettingName(image, name) || !InImage(image, value, sizeof(std::int32_t))) break;
            RegisterEntry(name, value);
        }
    }

    void LookupEarlyZPassMode() {
        g_earlyZLookupDone = true;
        const Image image = GameImage();
        if (!image.base) return;
        const BYTE* site = ModuleScanner::FindPattern(kEarlyZCallSitePattern, L"Paladins.exe");
        if (!site) return;
        const BYTE* call = site + kEarlyZCallOffset;
        const BYTE* getter = call + 5 + *reinterpret_cast<const std::int32_t*>(call + 1);
        // Verify getter is `mov eax, dword ptr [rip + disp32]; ret` (8B 05 xx xx xx xx C3).
        if (!InImage(image, getter, 7) || getter[0] != 0x8B || getter[1] != 0x05 || getter[6] != 0xC3) return;
        const BYTE* global = getter + 6 + *reinterpret_cast<const std::int32_t*>(getter + 2);
        if (!InImage(image, global, sizeof(std::int32_t))) return;
        g_earlyZPassMode.target = reinterpret_cast<volatile std::int32_t*>(const_cast<BYTE*>(global));
    }

    // The game draws with the first graphics card Windows lists.
    std::uint64_t DedicatedVideoMemory() {
        Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        DXGI_ADAPTER_DESC1 description{};
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumAdapters1(0, &adapter)) || FAILED(adapter->GetDesc1(&description))) return 0;
        return description.DedicatedVideoMemory;
    }

    void LookupTextureBudget() {
        g_textureLookupDone = true;
        g_enoughVideoMemory = DedicatedVideoMemory() >= kVideoMemoryForAllTextures;
        const Image image = GameImage();
        BYTE* const compare = image.base ? ModuleScanner::FindPattern(kTextureBudgetPattern, L"Paladins.exe") : nullptr;
        if (!compare) return;
        // cmp [rip + disp32], imm8 is seven bytes, the displacement after two.
        BYTE* const budget = compare + 7 + *reinterpret_cast<const std::int32_t*>(compare + 2);
        if (InImage(image, budget, sizeof(std::int32_t))) g_textureBudget.target = reinterpret_cast<volatile std::int32_t*>(budget);
    }

    void ApplyClutter(const bool strip) {
        if (!strip) {
            g_depthOfField.Restore();
            g_ragdolling.Restore();
            g_speedTreeWind.Restore();
            g_lensFlares.Restore();
            g_radialBlur.Restore();
            g_screenDoorFade.Restore();
            g_screenDoorLodFade.Restore();
            g_motionBlur.Restore();
            g_motionBlurSkinning.Restore();
            g_bloom.Restore();
            g_ambientOcclusion.Restore();
            g_lightShafts.Restore();
            g_imageReflections.Restore();
            g_imageReflectionShadowing.Restore();
            g_subsurfaceScattering.Restore();
            g_fxaaQuality.Restore();
            g_dynamicShadows.Restore();
            g_lightEnvShadows.Restore();
            g_wholeSceneShadows.Restore();
            g_fgShadowsOnWorld.Restore();
            g_fgSelfShadowing.Restore();
            g_dynamicLights.Restore();
            g_compositeDynamicLights.Restore();
            g_shSecondaryLighting.Restore();
            g_clutterStatus.store(Status::Off, std::memory_order_relaxed);
            return;
        }
        if (!g_depthOfField.target && !g_ragdolling.target) {
            g_clutterStatus.store(Status::Unsupported, std::memory_order_relaxed);
            return;
        }
        g_depthOfField.Apply(0);
        g_ragdolling.Apply(0);
        g_speedTreeWind.Apply(0);
        g_lensFlares.Apply(0);
        g_radialBlur.Apply(0);
        g_screenDoorFade.Apply(0);
        g_screenDoorLodFade.Apply(0);
        g_motionBlur.Apply(0);
        g_motionBlurSkinning.Apply(0);
        g_bloom.Apply(0);
        g_ambientOcclusion.Apply(0);
        g_lightShafts.Apply(0);
        g_imageReflections.Apply(0);
        g_imageReflectionShadowing.Apply(0);
        g_subsurfaceScattering.Apply(0);
        g_fxaaQuality.Apply(0);
        g_dynamicShadows.Apply(0);
        g_lightEnvShadows.Apply(0);
        g_wholeSceneShadows.Apply(0);
        g_fgShadowsOnWorld.Apply(0);
        g_fgSelfShadowing.Apply(0);
        g_dynamicLights.Apply(0);
        g_compositeDynamicLights.Apply(0);
        g_shSecondaryLighting.Apply(0);
        g_clutterStatus.store(Status::Active, std::memory_order_relaxed);
    }

    void ApplyDepthPrePass(const bool skip) {
        if (!skip) {
            g_earlyZPassMode.Restore();
            g_depthPrePassStatus.store(Status::Off, std::memory_order_relaxed);
            return;
        }
        if (!g_earlyZLookupDone) LookupEarlyZPassMode();
        if (!g_earlyZPassMode.target) {
            g_depthPrePassStatus.store(Status::Unsupported, std::memory_order_relaxed);
            return;
        }
        g_earlyZPassMode.Apply(0);
        g_depthPrePassStatus.store(Status::Active, std::memory_order_relaxed);
    }

    void ApplyThreadLag(const EngineSwitch setting) {
        if (setting == EngineSwitch::GameDefault) {
            g_oneFrameThreadLag.Restore();
        } else {
            g_oneFrameThreadLag.Apply(setting == EngineSwitch::On ? 1 : 0);
        }
    }

    void PublishGameThreadLag() {
        const auto& slot = g_oneFrameThreadLag;
        if (!slot.target) {
            g_gameThreadLag.store(-1, std::memory_order_relaxed);
            return;
        }
        g_gameThreadLag.store((slot.active ? slot.original : *slot.target) != 0, std::memory_order_relaxed);
    }

    void ApplyTextureMemory(const bool keepLoaded) {
        if (!keepLoaded) {
            g_onlyStreamInTextures.Restore();
            g_textureBudget.Restore();
            g_textureStatus.store(TextureStatus::Off, std::memory_order_relaxed);
            return;
        }
        if (!g_textureLookupDone) LookupTextureBudget();
        if (!g_textureBudget.target || !g_onlyStreamInTextures.target) {
            g_textureStatus.store(TextureStatus::Unsupported, std::memory_order_relaxed);
            return;
        }
        if (!g_enoughVideoMemory) {
            g_textureStatus.store(TextureStatus::TooLittleMemory, std::memory_order_relaxed);
            return;
        }
        g_textureBudget.Apply(0);
        g_onlyStreamInTextures.Apply(1);
        g_textureStatus.store(TextureStatus::Active, std::memory_order_relaxed);
    }
} // namespace

namespace SceneOptimizer {
    void Update(const Options& options) {
        const bool tableNeeded = options.stripVisualClutter || options.disableLogitechLed || options.keepTexturesLoaded || options.threadLag != EngineSwitch::GameDefault;
        if (!g_tableLookupDone && (tableNeeded || g_lookupRequested.load(std::memory_order_relaxed))) LookupTable();
        if (tableNeeded && !g_saveHookDone) ProtectSaves();
        if (g_saveHookDone) {
            ApplyClutter(options.stripVisualClutter);
            if (options.disableLogitechLed) {
                g_logitechLed.Apply(0);
            } else {
                g_logitechLed.Restore();
            }
            ApplyThreadLag(options.threadLag);
        }
        if (g_tableLookupDone) PublishGameThreadLag();
        ApplyDepthPrePass(options.skipDepthPrePass);
        ApplyTextureMemory(options.keepTexturesLoaded);
    }

    void RequestLookup() {
        g_lookupRequested.store(true, std::memory_order_relaxed);
    }

    bool HasThreadLag() {
        return g_gameThreadLag.load(std::memory_order_relaxed) >= 0;
    }

    bool ThreadLagByDefault() {
        return g_gameThreadLag.load(std::memory_order_relaxed) > 0;
    }

    TextureStatus TextureMemoryStatus() {
        return g_textureStatus.load(std::memory_order_relaxed);
    }

    Status ClutterStatus() {
        return g_clutterStatus.load(std::memory_order_relaxed);
    }

    Status DepthPrePassStatus() {
        return g_depthPrePassStatus.load(std::memory_order_relaxed);
    }
} // namespace SceneOptimizer
