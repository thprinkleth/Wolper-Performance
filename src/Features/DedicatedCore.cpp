#include "DedicatedCore.h"
#include "CoreClearing.h"
#include "CpuMonitor.h"

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <climits>
#include <cstdint>
#include <utility>
#include <vector>
#include <windows.h>

namespace {
    using CpuMonitor::CpuSet;
    using CpuMonitor::CpuTimes;
    using DedicatedCore::Request;
    using DedicatedCore::Status;

    constexpr ULONGLONG kMeasureMilliseconds = 2000;
    // Interrupts and deferred device work preempt a pinned thread and cannot
    // be moved to another CPU, unlike the programs in the busy share.
    constexpr double kInterruptWeight = 8.0;
    // Windows ranks cores by how high they boost (CPU set scheduling class,
    // from CPPC preferred cores on AMD and Turbo Boost Max on Intel); the top
    // core of a die runs 100 to 200 MHz above its bottom one. Between cores
    // about as quiet, the faster one wins: the top core counts this much
    // less busy, summed over its CPUs.
    constexpr double kFastestCoreCredit = 0.06;

    // Fractions of the measurement, indexed by logical processor.
    struct CpuLoad {
        double busy = 0.0;
        double interrupts = 0.0;
    };

    std::atomic<Status> g_status{Status::Off};
    std::atomic<int> g_cpu{-1};
    std::atomic<DWORD> g_gameThread{0};
    std::atomic<DWORD> g_renderThread{0};
    // A pin is the render thread's CPU set id in the high half and its
    // logical processor plus one in the low half; zero is no core. The game
    // thread publishes the wanted pin and the render thread the one it took.
    std::atomic<std::uint64_t> g_renderPin{0};
    std::atomic<std::uint64_t> g_appliedRenderPin{0};
    std::atomic<bool> g_renderWanted{false};
    std::atomic<bool> g_renderRefused{false};
    std::atomic<bool> g_onCacheCores{false};
    thread_local std::uint64_t t_renderPin = 0;

    // Game thread.
    Request g_request;
    bool g_settled = true; // Whether g_request has been applied.
    bool g_reserved = false;
    // The process affinity from before the game was held on the cores with
    // extra cache; zero while it is not held there.
    DWORD_PTR g_savedAffinity = 0;
    std::vector<CpuTimes> g_baseline;
    ULONGLONG g_measureStart = 0;
    std::vector<CpuLoad> g_loads;

    std::vector<CpuLoad> MeasuredLoads(const std::vector<CpuTimes>& before, const std::vector<CpuTimes>& after) {
        if (before.size() != after.size()) return {};
        std::vector<CpuLoad> loads(after.size());
        for (std::size_t cpu = 0; cpu < after.size(); ++cpu) {
            const long long total = after[cpu].total - before[cpu].total;
            if (total <= 0) continue;
            const long long idle = after[cpu].idle - before[cpu].idle;
            const long long interrupts = after[cpu].interrupts - before[cpu].interrupts;
            loads[cpu] = {static_cast<double>(total - idle) / static_cast<double>(total), static_cast<double>(interrupts) / static_cast<double>(total)};
        }
        return loads;
    }

    // The quieter CPU of the least loaded full-speed physical core other than
    // `excludedCore`, with faster cores counting a little less loaded.
    const CpuSet* QuietestCpu(const std::vector<CpuSet>& sets, const std::vector<CpuLoad>& loads, const double interruptWeight, const int excludedCore) {
        if (loads.empty()) return nullptr;
        const auto cost = [&](const CpuSet& set) {
            const auto cpu = static_cast<std::size_t>(set.cpu);
            // A CPU outside the measurement counts as busy.
            if (cpu >= loads.size()) return 1.0;
            return loads[cpu].busy + interruptWeight * loads[cpu].interrupts;
        };
        int fullSpeed = INT_MIN;
        int slowestRank = INT_MAX;
        int fastestRank = INT_MIN;
        for (const CpuSet& set : sets) {
            fullSpeed = (std::max)(fullSpeed, set.efficiencyClass);
            slowestRank = (std::min)(slowestRank, set.schedulingClass);
            fastestRank = (std::max)(fastestRank, set.schedulingClass);
        }
        const auto speedCredit = [&](const CpuSet& set) {
            if (fastestRank <= slowestRank) return 0.0;
            return kFastestCoreCredit * static_cast<double>(set.schedulingClass - slowestRank) / static_cast<double>(fastestRank - slowestRank);
        };
        const CpuSet* best = nullptr;
        double bestCoreCost = DBL_MAX;
        for (std::size_t first = 0, end = 0; first < sets.size(); first = end) {
            double coreCost = -speedCredit(sets[first]);
            const CpuSet* quietest = &sets[first];
            for (end = first; end < sets.size() && sets[end].core == sets[first].core; ++end) {
                coreCost += cost(sets[end]);
                if (cost(sets[end]) < cost(*quietest)) quietest = &sets[end];
            }
            if (sets[first].efficiencyClass != fullSpeed || sets[first].core == excludedCore || coreCost >= bestCoreCost) continue;
            bestCoreCost = coreCost;
            best = quietest;
        }
        return best;
    }

