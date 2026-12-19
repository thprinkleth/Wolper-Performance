#include "CoreClearing.h"
#include "CpuMonitor.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <utility>
#include <windows.h>
#include <tlhelp32.h>

namespace {
    constexpr auto kRescanInterval = std::chrono::seconds(5);
    constexpr DWORD kProcessAccess = PROCESS_SET_LIMITED_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION;

    using GetProcessDefaultCpuSetsFn = BOOL(WINAPI*)(HANDLE, PULONG, ULONG, PULONG);
    using SetProcessDefaultCpuSetsFn = BOOL(WINAPI*)(HANDLE, const ULONG*, ULONG);

    struct CpuSetApi {
        GetProcessDefaultCpuSetsFn get = nullptr;
        SetProcessDefaultCpuSetsFn set = nullptr;
        bool supported = false;
    };

    // Wine exports GetProcessDefaultCpuSets as an unimplemented stub that
    // raises EXCEPTION_WINE_STUB when called, and its process list only shows
    // prefix helpers anyway. Resolve dynamically so we never import it directly
    // and disable core clearing cleanly on Wine/Proton.
    const CpuSetApi& Api() {
        static const CpuSetApi api = [] {
            CpuSetApi resolved;
            if (const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"); ntdll && GetProcAddress(ntdll, "wine_get_version")) return resolved;
            const HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
            if (!kernel32) return resolved;
            resolved.get = reinterpret_cast<GetProcessDefaultCpuSetsFn>(GetProcAddress(kernel32, "GetProcessDefaultCpuSets"));
            resolved.set = reinterpret_cast<SetProcessDefaultCpuSetsFn>(GetProcAddress(kernel32, "SetProcessDefaultCpuSets"));
            resolved.supported = resolved.get && resolved.set;
            return resolved;
        }();
        return api;
    }

    struct Moved {
        DWORD process = 0;
        ULONGLONG created = 0;
    };

    std::array<Moved, 1024> g_moved;
    std::atomic<std::size_t> g_movedCount{0};
    std::atomic<int> g_movedPrograms{-1};

    ULONGLONG CreationTime(const HANDLE process) {
        FILETIME created{};
        FILETIME exited{};
        FILETIME kernel{};
        FILETIME user{};
        if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return 0;
        return (static_cast<ULONGLONG>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
    }

    std::optional<std::vector<ULONG>> DefaultCpuSets(const HANDLE process) {
        const auto& api = Api();
        if (!api.supported) return std::nullopt;
        ULONG count = 0;
        if (api.get(process, nullptr, 0, &count)) return std::vector<ULONG>{};
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) return std::nullopt;
        std::vector<ULONG> ids(count);
        if (!api.get(process, ids.data(), count, &count)) return std::nullopt;
        ids.resize(count);
        return ids;
    }

    // A default this feature could have set itself: whole cores left out and
    // every other CPU kept. Any other choice is the program's own.
    bool LeavesOutWholeCores(std::vector<ULONG> ids, const std::vector<CpuMonitor::CpuSet>& sets) {
        std::sort(ids.begin(), ids.end());
        const auto listed = [&](const CpuMonitor::CpuSet& set) { return std::binary_search(ids.begin(), ids.end(), set.id); };
        std::vector<int> leftOut;
        std::size_t kept = 0;
        for (const CpuMonitor::CpuSet& set : sets) {
            if (listed(set))
                ++kept;
            else if (std::find(leftOut.begin(), leftOut.end(), set.core) == leftOut.end())
                leftOut.push_back(set.core);
        }
        if (kept != ids.size() || leftOut.empty()) return false;
        return std::none_of(sets.begin(), sets.end(), [&](const CpuMonitor::CpuSet& set) { return listed(set) && std::find(leftOut.begin(), leftOut.end(), set.core) != leftOut.end(); });
    }

    bool IsMoved(const DWORD process) {
        const Moved* first = g_moved.data();
        return std::any_of(first, first + g_movedCount.load(std::memory_order_relaxed), [process](const Moved& moved) { return moved.process == process; });
    }

    bool Move(const DWORD process, const std::vector<ULONG>& allowed, const std::vector<CpuMonitor::CpuSet>& sets) {
        const std::size_t count = g_movedCount.load(std::memory_order_relaxed);
        if (count == g_moved.size()) return false;
        const HANDLE handle = OpenProcess(kProcessAccess, FALSE, process);
        if (!handle) return false;
        const auto current = DefaultCpuSets(handle);
        const bool moved = current && (current->empty() || LeavesOutWholeCores(*current, sets)) && Api().set(handle, allowed.data(), static_cast<ULONG>(allowed.size()));
        if (moved) {
            g_moved[count] = {process, CreationTime(handle)};
            g_movedCount.store(count + 1, std::memory_order_release);
        }
        CloseHandle(handle);
        return moved;
    }

    int MovePrograms(const std::vector<ULONG>& allowed) {
        const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snapshot == INVALID_HANDLE_VALUE) return 0;
        const std::vector<CpuMonitor::CpuSet> sets = CpuMonitor::SystemCpuSets();
        PROCESSENTRY32W entry{sizeof(entry)};
        int moved = 0;
        for (BOOL found = Process32FirstW(snapshot, &entry); found; found = Process32NextW(snapshot, &entry)) {
            const DWORD process = entry.th32ProcessID;
            if (process == GetCurrentProcessId()) continue;
            if (IsMoved(process) || Move(process, allowed, sets)) ++moved;
        }
        CloseHandle(snapshot);
        return moved;
    }

