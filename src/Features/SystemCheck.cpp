#include "SystemCheck.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <mutex>
#include <thread>
#include <windows.h>
#include <dxgi1_6.h>
#include <intrin.h>
#include <powrprof.h>
#include <psapi.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <wrl/client.h>

#include "CpuMonitor.h"
#include "src/Hooks/HookRuntime.h"

namespace {
    using Microsoft::WRL::ComPtr;
    using SystemCheck::Finding;
    using SystemCheck::Report;
    using SystemCheck::SettingsPage;
    using SystemCheck::Severity;

    constexpr GUID kPowerSaverPlan{0xa1841308, 0x3541, 0x4fab, {0xbc, 0x81, 0xf7, 0x15, 0x56, 0xf2, 0x0b, 0x4a}};
    constexpr GUID kBalancedPlan{0x381b4222, 0xf694, 0x41f0, {0x96, 0x85, 0xff, 0x5b, 0xb2, 0x60, 0xdf, 0x2e}};
    // Power modes laid over the Balanced plan. powrprof.dll exports the
    // getter, but the SDK does not declare it.
    constexpr GUID kBestPerformanceMode{0xded574b5, 0x45a0, 0x4f42, {0x87, 0x37, 0x46, 0x34, 0x5c, 0x09, 0xc2, 0x38}};
    constexpr GUID kBestEfficiencyMode{0x961cc777, 0x2547, 0x4f9d, {0x81, 0x74, 0x7d, 0x86, 0x18, 0x1b, 0x8a, 0x7a}};
    using GetPowerMode = DWORD(WINAPI*)(GUID*);

    // GetSystemFirmwareTable's 'RSMB' provider: the raw SMBIOS tables.
    constexpr DWORD kSmbiosProvider = 0x52534D42;
    constexpr BYTE kMemoryDeviceType = 17;
    constexpr BYTE kEnclosureType = 3;
    constexpr BYTE kEndOfTableType = 127;
    constexpr int kDdr4 = 0x1A;
    constexpr int kDdr5 = 0x22;

    constexpr std::uint64_t kGigabyte = 1ull << 30;

    struct HandleCloser {
        void operator()(const HANDLE handle) const {
            CloseHandle(handle);
        }
    };

    std::string Utf8(const wchar_t* text) {
        const int size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
        if (size <= 1) return {};
        std::string result(static_cast<std::size_t>(size - 1), '\0');
        WideCharToMultiByte(CP_UTF8, 0, text, -1, result.data(), size, nullptr, nullptr);
        return result;
    }

    void EraseAll(std::string& text, const char* part) {
        const std::size_t length = std::strlen(part);
        for (std::size_t at = text.find(part); at != std::string::npos; at = text.find(part, at))
            text.erase(at, length);
    }

    void EraseLeading(std::string& text, const char* part) {
        if (text.starts_with(part)) text.erase(0, std::strlen(part));
    }

    // A graphics card's name without its maker, such as "GeForce RTX 4070".
    std::string GraphicsName(const std::wstring& description) {
        std::string name = Utf8(description.c_str());
        EraseAll(name, "(R)");
        EraseAll(name, "(TM)");
        for (const char* maker : {"NVIDIA ", "AMD ", "Intel "})
            EraseLeading(name, maker);
        return name;
    }

    // The brand string without maker, generation, trademarks, clock, or core
    // count, such as "Ryzen 7 7800X3D" or "Core i5-12400F".
    std::string ProcessorName() {
        int registers[4]{};
        __cpuid(registers, static_cast<int>(0x80000000u));
        if (static_cast<unsigned>(registers[0]) < 0x80000004u) return "Processor";
        char brand[49]{};
        for (int part = 0; part < 3; ++part) {
            __cpuid(registers, static_cast<int>(0x80000002u + part));
            std::memcpy(brand + part * 16, registers, 16);
        }
        std::string name(brand);
        if (const std::size_t clock = name.find(" @"); clock != std::string::npos) name.erase(clock);
        for (const char* noise : {"(R)", "(TM)", "(tm)", " with Radeon Graphics", " Processor", " CPU"})
            EraseAll(name, noise);
        if (const std::size_t core = name.find("-Core"); core != std::string::npos) {
            const std::size_t space = name.rfind(' ', core);
            const std::size_t start = space == std::string::npos ? 0 : space;
            name.erase(start, core + std::strlen("-Core") - start);
        }
        std::string clean;
        for (const char c : name) {
            if (c == ' ' && (clean.empty() || clean.back() == ' ')) continue;
            clean.push_back(c);
        }
        while (!clean.empty() && clean.back() == ' ')
            clean.pop_back();
        // "12th Gen Intel Core" and the like.
        if (const std::size_t generation = clean.find(" Gen "); generation != std::string::npos && generation < 6) clean.erase(0, generation + std::strlen(" Gen "));
        for (const char* maker : {"AMD ", "Intel "})
            EraseLeading(clean, maker);
        return clean.empty() ? "Processor" : clean;
    }