    const CpuSet* FindCpu(const std::vector<CpuSet>& sets, const int cpu) {
        const auto found = std::find_if(sets.begin(), sets.end(), [cpu](const CpuSet& set) { return set.cpu == cpu; });
        return found == sets.end() ? nullptr : &*found;
    }

    void Unreserve() {
        if (g_reserved) {
            SetThreadSelectedCpuSets(GetCurrentThread(), nullptr, 0);
            SetProcessDefaultCpuSets(GetCurrentProcess(), nullptr, 0);
            g_reserved = false;
        }
        if (g_savedAffinity) {
            SetProcessAffinityMask(GetCurrentProcess(), g_savedAffinity);
            g_savedAffinity = 0;
        }
        g_renderPin.store(0, std::memory_order_release);
        g_cpu.store(-1, std::memory_order_relaxed);
        g_onCacheCores.store(false, std::memory_order_relaxed);
    }

    // CPU sets of the cores without extra cache, for the programs moved off
    // the cores with it.
    std::vector<ULONG> IdsWithoutExtraCache() {
        std::vector<ULONG> ids;
        for (const CpuSet& set : CpuMonitor::SystemCpuSets())
            if (!set.extraCache) ids.push_back(set.id);
        return ids;
    }

    // CPU sets give way to core parking: when Windows parks the cores with
    // extra cache, which the AMD V-Cache driver does in its frequency mode,
    // every thread moves to the other die. An affinity mask holds them.
    bool HoldOnCpus(const std::vector<CpuSet>& sets) {
        DWORD_PTR current = 0;
        DWORD_PTR system = 0;
        if (!GetProcessAffinityMask(GetCurrentProcess(), &current, &system)) return false;
        DWORD_PTR mask = 0;
        for (const CpuSet& set : sets) {
            if (set.cpu >= 0 && set.cpu < 64) mask |= DWORD_PTR{1} << set.cpu;
        }
        if (!mask || !SetProcessAffinityMask(GetCurrentProcess(), mask)) return false;
        g_savedAffinity = current;
        return true;
    }

    // CPU Sets are per-process scheduling hints. The game thread and the
    // render thread each get one CPU, and the process default (used by every
    // thread without its own selection, including future ones) leaves those
    // CPUs' whole physical cores out, so the game's workers stop sharing
    // them. Other programs can still use them unless they are moved away.
    // With `cacheCores` all of this stays within the cores with extra cache,
    // and moved programs leave every one of those cores.
    bool Reserve(const Request& request) {
        std::vector<CpuSet> sets = CpuMonitor::UsableCpuSets();
        const bool cacheCores = request.cacheCores && std::any_of(sets.begin(), sets.end(), [](const CpuSet& set) { return set.extraCache; });
        if (cacheCores) std::erase_if(sets, [](const CpuSet& set) { return !set.extraCache; });
        if (cacheCores && !HoldOnCpus(sets)) return false;
        const double interruptWeight = request.avoidInterrupts ? kInterruptWeight : 0.0;
        const CpuSet* game = request.gameCpu >= 0 ? FindCpu(sets, request.gameCpu) : QuietestCpu(sets, g_loads, interruptWeight, -1);
        if (!game) return false;
        const CpuSet* render = nullptr;
        if (request.renderCore) render = request.renderCpu >= 0 ? FindCpu(sets, request.renderCpu) : QuietestCpu(sets, g_loads, interruptWeight, game->core);
        // A render CPU on the game's core would take back what that thread got.
        if (render && render->core == game->core) render = nullptr;

        const auto unreserved = [&] {
            std::vector<ULONG> ids;
            for (const CpuSet& set : sets)
                if (set.core != game->core && (!render || set.core != render->core)) ids.push_back(set.id);
            return ids;
        };
        std::vector<ULONG> others = unreserved();
        // With too few cores only the game thread keeps one.
        if (others.empty() && render) {
            render = nullptr;
            others = unreserved();
        }
        if (others.empty() || !SetProcessDefaultCpuSets(GetCurrentProcess(), others.data(), static_cast<ULONG>(others.size()))) return false;
        g_reserved = true;
        const ULONG gameSet = game->id;
        if (!SetThreadSelectedCpuSets(GetCurrentThread(), &gameSet, 1)) return false;

        g_cpu.store(game->cpu, std::memory_order_relaxed);
        g_onCacheCores.store(cacheCores, std::memory_order_relaxed);
        g_renderWanted.store(request.renderCore, std::memory_order_relaxed);
        g_renderRefused.store(false, std::memory_order_relaxed);
        g_renderPin.store(render ? (static_cast<std::uint64_t>(render->id) << 32) | static_cast<std::uint32_t>(render->cpu + 1) : 0, std::memory_order_release);
        std::vector<ULONG> allowed;
        if (request.clearOtherPrograms) allowed = cacheCores ? IdsWithoutExtraCache() : std::move(others);
        CoreClearing::Apply(std::move(allowed));
        return true;
    }
} // namespace