    void Restore() {
        const std::size_t count = g_movedCount.load(std::memory_order_acquire);
        for (std::size_t index = 0; index < count; ++index) {
            const Moved& moved = g_moved[index];
            const HANDLE handle = OpenProcess(kProcessAccess, FALSE, moved.process);
            if (!handle) continue;
            // The id may belong to a different program by now.
            if (CreationTime(handle) == moved.created) Api().set(handle, nullptr, 0);
            CloseHandle(handle);
        }
        g_movedCount.store(0, std::memory_order_release);
    }

    class Worker {
    public:
        ~Worker() {
            thread_.request_stop();
            if (thread_.joinable()) thread_.join();
            Restore();
        }

        void Apply(std::vector<ULONG> allowed) {
            {
                const std::lock_guard lock(mutex_);
                if (allowed == allowed_) return;
                allowed_ = std::move(allowed);
            }
            wake_.notify_all();
            if (!thread_.joinable()) thread_ = std::jthread([this](const std::stop_token stop) { Run(stop); });
        }

    private:
        void Run(const std::stop_token stop) {
            std::vector<ULONG> applied;
            while (!stop.stop_requested()) {
                std::vector<ULONG> allowed;
                {
                    const std::lock_guard lock(mutex_);
                    allowed = allowed_;
                }
                if (allowed != applied) Restore();
                applied = std::move(allowed);
                g_movedPrograms.store(applied.empty() ? -1 : MovePrograms(applied), std::memory_order_relaxed);

                std::unique_lock lock(mutex_);
                wake_.wait_for(lock, stop, kRescanInterval, [&] { return allowed_ != applied; });
            }
            Restore();
        }

        std::mutex mutex_;
        std::condition_variable_any wake_;
        std::vector<ULONG> allowed_;
        std::jthread thread_; // Last: joins before the state above is destroyed.
    };

    Worker g_worker;
} // namespace

namespace CoreClearing {
    void Apply(std::vector<unsigned long> allowed) {
        if (!Api().supported) return;
        g_worker.Apply(std::move(allowed));
    }

    int MovedPrograms() {
        return g_movedPrograms.load(std::memory_order_relaxed);
    }

    bool Supported() {
        return Api().supported;
    }
} // namespace CoreClearing
