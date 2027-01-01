#include "Proton.h"

#include <atomic>
#include <charconv>
#include <cstddef>
#include <string_view>
#include <windows.h>

#include "src/PerformanceState.h"

namespace {
    struct OptionValue {
        bool present = false;
        std::string_view value;
    };

    template<std::size_t N>
    OptionValue ReadOption(const char* name, char (&storage)[N]) {
        const DWORD size = GetEnvironmentVariableA(name, storage, static_cast<DWORD>(N));
        if (size == 0) return {};
        if (size < N) return {true, std::string_view(storage, size)};
        return {true, {}};
    }

    void ReadCpuPair(Proton::Launch& info) {
        // A Proton topology override can renumber the Linux CPUs from the launcher.
        char buffer[32]{};
        if (GetEnvironmentVariableA("WINE_CPU_TOPOLOGY", buffer, sizeof(buffer)) || GetEnvironmentVariableA("PROTON_CPU_TOPOLOGY", buffer, sizeof(buffer))) return;
        const auto pair = ReadOption("WOLPER_CPU_PAIR", buffer);
        if (pair.value.empty()) return;
        const char* end = pair.value.data() + pair.value.size();
        unsigned game = 0;
        unsigned render = 0;
        const auto first = std::from_chars(pair.value.data(), end, game);
        if (first.ec != std::errc{} || first.ptr == end || *first.ptr != ',') return;
        const auto second = std::from_chars(first.ptr + 1, end, render);
        if (second.ec != std::errc{} || second.ptr != end || game >= 64 || render >= 64 || game == render) return;
        info.gameCpu = static_cast<int>(game);
        info.renderCpu = static_cast<int>(render);
    }

    Proton::Launch Detect() {
        Proton::Launch info;
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        info.wine = ntdll && GetProcAddress(ntdll, "wine_get_version");
        if (!info.wine) return info;
        ReadCpuPair(info);

        // DXVK reads these before this DLL may be loaded. Report requests
        // from the launcher without claiming that the driver honoured them.
        char buffer[64]{};
        const auto cap = ReadOption("DXVK_FRAME_RATE", buffer);
        if (!cap.value.empty()) {
            unsigned fps = 0;
            const auto result = std::from_chars(cap.value.data(), cap.value.data() + cap.value.size(), fps);
            if (result.ec == std::errc{} && result.ptr == cap.value.data() + cap.value.size() && fps <= 1500) info.frameLimit = fps;
        }
        const auto mode = ReadOption("DXVK_FRAME_PACE", buffer);
        // Each view borrows buffer until the next read. An explicit pacing
        // mode always takes precedence over the legacy launcher flag.
        info.lowLatencyRequested = mode.present ? mode.value.starts_with("low-latency") : ReadOption("PROTON_DXVK_LOWLATENCY", buffer).value == "1";
        return info;
    }

    struct DetectedPair {
        Proton::Launch inactive;
        Proton::Launch active;

        DetectedPair() : inactive(Detect()), active(inactive) {
            inactive.active = false;
            active.active = active.wine;
        }
    };

    constinit Proton::Launch g_defaultLaunch;
    std::atomic<const Proton::Launch*> g_current{&g_defaultLaunch};
} // namespace

namespace Proton {
    const Launch& Settings() {
        return *g_current.load(std::memory_order_acquire);
    }

    bool Active() {
        return g_current.load(std::memory_order_acquire)->active;
    }

    void Configure(const bool enabled) {
        static const DetectedPair detected;
        g_current.store(enabled ? &detected.active : &detected.inactive, std::memory_order_release);
    }

    void Adapt(PerformanceProduct::BoostSettings& boost, const PerformanceProduct::BoostProfile profile) {
        if (!Active()) return;
        using PerformanceProduct::BoostProfile;
        using PerformanceProduct::FastEvents;
        using PerformanceProduct::GamePriority;
        // Under Proton, Windows CPU sets are skipped, so each preset enables
        // the verified zero-notice optimizations that work under Wine/DXVK.
        if (profile == BoostProfile::Minimal) {
            boost.d3d11StateCache = true;
            boost.fasterGpuSync = true;
            boost.spinLocks = true;
            boost.renderHandOff = true;
            boost.gamePriority = GamePriority::AboveNormal;
            boost.holdProcessor = true;
        } else if (profile == BoostProfile::Recommended) {
            boost.ownHiddenBody = true;
            boost.skipDepthPrePass = true;
            boost.fastAllocator = true;
            boost.keepTexturesLoaded = true;
            boost.fewerMouseMessages = true;
        } else if (profile == BoostProfile::Maximum) {
            boost.keepTexturesLoaded = true;
            boost.fewerMouseMessages = true;
        }
        boost.dedicatedCore = false;
        boost.dedicatedRenderCore = false;
        boost.cacheCores = false;
        boost.clearReservedCores = false;
        boost.avoidInterruptCores = false;
        boost.fullSpeedInBackground = false;
        boost.gameScheduling = false;
        boost.fastEvents = FastEvents::Off;
        boost.flipPresentation = false;
        boost.lowLatency = false;
    }
} // namespace Proton
