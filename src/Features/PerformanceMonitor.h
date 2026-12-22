#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

#include "PlayerUpdates.h"
#include "src/Runtime/ProductExtension.h"

namespace PerformanceMonitor {
    inline constexpr std::size_t GraphSampleCapacity = 240;

    struct Snapshot {
        bool matchActive = false;
        bool foreground = false;

        double currentFps = 0.0;
        double rollingTenSecondAverageFps = 0.0;
        double frameTimeMs = 0.0;
        double gpuTimeMs = 0.0;
        double gameTimeMs = 0.0;
        double averageFps = 0.0;
        // The highest FPS reading shown this match.
        double highestFps = 0.0;
        double onePercentLow = 0.0;
        double pointOnePercentLow = 0.0;
        double worstFrameMs = 0.0;
        double stabilityPercent = 0.0;
        double hitchesPerMinute = 0.0;
        std::uint64_t sampledFrames = 0;
        int hitch33Count = 0;
        int hitch50Count = 0;
        int hitch100Count = 0;

        int currentPingMs = 0;
        double averagePingMs = 0.0;
        double pingJitterMs = 0.0;
        int p95PingMs = 0;
        int maxPingMs = 0;
        PlayerUpdates::Stats playerUpdates;

        int matchSeconds = 0;

        double processCpuPercent = 0.0;
        double workingSetMb = 0.0;
        double committedMemoryMb = 0.0;
        double peakWorkingSetMb = 0.0;
        double vramUsageMb = 0.0;
        double vramBudgetMb = 0.0;
        double peakVramUsageMb = 0.0;
        std::string gpuName;
        unsigned displayWidth = 0;
        unsigned displayHeight = 0;
        unsigned refreshRateHz = 0;
        unsigned presentSyncInterval = 0;
        bool exclusiveFullscreen = false;

        std::array<float, GraphSampleCapacity> graphSamples{};
        std::size_t graphCount = 0;
        std::size_t graphHead = 0;
    };

    void CaptureGameTelemetry();

    void OnPresent(const ProductPresentFrame& frame);
    void OnResize();
    // Any thread. Starts the current match's statistics over on the next
    // frame; outside a match it does nothing.
    void RestartMatchStatistics();
    // Any thread. True while frames count toward the match's statistics,
    // which leaves out loading in and the time between rounds.
    bool CountsMatchFrames();

    const Snapshot& GetSnapshot();
} // namespace PerformanceMonitor