    void DescribeProcessor(Report& report) {
        const std::vector<CpuMonitor::CpuSet> sets = CpuMonitor::SystemCpuSets();
        std::vector<int> cores;
        cores.reserve(sets.size());
        for (const CpuMonitor::CpuSet& set : sets)
            cores.push_back(set.core);
        std::sort(cores.begin(), cores.end());
        cores.erase(std::unique(cores.begin(), cores.end()), cores.end());
        report.processor = ProcessorName();
        if (cores.empty()) return;
        report.processor += ", " + std::to_string(cores.size()) + " cores";
        report.processorDetail = std::to_string(sets.size()) + " threads.";
        if (const int extraCache = CpuMonitor::ExtraCacheCores(); extraCache > 0) report.processorDetail += " " + std::to_string(extraCache) + " cores have extra cache.";
    }

    struct MemoryInfo {
        int sticks = 0;
        std::uint64_t totalMb = 0;
        int type = 0;
        // MT/s: the slowest stick's current speed, and the fastest any
        // stick reports it can run at.
        unsigned configuredSpeed = 0;
        unsigned ratedSpeed = 0;
        bool laptopEnclosure = false;
    };

    unsigned Word(const BYTE* structure, const BYTE length, const std::size_t offset) {
        return offset + 2 <= length ? static_cast<unsigned>(structure[offset] | structure[offset + 1] << 8) : 0;
    }

    std::uint32_t Dword(const BYTE* structure, const BYTE length, const std::size_t offset) {
        if (offset + 4 > length) return 0;
        std::uint32_t value = 0;
        std::memcpy(&value, structure + offset, sizeof(value));
        return value;
    }

    // SMBIOS memory device: size at 0x0C (0x7FFF means the extended size at
    // 0x1C), type at 0x12, rated speed at 0x15, current speed at 0x20; a
    // speed of 0xFFFF means the extended one at 0x54 and 0x58.
    void AddMemoryDevice(const BYTE* device, const BYTE length, MemoryInfo& info) {
        const unsigned size = Word(device, length, 0x0C);
        if (size == 0 || size == 0xFFFF) return;
        const std::uint64_t megabytes = size == 0x7FFF ? Dword(device, length, 0x1C) & 0x7FFFFFFFu : (size & 0x8000) ? (size & 0x7FFFu) / 1024 : size;
        if (megabytes == 0) return;
        ++info.sticks;
        info.totalMb += megabytes;
        if (info.type == 0 && length > 0x12) info.type = device[0x12];
        unsigned rated = Word(device, length, 0x15);
        if (rated == 0xFFFF) rated = Dword(device, length, 0x54);
        unsigned configured = Word(device, length, 0x20);
        if (configured == 0xFFFF) configured = Dword(device, length, 0x58);
        info.ratedSpeed = (std::max)(info.ratedSpeed, rated);
        if (configured != 0) info.configuredSpeed = info.configuredSpeed ? (std::min)(info.configuredSpeed, configured) : configured;
    }

    // Portable, laptop, notebook, handheld, sub notebook, tablet,
    // convertible, and detachable enclosures.
    bool IsLaptopEnclosure(const BYTE type) {
        switch (type) {
            case 0x08:
            case 0x09:
            case 0x0A:
            case 0x0B:
            case 0x0E:
            case 0x1E:
            case 0x1F:
            case 0x20:
                return true;
            default:
                return false;
        }
    }

