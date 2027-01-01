#pragma once

namespace PerformanceProduct {
    struct BoostSettings;
    enum class BoostProfile : int;
} // namespace PerformanceProduct

namespace Proton {
    struct Launch {
        bool wine = false;
        bool active = false;
        bool lowLatencyRequested = false;
        unsigned frameLimit = 0;
        int gameCpu = -1;
        int renderCpu = -1;
    };

    // Written by the settings provider before frame dispatch starts. Changing
    // the option in the menu takes effect on the next launch.
    const Launch& Settings();
    void Configure(bool enabled);
    bool Active();

    void Adapt(PerformanceProduct::BoostSettings& boost, PerformanceProduct::BoostProfile profile);
} // namespace Proton
