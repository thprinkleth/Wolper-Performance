#include "CpuMonitor.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stop_token>
#include <thread>
#include <unordered_map>
#include <utility>
#include <windows.h>
#include <winternl.h>

namespace {
    using namespace CpuMonitor;

    constexpr auto kInterval = std::chrono::seconds(1);
    constexpr ULONGLONG kIdleStopMilliseconds = 3000;
    constexpr std::size_t kProcessesPerCpu = 5;
    // Threads below 1 ms of CPU time per sample (100 ns units) are not looked up.
    constexpr LONGLONG kMinThreadTime = 10'000;
    constexpr NTSTATUS kInfoLengthMismatch = static_cast<NTSTATUS>(0xC0000004);

    using NtQuerySystemInformationFn = NTSTATUS(NTAPI*)(SYSTEM_INFORMATION_CLASS, PVOID, ULONG, PULONG);

    NtQuerySystemInformationFn Query() {
        static const auto query = reinterpret_cast<NtQuerySystemInformationFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation"));
        return query;
    }

    std::string Utf8(const UNICODE_STRING& text) {
        const int length = static_cast<int>(text.Length / sizeof(wchar_t));
        const int size = WideCharToMultiByte(CP_UTF8, 0, text.Buffer, length, nullptr, 0, nullptr, nullptr);
        std::string result(static_cast<std::size_t>((std::max)(size, 0)), '\0');
        WideCharToMultiByte(CP_UTF8, 0, text.Buffer, length, result.data(), size, nullptr, nullptr);
        return result;
    }