    MemoryInfo ReadSmbios() {
        MemoryInfo info;
        const UINT size = GetSystemFirmwareTable(kSmbiosProvider, 0, nullptr, 0);
        if (size < 8) return info;
        std::vector<BYTE> buffer(size);
        if (GetSystemFirmwareTable(kSmbiosProvider, 0, buffer.data(), size) != size) return info;
        // Four version bytes and the table's length come before the table.
        DWORD length = 0;
        std::memcpy(&length, buffer.data() + 4, sizeof(length));
        const BYTE* at = buffer.data() + 8;
        const BYTE* const end = at + (std::min<std::size_t>)(length, size - 8);
        while (at + 4 <= end) {
            const BYTE type = at[0];
            const BYTE formatted = at[1];
            if (formatted < 4 || at + formatted > end || type == kEndOfTableType) break;
            if (type == kMemoryDeviceType) AddMemoryDevice(at, formatted, info);
            if (type == kEnclosureType && formatted > 5 && IsLaptopEnclosure(at[5] & 0x7F)) info.laptopEnclosure = true;
            // Strings follow the formatted part and end with two zero bytes.
            const BYTE* next = at + formatted;
            while (next + 1 < end && (next[0] != 0 || next[1] != 0))
                ++next;
            at = next + 2;
        }
        return info;
    }

    const char* MemoryTypeName(const int type) {
        switch (type) {
            case 0x18:
                return "DDR3";
            case kDdr4:
                return "DDR4";
            case 0x1D:
                return "LPDDR3";
            case 0x1E:
                return "LPDDR4";
            case kDdr5:
                return "DDR5";
            case 0x23:
                return "LPDDR5";
            default:
                return nullptr;
        }
    }

    std::uint64_t InstalledGigabytes(const MemoryInfo& memory) {
        std::uint64_t megabytes = memory.totalMb;
        if (megabytes == 0) {
            ULONGLONG kilobytes = 0;
            if (GetPhysicallyInstalledSystemMemory(&kilobytes)) megabytes = kilobytes / 1024;
        }
        if (megabytes == 0) {
            MEMORYSTATUSEX status{};
            status.dwLength = sizeof(status);
            if (GlobalMemoryStatusEx(&status)) megabytes = status.ullTotalPhys >> 20;
        }
        return (megabytes + 512) / 1024;
    }

    std::string MemorySummary(const MemoryInfo& memory, const std::uint64_t gigabytes) {
        std::string summary = std::to_string(gigabytes) + " GB";
        if (const char* type = MemoryTypeName(memory.type)) {
            summary += std::string(", ") + type;
            if (memory.configuredSpeed) summary += "-" + std::to_string(memory.configuredSpeed);
        }
        if (memory.sticks == 1) {
            summary += ", 1 stick";
        } else if (memory.sticks > 1) {
            summary += ", " + std::to_string(memory.sticks) + " sticks";
        }
        return summary;
    }

    // A desktop has no system battery, unless its enclosure says otherwise.
    bool IsLaptop(const MemoryInfo& memory, const SYSTEM_POWER_STATUS& power, const bool havePower) {
        if (memory.laptopEnclosure) return true;
        constexpr BYTE kNoBattery = 128;
        constexpr BYTE kUnknownBattery = 255;
        return havePower && power.BatteryFlag != kNoBattery && power.BatteryFlag != kUnknownBattery;
    }

    void CheckMemory(const MemoryInfo& memory, const std::uint64_t gigabytes, const bool laptop, std::vector<Finding>& findings) {
        char text[96];
        if (gigabytes > 0 && gigabytes < 12) {
            std::snprintf(text, sizeof(text), "Only %llu GB of memory", static_cast<unsigned long long>(gigabytes));
            findings.push_back({Severity::Problem, text, {}, "Close browsers and other large programs while you play.", SettingsPage::None});
        }
        // Laptop memory is often soldered and runs at the speed it was built for.
        if (laptop) return;
        if (memory.sticks == 1) {
            findings.push_back({Severity::Problem, "One memory stick", {}, "A second matching stick doubles memory speed (dual channel), which raises FPS in this game.", SettingsPage::None});
        }
        if (memory.ratedSpeed && memory.configuredSpeed && memory.configuredSpeed * 100 < memory.ratedSpeed * 95) {
            std::snprintf(text, sizeof(text), "%u of %u MT/s", memory.configuredSpeed, memory.ratedSpeed);
            findings.push_back({Severity::Problem, "Memory runs slower than it can", text, "Turn on the memory's XMP or EXPO profile in the BIOS.", SettingsPage::None});
            return;
        }
        const bool baseSpeed = memory.configuredSpeed && ((memory.type == kDdr4 && memory.configuredSpeed <= 2400) || (memory.type == kDdr5 && memory.configuredSpeed <= 4800));
        if (baseSpeed) {
            std::snprintf(text, sizeof(text), "%s at %u MT/s", MemoryTypeName(memory.type), memory.configuredSpeed);
            findings.push_back({Severity::Tip, "Memory runs at its basic speed", text, "If your memory is rated faster, turn on its XMP or EXPO profile in the BIOS.", SettingsPage::None});
        }
    }

