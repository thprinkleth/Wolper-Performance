#include "DisplayRate.h"

#include <atomic>
#include <windows.h>

#include "src/Hooks/HookRuntime.h"

namespace {
    constexpr ULONGLONG kReadIntervalMs = 1000;
    constexpr ULONGLONG kWineReadIntervalMs = 10000;

    std::atomic<unsigned> g_hertz{0};
    std::atomic<bool> g_dirty{false};
    // Game thread.
    ULONGLONG g_lastRead = 0;

    // The current mode of the monitor under the game window, or of the
    // primary monitor without one. A frequency of 0 or 1 stands for the
    // hardware default and says nothing.
    unsigned ReadHertz() {
        MONITORINFOEXW info{};
        info.cbSize = sizeof(info);
        const HMONITOR monitor = MonitorFromWindow(HookRuntime::window, MONITOR_DEFAULTTOPRIMARY);
        const wchar_t* device = monitor && GetMonitorInfoW(monitor, &info) ? info.szDevice : nullptr;
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        if (!EnumDisplaySettingsW(device, ENUM_CURRENT_SETTINGS, &mode)) return 0;
        return mode.dmDisplayFrequency > 1 ? mode.dmDisplayFrequency : 0;
    }
} // namespace

namespace DisplayRate {
    void Refresh(const bool proton) {
        const ULONGLONG now = GetTickCount64();
        const auto interval = proton && Hertz() ? kWineReadIntervalMs : kReadIntervalMs;
        if (g_lastRead != 0 && now - g_lastRead < interval && !g_dirty.load(std::memory_order_acquire)) return;
        g_dirty.exchange(false, std::memory_order_acquire);
        g_lastRead = now;
        const unsigned hertz = ReadHertz();
        if (hertz) g_hertz.store(hertz, std::memory_order_relaxed);
    }

    void Invalidate() {
        g_dirty.store(true, std::memory_order_release);
    }

    unsigned Hertz() {
        return g_hertz.load(std::memory_order_relaxed);
    }
} // namespace DisplayRate