    int IdealCpu(const DWORD threadId) {
        const HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, threadId);
        if (!thread) return -1;
        PROCESSOR_NUMBER ideal{};
        const BOOL found = GetThreadIdealProcessorEx(thread, &ideal);
        CloseHandle(thread);
        return found ? ideal.Number : -1;
    }

    using PinnedThreads = std::array<PinnedThread, 2>;

    int ThreadCpu(const PinnedThreads& pinned, const DWORD threadId) {
        for (const PinnedThread& thread : pinned)
            if (thread.thread == threadId && thread.cpu >= 0) return thread.cpu;
        return IdealCpu(threadId);
    }

    void AddShare(std::vector<ProcessShare>& shares, const std::string& name, const float share) {
        const auto existing = std::find_if(shares.begin(), shares.end(), [&](const ProcessShare& entry) { return entry.name == name; });
        if (existing != shares.end())
            existing->share += share;
        else
            shares.push_back({name, share});
    }

    class Sampler {
    public:
        // The first call records a baseline and returns null.
        std::shared_ptr<const Snapshot> Sample(const PinnedThreads& pinned) {
            std::vector<CpuTimes> current = ReadCpuTimes();
            const bool hasBaseline = !current.empty() && m_cpuTimes.size() == current.size();
            std::vector<CpuTimes> elapsed(current.size());
            if (hasBaseline) {
                for (std::size_t cpu = 0; cpu < current.size(); ++cpu)
                    elapsed[cpu] = {current[cpu].idle - m_cpuTimes[cpu].idle, current[cpu].total - m_cpuTimes[cpu].total, current[cpu].interrupts - m_cpuTimes[cpu].interrupts};
            }
            m_cpuTimes = std::move(current);

            std::vector<std::vector<ProcessShare>> shares(elapsed.size());
            if (ReadProcesses()) AttributeThreads(pinned, elapsed, shares);
            if (!hasBaseline) return nullptr;

            auto snapshot = std::make_shared<Snapshot>();
            int coreNumber = -1;
            int previousCore = -1;
            for (const CpuSet& set : UsableCpuSets()) {
                if (set.core != previousCore) {
                    previousCore = set.core;
                    ++coreNumber;
                }
                Cpu cpu{set, coreNumber};
                if (set.cpu < static_cast<int>(elapsed.size())) {
                    const CpuTimes& time = elapsed[set.cpu];
                    if (time.total > 0) {
                        cpu.usage = static_cast<float>(time.total - time.idle) / static_cast<float>(time.total);
                        cpu.interrupts = static_cast<float>(time.interrupts) / static_cast<float>(time.total);
                    }
                    cpu.processes = std::move(shares[set.cpu]);
                    std::sort(cpu.processes.begin(), cpu.processes.end(), [](const ProcessShare& left, const ProcessShare& right) { return left.share > right.share; });
                    if (cpu.processes.size() > kProcessesPerCpu) cpu.processes.resize(kProcessesPerCpu);
                }
                snapshot->cpus.push_back(std::move(cpu));
            }
            return snapshot;
        }

    private:
        bool ReadProcesses() {
            const auto query = Query();
            if (!query) return false;
            if (m_processes.empty()) m_processes.resize(1 << 20);
            for (int attempt = 0; attempt < 4; ++attempt) {
                ULONG length = 0;
                const NTSTATUS status = query(SystemProcessInformation, m_processes.data(), static_cast<ULONG>(m_processes.size()), &length);
                if (status >= 0) return true;
                if (status != kInfoLengthMismatch) return false;
                // Leave room for processes that start before the next call.
                m_processes.resize(length + (64 << 10));
            }
            return false;
        }

        void AttributeThreads(const PinnedThreads& pinned, const std::vector<CpuTimes>& elapsed, std::vector<std::vector<ProcessShare>>& shares) {
            std::unordered_map<DWORD, LONGLONG> threadTimes;
            threadTimes.reserve(m_threadTimes.size());
            std::vector<LONGLONG> processTime(elapsed.size());
            for (const BYTE* at = m_processes.data();; at += reinterpret_cast<const SYSTEM_PROCESS_INFORMATION*>(at)->NextEntryOffset) {
                const auto* process = reinterpret_cast<const SYSTEM_PROCESS_INFORMATION*>(at);
                const auto* threads = reinterpret_cast<const SYSTEM_THREAD_INFORMATION*>(process + 1);
                bool busy = false;
                // The idle process has one thread per CPU; its time is not load.
                for (ULONG index = 0; process->UniqueProcessId && index < process->NumberOfThreads; ++index) {
                    const SYSTEM_THREAD_INFORMATION& thread = threads[index];
                    const DWORD id = HandleToULong(thread.ClientId.UniqueThread);
                    // Reserved1 starts with kernel and user time.
                    const LONGLONG time = thread.Reserved1[0].QuadPart + thread.Reserved1[1].QuadPart;
                    threadTimes[id] = time;
                    const auto previous = m_threadTimes.find(id);
                    if (previous == m_threadTimes.end() || time - previous->second < kMinThreadTime) continue;
                    const int cpu = ThreadCpu(pinned, id);
                    if (cpu < 0 || cpu >= static_cast<int>(processTime.size())) continue;
                    processTime[cpu] += time - previous->second;
                    busy = true;
                }
                if (busy) {
                    const std::string name = Utf8(process->ImageName);
                    for (std::size_t cpu = 0; cpu < processTime.size(); ++cpu) {
                        if (processTime[cpu] && elapsed[cpu].total > 0) AddShare(shares[cpu], name, static_cast<float>(processTime[cpu]) / static_cast<float>(elapsed[cpu].total));
                        processTime[cpu] = 0;
                    }
                }
                if (!process->NextEntryOffset) break;
            }
            m_threadTimes = std::move(threadTimes);
        }

        std::vector<CpuTimes> m_cpuTimes;
        std::unordered_map<DWORD, LONGLONG> m_threadTimes;
        std::vector<BYTE> m_processes;
    };

    struct Worker {
        void Run(const std::stop_token stop) {
            Sampler sampler;
            std::mutex mutex;
            std::condition_variable_any wake;
            std::unique_lock lock(mutex);
            while (!stop.stop_requested() && Watched()) {
                if (auto snapshot = sampler.Sample({game.load(std::memory_order_relaxed), render.load(std::memory_order_relaxed)})) {
                    std::lock_guard publishedLock(publishedMutex);
                    published = std::move(snapshot);
                }
                wake.wait_for(lock, stop, kInterval, [] { return false; });
            }
            // The last snapshot stays published so a reopened menu shows the
            // CPUs at once; the next sample refreshes their usage.
            running.store(false, std::memory_order_release);
        }
        bool Watched() const {
            // Read before the clock so a newer timestamp cannot wrap the difference.
            const ULONGLONG last = lastWatched.load(std::memory_order_relaxed);
            return GetTickCount64() - last < kIdleStopMilliseconds;
        }

        std::atomic<ULONGLONG> lastWatched{0};
        std::atomic<PinnedThread> game{};
        std::atomic<PinnedThread> render{};
        std::atomic<bool> running{false};
        std::mutex publishedMutex;
        std::shared_ptr<const Snapshot> published;
        std::jthread thread; // Last: joins before the state above is destroyed.
    };

    Worker g_worker;

    // Bits of the logical processors whose last-level cache is larger than
    // other cores'. Zero when every core has the same cache or the PC has
    // several processor groups, which no such CPU needs.
    KAFFINITY ReadExtraCacheMask() {
        if (GetActiveProcessorGroupCount() != 1) return 0;
        DWORD length = 0;
        GetLogicalProcessorInformationEx(RelationCache, nullptr, &length);
        std::vector<BYTE> buffer(length);
        if (!length || !GetLogicalProcessorInformationEx(RelationCache, reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data()), &length)) return 0;
        struct LastLevelCache {
            KAFFINITY mask;
            DWORD size;
        };
        std::vector<LastLevelCache> caches;
        BYTE lastLevel = 0;
        for (const BYTE* at = buffer.data(); at < buffer.data() + length; at += reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(at)->Size) {
            const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(at);
            if (info->Relationship != RelationCache || info->Cache.Level < lastLevel) continue;
            if (info->Cache.Level > lastLevel) {
                lastLevel = info->Cache.Level;
                caches.clear();
            }
            caches.push_back({info->Cache.GroupMask.Mask, info->Cache.CacheSize});
        }
        if (caches.size() < 2) return 0;
        DWORD largest = 0;
        DWORD smallest = MAXDWORD;
        for (const LastLevelCache& cache : caches) {
            largest = (std::max)(largest, cache.size);
            smallest = (std::min)(smallest, cache.size);
        }
        if (largest == smallest) return 0;
        KAFFINITY mask = 0;
        for (const LastLevelCache& cache : caches)
            if (cache.size == largest) mask |= cache.mask;
        return mask;
    }

    KAFFINITY ExtraCacheMask() {
        static const KAFFINITY mask = ReadExtraCacheMask();
        return mask;
    }
} // namespace