    void CheckPower(const SYSTEM_POWER_STATUS& power, const bool havePower, std::vector<Finding>& findings) {
        constexpr BYTE kOnBattery = 0;
        if (havePower && power.ACLineStatus == kOnBattery) {
            findings.push_back({Severity::Problem, "Running on battery", {}, "Plug the laptop in. On battery, Windows slows the processor and graphics card down.", SettingsPage::None});
        }
        GUID* active = nullptr;
        if (PowerGetActiveScheme(nullptr, &active) != ERROR_SUCCESS || !active) return;
        const GUID plan = *active;
        LocalFree(active);
        if (plan == kPowerSaverPlan) {
            findings.push_back({Severity::Problem, "Windows is set to save power", "Power saver plan", "Choose the Balanced plan and set Power mode to Best performance.", SettingsPage::Power});
            return;
        }
        if (plan != kBalancedPlan) return;
        const HMODULE powrprof = GetModuleHandleW(L"powrprof.dll");
        const auto getPowerMode = powrprof ? reinterpret_cast<GetPowerMode>(GetProcAddress(powrprof, "PowerGetEffectiveOverlayScheme")) : nullptr;
        GUID mode{};
        if (!getPowerMode || getPowerMode(&mode) != ERROR_SUCCESS || mode == kBestPerformanceMode) return;
        if (mode == kBestEfficiencyMode) {
            findings.push_back({Severity::Problem, "Windows is set to save power", "Power mode: Best power efficiency", "Set Power mode to Best performance.", SettingsPage::Power});
        } else {
            findings.push_back({Severity::Tip, "Power mode is Balanced", {}, "Best performance keeps the processor's clock up between frames, which steadies frame times.", SettingsPage::Power});
        }
    }

    struct DisplayModes {
        unsigned width = 0;
        unsigned height = 0;
        unsigned hertz = 0;
        // The highest refresh rate at the current resolution.
        unsigned highestHertz = 0;
    };

    DisplayModes ReadDisplay() {
        MONITORINFOEXW info{};
        info.cbSize = sizeof(info);
        const HMONITOR monitor = MonitorFromWindow(HookRuntime::window, MONITOR_DEFAULTTOPRIMARY);
        const wchar_t* device = monitor && GetMonitorInfoW(monitor, &info) ? info.szDevice : nullptr;
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        DisplayModes result;
        if (!EnumDisplaySettingsW(device, ENUM_CURRENT_SETTINGS, &mode)) return result;
        result.width = mode.dmPelsWidth;
        result.height = mode.dmPelsHeight;
        // 0 and 1 stand for the hardware default.
        result.hertz = mode.dmDisplayFrequency > 1 ? mode.dmDisplayFrequency : 0;
        for (DWORD index = 0; EnumDisplaySettingsW(device, index, &mode); ++index) {
            if (mode.dmPelsWidth == result.width && mode.dmPelsHeight == result.height) result.highestHertz = (std::max)(result.highestHertz, static_cast<unsigned>(mode.dmDisplayFrequency));
        }
        return result;
    }

    void CheckDisplay(const DisplayModes& display, std::vector<Finding>& findings) {
        constexpr unsigned kMeaningfulGain = 5;
        if (display.hertz == 0 || display.highestHertz < display.hertz + kMeaningfulGain) return;
        char title[48];
        char detail[48];
        std::snprintf(title, sizeof(title), "Your monitor runs at %u Hz", display.hertz);
        std::snprintf(detail, sizeof(detail), "It can run at %u Hz.", display.highestHertz);
        findings.push_back({Severity::Problem, title, detail, "Pick the highest refresh rate in Windows display settings, and in the game's video settings when it runs in fullscreen.", SettingsPage::Display});
    }

    struct Adapter {
        LUID luid{};
        std::wstring name;
        std::uint64_t dedicatedMemory = 0;
        bool known = false;
    };

    std::mutex g_adapterMutex;
    Adapter g_gameAdapter;
    std::atomic<bool> g_wantAdapter{false};
    // Presentation thread.
    IUnknown* g_adapterDevice = nullptr;