namespace DedicatedCore {
    void Update(const Request& request) {
        g_gameThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
        if (!(request == g_request)) {
            // A measurement lasts for as long as the feature stays on.
            if (!request.enabled) g_loads.clear();
            g_request = request;
            g_settled = false;
        }
        if (g_settled) return;

        if (!request.enabled) {
            Unreserve();
            CoreClearing::Apply({});
            g_status.store(Status::Off, std::memory_order_release);
            g_settled = true;
            return;
        }
        const bool automatic = request.gameCpu < 0 || (request.renderCore && request.renderCpu < 0);
        if (automatic && g_loads.empty()) {
            if (g_status.load(std::memory_order_relaxed) != Status::Choosing) {
                g_baseline = CpuMonitor::ReadCpuTimes();
                g_measureStart = GetTickCount64();
                g_status.store(Status::Choosing, std::memory_order_release);
                return;
            }
            if (GetTickCount64() - g_measureStart < kMeasureMilliseconds) return;
            g_loads = MeasuredLoads(g_baseline, CpuMonitor::ReadCpuTimes());
        }

        // The old cores go first so the new ones never overlap them.
        Unreserve();
        const bool reserved = Reserve(request);
        if (!reserved) {
            Unreserve();
            CoreClearing::Apply({});
        }
        g_status.store(reserved ? Status::Active : Status::Failed, std::memory_order_release);
        g_settled = true;
    }

    void OnPresent() {
        const DWORD thread = GetCurrentThreadId();
        const std::uint64_t pin = g_renderPin.load(std::memory_order_acquire);
        // A game that draws on its main thread has no second thread to move.
        if (thread == g_gameThread.load(std::memory_order_relaxed)) {
            if (pin) g_renderRefused.store(true, std::memory_order_relaxed);
            return;
        }
        g_renderThread.store(thread, std::memory_order_relaxed);
        if (pin == t_renderPin) return;

        // Not retried: Windows would refuse the same request every frame.
        t_renderPin = pin;
        const ULONG set = static_cast<ULONG>(pin >> 32);
        if (pin ? SetThreadSelectedCpuSets(GetCurrentThread(), &set, 1) : SetThreadSelectedCpuSets(GetCurrentThread(), nullptr, 0)) {
            g_appliedRenderPin.store(pin, std::memory_order_release);
        } else {
            g_renderRefused.store(true, std::memory_order_relaxed);
        }
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_acquire);
    }

    Status RenderStatus() {
        if (CurrentStatus() != Status::Active || !g_renderWanted.load(std::memory_order_relaxed)) return Status::Off;
        const std::uint64_t pin = g_renderPin.load(std::memory_order_acquire);
        if (!pin || g_renderRefused.load(std::memory_order_relaxed)) return Status::Failed;
        return g_appliedRenderPin.load(std::memory_order_acquire) == pin ? Status::Active : Status::Choosing;
    }

    int ReservedCpu() {
        return g_cpu.load(std::memory_order_relaxed);
    }

    int RenderCpu() {
        return static_cast<int>(static_cast<std::uint32_t>(g_appliedRenderPin.load(std::memory_order_acquire))) - 1;
    }

    bool OnCacheCores() {
        return g_onCacheCores.load(std::memory_order_relaxed);
    }

    unsigned long GameThread() {
        return g_gameThread.load(std::memory_order_relaxed);
    }

    unsigned long RenderThread() {
        return g_renderThread.load(std::memory_order_relaxed);
    }

    void NoteGameThread() {
        const DWORD thread = GetCurrentThreadId();
        if (thread != g_gameThread.load(std::memory_order_relaxed)) g_gameThread.store(thread, std::memory_order_relaxed);
        if (g_renderThread.load(std::memory_order_relaxed) == thread) g_renderThread.store(0, std::memory_order_relaxed);
    }

    void NoteRenderThread() {
        const DWORD thread = GetCurrentThreadId();
        if (thread != g_gameThread.load(std::memory_order_relaxed) && thread != g_renderThread.load(std::memory_order_relaxed)) g_renderThread.store(thread, std::memory_order_relaxed);
    }
} // namespace DedicatedCore