namespace CpuMonitor {
    std::vector<CpuSet> SystemCpuSets() {
        ULONG length = 0;
        GetSystemCpuSetInformation(nullptr, 0, &length, GetCurrentProcess(), 0);
        std::vector<BYTE> buffer(length);
        if (!length || !GetSystemCpuSetInformation(reinterpret_cast<SYSTEM_CPU_SET_INFORMATION*>(buffer.data()), length, &length, GetCurrentProcess(), 0)) return {};
        std::vector<CpuSet> sets;
        for (const BYTE* at = buffer.data(); at < buffer.data() + length; at += reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(at)->Size) {
            const auto* info = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(at);
            // Allocated sets are reserved for other processes.
            if (info->Type != CpuSetInformation || info->CpuSet.Allocated) continue;
            const auto& set = info->CpuSet;
            sets.push_back({set.Id, set.LogicalProcessorIndex, set.CoreIndex, set.EfficiencyClass, set.SchedulingClass, HasExtraCache(set.LogicalProcessorIndex)});
        }
        std::sort(sets.begin(), sets.end(), [](const CpuSet& left, const CpuSet& right) { return std::pair(left.core, left.cpu) < std::pair(right.core, right.cpu); });
        return sets;
    }

    std::vector<CpuSet> UsableCpuSets() {
        std::vector<CpuSet> sets = SystemCpuSets();
        DWORD_PTR process = 0;
        DWORD_PTR system = 0;
        // Both masks are zero for a process that spans processor groups.
        if (GetActiveProcessorGroupCount() == 1 && GetProcessAffinityMask(GetCurrentProcess(), &process, &system) && process) {
            std::erase_if(sets, [process](const CpuSet& set) { return !((process >> set.cpu) & 1); });
        }
        return sets;
    }

    int ExtraCacheCores() {
        static const int cores = [] {
            int count = 0;
            int previousCore = -1;
            for (const CpuSet& set : SystemCpuSets()) {
                if (!set.extraCache || set.core == previousCore) continue;
                previousCore = set.core;
                ++count;
            }
            return count;
        }();
        return cores;
    }

    bool HasExtraCache(const int cpu) {
        return cpu >= 0 && cpu < 64 && ((ExtraCacheMask() >> cpu) & 1);
    }

    std::vector<CpuTimes> ReadCpuTimes() {
        const auto query = Query();
        if (!query) return {};
        std::vector<SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION> info(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
        ULONG length = 0;
        if (query(SystemProcessorPerformanceInformation, info.data(), static_cast<ULONG>(info.size() * sizeof(info[0])), &length) < 0) return {};
        std::vector<CpuTimes> times((std::min)(info.size(), length / sizeof(info[0])));
        for (std::size_t cpu = 0; cpu < times.size(); ++cpu) {
            const auto& entry = info[cpu];
            // Kernel time includes idle time; Reserved1 holds DPC and interrupt time.
            times[cpu] = {entry.IdleTime.QuadPart, entry.KernelTime.QuadPart + entry.UserTime.QuadPart, entry.Reserved1[0].QuadPart + entry.Reserved1[1].QuadPart};
        }
        return times;
    }

    std::shared_ptr<const Snapshot> Watch(const PinnedThread game, const PinnedThread render) {
        g_worker.lastWatched.store(GetTickCount64(), std::memory_order_relaxed);
        g_worker.game.store(game, std::memory_order_relaxed);
        g_worker.render.store(render, std::memory_order_relaxed);
        if (!g_worker.running.exchange(true, std::memory_order_acq_rel)) {
            // The previous worker has finished, so joining returns at once.
            if (g_worker.thread.joinable()) g_worker.thread.join();
            g_worker.thread = std::jthread([](const std::stop_token stop) { g_worker.Run(stop); });
        }
        std::lock_guard lock(g_worker.publishedMutex);
        return g_worker.published;
    }
} // namespace CpuMonitor