    bool SameAdapter(const Adapter& a, const Adapter& b) {
        return a.luid.LowPart == b.luid.LowPart && a.luid.HighPart == b.luid.HighPart;
    }

    // The next frame notes the game's adapter; Direct3D 9 never does.
    Adapter GameAdapter(const std::stop_token& stop) {
        constexpr int kTries = 20;
        for (int attempt = 0; attempt < kTries && !stop.stop_requested(); ++attempt) {
            {
                std::lock_guard lock(g_adapterMutex);
                if (g_gameAdapter.known) return g_gameAdapter;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        return {};
    }

    Adapter FastestAdapter() {
        ComPtr<IDXGIFactory6> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return {};
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT index = 0; SUCCEEDED(factory->EnumAdapterByGpuPreference(index, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(adapter.ReleaseAndGetAddressOf()))); ++index) {
            DXGI_ADAPTER_DESC1 description{};
            if (SUCCEEDED(adapter->GetDesc1(&description)) && !(description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) return {description.AdapterLuid, description.Description, description.DedicatedVideoMemory, true};
        }
        return {};
    }

    std::uint64_t Gigabytes(const std::uint64_t bytes) {
        return (bytes + kGigabyte / 2) / kGigabyte;
    }

    std::string GraphicsSummary(const Adapter& adapter) {
        if (!adapter.known) return "Unknown";
        std::string summary = GraphicsName(adapter.name);
        if (adapter.dedicatedMemory >= kGigabyte) {
            char text[32];
            std::snprintf(text, sizeof(text), ", %llu GB", static_cast<unsigned long long>(Gigabytes(adapter.dedicatedMemory)));
            summary += text;
        }
        return summary;
    }

    void CheckGraphics(const Adapter& game, const Adapter& fastest, std::vector<Finding>& findings) {
        if (game.known && fastest.known && !SameAdapter(game, fastest) && fastest.dedicatedMemory > (std::max)(game.dedicatedMemory * 2, kGigabyte)) {
            findings.push_back({Severity::Problem, "The game runs on the built-in graphics", GraphicsName(fastest.name) + " stays idle.", "In Windows graphics settings, set Paladins to High performance, then restart the game.", SettingsPage::Graphics});
            return;
        }
        const Adapter& shown = game.known ? game : fastest;
        if (shown.known && shown.dedicatedMemory >= kGigabyte && shown.dedicatedMemory < 3 * kGigabyte) {
            char title[48];
            std::snprintf(title, sizeof(title), "%llu GB of video memory", static_cast<unsigned long long>(Gigabytes(shown.dedicatedMemory)));
            findings.push_back({Severity::Tip, title, {}, "Use low texture detail in the game's video settings to avoid stutters.", SettingsPage::None});
        }
    }

    constexpr int kUnknownDelay = -1;
    // A check asks by raising the request; the presentation thread answers
    // by setting done to it.
    std::atomic<unsigned> g_delayRequest{0};
    std::atomic<unsigned> g_delayDone{0};
    std::atomic<int> g_delayMicroseconds{kUnknownDelay};

    // Presentation thread. DXGI names the frame that was on screen at the
    // last vertical blank; its Present was stamped here.
    struct DelayProbe {
        struct Stamp {
            UINT present = 0;
            LONGLONG ticks = 0;
        };
        std::array<Stamp, 256> stamps{};
        unsigned request = 0;
        LONGLONG began = 0;
        UINT lastShown = 0;
        bool sawShown = false;
        LONGLONG waited = 0;
        int samples = 0;
    };
    DelayProbe g_delayProbe;

    // With V-Sync the wait for the screen is the game's own choice.
    void MeasureDisplayDelay(IDXGISwapChain* swapChain, const UINT syncInterval) {
        const unsigned request = g_delayRequest.load(std::memory_order_relaxed);
        if (request == g_delayDone.load(std::memory_order_relaxed)) return;

        static const LONGLONG frequency = [] {
            LARGE_INTEGER value{};
            QueryPerformanceFrequency(&value);
            return value.QuadPart;
        }();
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        DelayProbe& probe = g_delayProbe;
        if (probe.request != request) {
            probe = {};
            probe.request = request;
            probe.began = now.QuadPart;
        }

        UINT lastPresent = 0;
        const bool counted = swapChain && syncInterval == 0 && SUCCEEDED(swapChain->GetLastPresentCount(&lastPresent));
        if (counted) {
            // This hook runs before the Present it belongs to.
            const UINT present = lastPresent + 1;
            probe.stamps[present % probe.stamps.size()] = {present, now.QuadPart};
            DXGI_FRAME_STATISTICS shown{};
            if (SUCCEEDED(swapChain->GetFrameStatistics(&shown)) && shown.PresentCount != probe.lastShown) {
                const DelayProbe::Stamp stamp = probe.stamps[shown.PresentCount % probe.stamps.size()];
                if (probe.sawShown && stamp.ticks && stamp.present == shown.PresentCount) {
                    // A frame already on its way out at the blank counts as shown at once.
                    probe.waited += (std::max)(shown.SyncQPCTime.QuadPart - stamp.ticks, 0ll);
                    ++probe.samples;
                }
                probe.lastShown = shown.PresentCount;
                probe.sawShown = true;
            }
        }

        constexpr int kEnoughSamples = 8;
        if (counted && now.QuadPart - probe.began < frequency / 2) return;
        g_delayMicroseconds.store(probe.samples >= kEnoughSamples ? static_cast<int>(probe.waited * 1'000'000 / frequency / probe.samples) : kUnknownDelay, std::memory_order_relaxed);
        g_delayDone.store(request, std::memory_order_release);
    }

    // Microseconds from a finished frame to the screen, measured over the
    // next half second of frames, or kUnknownDelay.
    int DisplayDelay(const std::stop_token& stop) {
        constexpr int kTries = 60;
        const unsigned request = g_delayRequest.fetch_add(1, std::memory_order_relaxed) + 1;
        for (int attempt = 0; attempt < kTries && !stop.stop_requested(); ++attempt) {
            if (g_delayDone.load(std::memory_order_acquire) == request) return g_delayMicroseconds.load(std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        g_delayDone.store(request, std::memory_order_release);
        return kUnknownDelay;
    }

    bool CoversItsMonitor(const HWND window) {
        RECT client{};
        POINT corner{};
        MONITORINFO monitor{};
        monitor.cbSize = sizeof(monitor);
        if (!GetClientRect(window, &client) || !ClientToScreen(window, &corner) || !GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY), &monitor)) return true;
        const RECT& screen = monitor.rcMonitor;
        return corner.x <= screen.left && corner.y <= screen.top && corner.x + client.right >= screen.right && corner.y + client.bottom >= screen.bottom;
    }

    // With them off, Windows cannot show a window's frames past the desktop.
    bool HardwareOverlaysOff() {
        constexpr DWORD kOverlaysOff = 5;
        DWORD value = 0;
        DWORD size = sizeof(value);
        return RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\Dwm", L"OverlayTestMode", RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS && value == kOverlaysOff;
    }

    std::string DelaySummary(const int microseconds) {
        if (microseconds == kUnknownDelay) return {};
        if (microseconds < 1000) return "Under 1 ms";
        return std::to_string((microseconds + 500) / 1000) + " ms";
    }

    void CheckDisplayDelay(const int microseconds, const DisplayModes& display, std::vector<Finding>& findings) {
        // Shown at once, a frame waits less than one refresh; drawn together
        // with the desktop, about two.
        constexpr unsigned kFallbackHertz = 60;
        const int refreshMicroseconds = static_cast<int>(1'000'000 / (display.hertz ? display.hertz : kFallbackHertz));
        if (microseconds == kUnknownDelay || microseconds * 2 < refreshMicroseconds * 3) return;
        const std::string title = "Frames reach the screen " + std::to_string((microseconds + 500) / 1000) + " ms late";
        if (CoversItsMonitor(HookRuntime::window)) {
            findings.push_back({Severity::Problem, title, {}, "Something is drawn over the game, such as another program's overlay, so Windows draws both together and holds every frame for about two screen refreshes. Close overlays you don't use.", SettingsPage::None});
            return;
        }
        const char* detail = HardwareOverlaysOff() ? "The game runs in a window, and hardware overlays are turned off in Windows." : "The game runs in a window.";
        findings.push_back({Severity::Problem, title, detail, "Windows draws a window together with the desktop, which holds every frame for about two screen refreshes. Choose Fullscreen in the game's video settings to show frames at once.", SettingsPage::None});
    }

    DWORD UserValue(const wchar_t* key, const wchar_t* name, const DWORD missing) {
        DWORD value = 0;
        DWORD size = sizeof(value);
        return RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS ? value : missing;
    }

    void CheckWindowsGaming(std::vector<Finding>& findings) {
        if (UserValue(L"Software\\Microsoft\\Windows\\CurrentVersion\\GameDVR", L"HistoricalCaptureEnabled", 0) == 1) {
            findings.push_back({Severity::Tip, "Windows records your games in the background", {}, "Turn off \"Record what happened\" in the capture settings unless you use it.", SettingsPage::Captures});
        }
        if (UserValue(L"Software\\Microsoft\\GameBar", L"AutoGameModeEnabled", 1) == 0) {
            findings.push_back({Severity::Tip, "Game Mode is off", {}, "Game Mode keeps Windows Update and other background work away from the game.", SettingsPage::GameMode});
        }
    }

    struct KnownFile {
        const wchar_t* file;
        const char* name;
    };

    // Overlays and capture tools that hook the game's frames.
    constexpr KnownFile kOverlays[] = {
        {L"DiscordHook64.dll", "Discord"}, {L"GameOverlayRenderer64.dll", "Steam"}, {L"RTSSHooks64.dll", "RivaTuner"}, {L"nvspcap64.dll", "NVIDIA"}, {L"graphics-hook64.dll", "OBS"},
    };

    // Programs that watch every window or record the screen; in match
    // captures they held the Windows lock the game's input waits on.
    constexpr KnownFile kBusyPrograms[] = {
        {L"PowerToys.AlwaysOnTop.exe", "PowerToys Always On Top"}, {L"SteelSeriesGG.exe", "SteelSeries GG"}, {L"wallpaper32.exe", "Wallpaper Engine"}, {L"wallpaper64.exe", "Wallpaper Engine"}, {L"Lively.exe", "Lively Wallpaper"}, {L"Medal.exe", "Medal"}, {L"Overwolf.exe", "Overwolf"},
    };

    void AddName(std::string& names, const KnownFile* begin, const KnownFile* end, const wchar_t* file) {
        for (const KnownFile* known = begin; known != end; ++known) {
            if (_wcsicmp(file, known->file) != 0 || names.find(known->name) != std::string::npos) continue;
            if (!names.empty()) names += ", ";
            names += known->name;
        }
    }

    std::string LoadedOverlays() {
        HMODULE modules[1024];
        DWORD needed = 0;
        const HANDLE process = GetCurrentProcess();
        if (!K32EnumProcessModules(process, modules, sizeof(modules), &needed)) return {};
        const DWORD count = (std::min)(needed / static_cast<DWORD>(sizeof(HMODULE)), static_cast<DWORD>(std::size(modules)));
        std::string names;
        for (DWORD index = 0; index < count; ++index) {
            wchar_t file[MAX_PATH];
            if (K32GetModuleBaseNameW(process, modules[index], file, MAX_PATH)) AddName(names, std::begin(kOverlays), std::end(kOverlays), file);
        }
        return names;
    }

    std::string BusyPrograms() {
        const HANDLE handle = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (handle == INVALID_HANDLE_VALUE) return {};
        const std::unique_ptr<void, HandleCloser> snapshot(handle);
        PROCESSENTRY32W entry{};
        entry.dwSize = sizeof(entry);
        std::string names;
        for (BOOL more = Process32FirstW(snapshot.get(), &entry); more; more = Process32NextW(snapshot.get(), &entry))
            AddName(names, std::begin(kBusyPrograms), std::end(kBusyPrograms), entry.szExeFile);
        return names;
    }

    void CheckOtherPrograms(std::vector<Finding>& findings) {
        if (std::string overlays = LoadedOverlays(); !overlays.empty()) {
            findings.push_back({Severity::Tip, "Overlays draw in the game", std::move(overlays), "Each one adds work to every frame. Turn off the ones you don't use in their own settings.", SettingsPage::None});
        }
        if (std::string programs = BusyPrograms(); !programs.empty()) {
            findings.push_back({Severity::Tip, "Programs that can slow the game", std::move(programs), "They watch windows or record the screen, which makes the game wait now and then. Close them while you play if you don't need them.", SettingsPage::None});
        }
    }

    std::shared_ptr<const Report> Check(const std::stop_token& stop) {
        auto report = std::make_shared<Report>();
        DescribeProcessor(*report);

        SYSTEM_POWER_STATUS power{};
        const bool havePower = GetSystemPowerStatus(&power) != FALSE;
        const MemoryInfo memory = ReadSmbios();
        const std::uint64_t gigabytes = InstalledGigabytes(memory);
        const bool laptop = IsLaptop(memory, power, havePower);
        report->memory = MemorySummary(memory, gigabytes);

        const Adapter game = GameAdapter(stop);
        const Adapter fastest = FastestAdapter();
        report->graphics = GraphicsSummary(game.known ? game : fastest);

        const DisplayModes display = ReadDisplay();
        if (display.width && display.height) {
            report->display = std::to_string(display.width) + " x " + std::to_string(display.height);
            if (display.hertz) report->display += ", " + std::to_string(display.hertz) + " Hz";
        }
        const int displayDelay = DisplayDelay(stop);
        report->displayDelay = DelaySummary(displayDelay);

        std::vector<Finding>& findings = report->findings;
        CheckPower(power, havePower, findings);
        CheckDisplay(display, findings);
        CheckDisplayDelay(displayDelay, display, findings);
        CheckGraphics(game, fastest, findings);
        CheckMemory(memory, gigabytes, laptop, findings);
        CheckWindowsGaming(findings);
        CheckOtherPrograms(findings);
        std::stable_partition(findings.begin(), findings.end(), [](const Finding& finding) { return finding.severity == Severity::Problem; });
        return report;
    }

    struct Worker {
        std::atomic<bool> running{false};
        std::mutex publishedMutex;
        std::shared_ptr<const Report> published;
        std::jthread thread; // Last: joins before the state above is destroyed.
    };

    Worker g_check;
    std::jthread g_opener;

    const wchar_t* SettingsUri(const SettingsPage page) {
        switch (page) {
            case SettingsPage::Power:
                return L"ms-settings:powersleep";
            case SettingsPage::Display:
                return L"ms-settings:display-advanced";
            case SettingsPage::Graphics:
                return L"ms-settings:display-advancedgraphics";
            case SettingsPage::Captures:
                return L"ms-settings:gaming-gamedvr";
            case SettingsPage::GameMode:
                return L"ms-settings:gaming-gamemode";
            default:
                return nullptr;
        }
    }
} // namespace

namespace SystemCheck {
    std::shared_ptr<const Report> Latest(const bool again) {
        std::shared_ptr<const Report> report;
        {
            std::lock_guard lock(g_check.publishedMutex);
            report = g_check.published;
        }
        if ((report && !again) || g_check.running.exchange(true, std::memory_order_acq_rel)) return report;
        // The previous check has finished, so joining returns at once.
        if (g_check.thread.joinable()) g_check.thread.join();
        g_wantAdapter.store(true, std::memory_order_relaxed);
        g_check.thread = std::jthread([](const std::stop_token stop) {
            std::shared_ptr<const Report> result = Check(stop);
            g_wantAdapter.store(false, std::memory_order_relaxed);
            {
                std::lock_guard lock(g_check.publishedMutex);
                g_check.published = std::move(result);
            }
            g_check.running.store(false, std::memory_order_release);
        });
        return report;
    }

    bool Running() {
        return g_check.running.load(std::memory_order_acquire);
    }

    void OnPresent(const ProductPresentFrame& frame) {
        MeasureDisplayDelay(frame.swapChain, frame.syncInterval);
        if (!g_wantAdapter.load(std::memory_order_relaxed)) return;
        const ProductGraphicsDevice& graphics = frame.graphics;
        if (graphics.renderer != ProductRenderer::D3D11 || !graphics.device || graphics.device == g_adapterDevice) return;
        g_adapterDevice = graphics.device;
        ComPtr<IDXGIDevice> device;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC description{};
        if (FAILED(graphics.device->QueryInterface(IID_PPV_ARGS(&device))) || FAILED(device->GetAdapter(&adapter)) || FAILED(adapter->GetDesc(&description))) return;
        std::lock_guard lock(g_adapterMutex);
        g_gameAdapter = {description.AdapterLuid, description.Description, description.DedicatedVideoMemory, true};
    }

    void Open(const SettingsPage page) {
        const wchar_t* uri = SettingsUri(page);
        if (!uri) return;
        if (g_opener.joinable()) g_opener.join();
        g_opener = std::jthread([uri] {
            const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            ShellExecuteW(nullptr, L"open", uri, nullptr, nullptr, SW_SHOWNORMAL);
            if (SUCCEEDED(com)) CoUninitialize();
        });
    }
} // namespace SystemCheck
