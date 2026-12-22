#include "SlowFrameWatch.h"

#include <windows.h>
#include <psapi.h>

#include <intrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "EngineOptions.h"
#include "src/Platform/ModuleScanner.h"

namespace {
    using MatchHistory::SlowKind;

    // A frame is slow once it runs this far past the usual one, whichever is
    // more.
    constexpr double kMarginMilliseconds = 1.0;
    constexpr double kMarginShare = 0.5;
    // This many slow frames in a row are a new usual length, such as a frame
    // limit that was just set.
    constexpr int kNewUsualFrames = 8;
    constexpr double kUsualFrames = 64.0;
    constexpr double kSampleSpacingMilliseconds = 1.0;
    constexpr int kSamplesPerFrame = 32;
    constexpr std::size_t kStackBytes = 128 * 1024;
    // Room behind the copy for an unwind step that reads past its end.
    constexpr std::size_t kStackSlackBytes = 64 * 1024;
    constexpr int kStackFrames = 64;
    constexpr std::size_t kScanBytes = 16 * 1024;
    constexpr std::size_t kCallerLevels = 5;
    constexpr std::size_t kSiteLimit = 1024;
    constexpr std::size_t kSavedSites = 40;
    constexpr std::size_t kSavedCauses = 8;
    constexpr DWORD64 kLowestCodeAddress = 0x10000;
    // Stands for every address outside a module, which is code made at run
    // time.
    constexpr DWORD64 kGeneratedCode = 1;
    // UObject::CollectGarbage.
    constexpr char kCleanUpPattern[] = "48 8B C4 55 41 54 41 55 41 56 41 57 48 8D A8 08 FF FF FF 48 81 EC D0 01 00 00 48 C7 45 A8 FE FF FF FF 48 89 58 08 48 89 70 10 48 89 78 18 0F 29 70 C8 0F 29 78 B8";

    struct HandleCloser {
        void operator()(const HANDLE handle) const {
            CloseHandle(handle);
        }
    };
    using Handle = std::unique_ptr<void, HandleCloser>;

    LONGLONG Ticks() {
        LARGE_INTEGER ticks{};
        QueryPerformanceCounter(&ticks);
        return ticks.QuadPart;
    }

    const LONGLONG g_ticksPerSecond = [] {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        return frequency.QuadPart;
    }();

    LONGLONG TicksOf(const double milliseconds) {
        return static_cast<LONGLONG>(milliseconds * static_cast<double>(g_ticksPerSecond) / 1000.0);
    }

    double Milliseconds(const LONGLONG ticks) {
        return static_cast<double>(ticks) * 1000.0 / static_cast<double>(g_ticksPerSecond);
    }

    // A slow frame that ended. The game thread writes one and then raises
    // g_finishedCount; the watcher reads only the newest.
    struct FinishedFrame {
        std::atomic<LONGLONG> start{0};
        std::atomic<LONGLONG> length{0};
        std::atomic<LONGLONG> usual{0};
    };
    std::array<FinishedFrame, 64> g_finished;
    std::atomic<std::uint32_t> g_finishedCount{0};

    std::atomic<bool> g_recording{false};
    // When the game thread's current frame began.
    std::atomic<LONGLONG> g_frameStart{0};
    // The length a frame is slow from; zero until a usual length is known.
    std::atomic<LONGLONG> g_thresholdTicks{0};
    // The function this mod's own work of a frame runs under. Its other code
    // on the game thread stands in for functions of the game.
    std::atomic<DWORD64> g_ownWork{0};

    // Game thread.
    Handle g_gameThread;
    ULONG_PTR g_stackLow = 0;
    ULONG_PTR g_stackHigh = 0;
    bool g_startFailed = false;
    LONGLONG g_lastStart = 0;
    double g_usualTicks = 0.0;
    int g_slowRun = 0;

    struct SiteKey {
        DWORD64 leaf = 0;
        std::array<DWORD64, kCallerLevels> callers{};

        bool operator==(const SiteKey&) const = default;
    };
    struct SiteKeyHash {
        std::size_t operator()(const SiteKey& key) const {
            std::size_t hash = std::hash<DWORD64>{}(key.leaf);
            for (const DWORD64 caller : key.callers)
                hash = hash * 1099511628211ull ^ std::hash<DWORD64>{}(caller);
            return hash;
        }
    };

    struct Results {
        std::mutex mutex;
        std::unordered_map<SiteKey, MatchHistory::SlowSite, SiteKeyHash> sites;
        std::map<std::pair<SlowKind, std::string>, MatchHistory::SlowCause> causes;
        int frames = 0;
        double lostMs = 0.0;
        double usualMs = 0.0;
        MatchHistory::SlowCause worst;
    };
    Results g_results;

    struct Sample {
        int count = 0;
        // Innermost first.
        std::array<DWORD64, kStackFrames> addresses{};
    };

    bool InImage(const DWORD64 address) {
        void* base = nullptr;
        return address >= kLowestCodeAddress && RtlPcToFileHeader(reinterpret_cast<void*>(address), &base);
    }

    bool FollowsCall(const DWORD64 address) {
        std::array<BYTE, 7> bytes{};
        SIZE_T read = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address - bytes.size()), bytes.data(), bytes.size(), &read) || read != bytes.size()) return false;
        if (bytes[2] == 0xE8) return true;
        // An indirect call is FF /2, two to seven bytes long.
        for (const std::size_t at : {5, 4, 3, 1, 0}) {
            if (bytes[at] == 0xFF && ((bytes[at + 1] >> 3) & 7) == 2) return true;
        }
        return false;
    }

    void Rebase(DWORD64& value, const DWORD64 original, const DWORD64 copy, const std::size_t copied) {
        if (value - original < copied) value = copy + (value - original);
    }

    // Walks a stopped thread's stack in the copy made of it: `stack` holds
    // `copied` bytes from the thread's stack pointer up. The thread runs
    // again meanwhile, so its own stack is not read.
    void Walk(CONTEXT context, const BYTE* const stack, const std::size_t copied, Sample& sample) {
        sample.count = 0;
        const DWORD64 original = context.Rsp;
        const DWORD64 copy = reinterpret_cast<DWORD64>(stack);
        DWORD64* const registers[] = {&context.Rsp, &context.Rbp, &context.Rbx, &context.Rsi, &context.Rdi, &context.R12, &context.R13, &context.R14, &context.R15};
        __try {
            while (sample.count < kStackFrames) {
                sample.addresses[sample.count++] = context.Rip;
                // What an unwind step restores still points into the
                // thread's own stack.
                for (DWORD64* const value : registers)
                    Rebase(*value, original, copy, copied);
                if (context.Rsp - copy >= copied) return;
                DWORD64 base = 0;
                if (const PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(context.Rip, &base, nullptr)) {
                    void* handlerData = nullptr;
                    DWORD64 establisher = 0;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, function, &context, &handlerData, &establisher, nullptr);
                } else {
                    context.Rip = *reinterpret_cast<const DWORD64*>(context.Rsp);
                    context.Rsp += sizeof(DWORD64);
                }
                if (!InImage(context.Rip)) break;
            }
            // Generated code has no unwind data, so past it the return
            // addresses are picked out of the stack.
            DWORD64 at = (context.Rsp + 7) & ~7ull;
            if (at - copy >= copied) return;
            const DWORD64 end = copy + (std::min)(copied, static_cast<std::size_t>(at - copy) + kScanBytes);
            for (; at + sizeof(DWORD64) <= end && sample.count < kStackFrames; at += sizeof(DWORD64)) {
                const DWORD64 value = *reinterpret_cast<const DWORD64*>(at);
                if (InImage(value) && FollowsCall(value)) sample.addresses[sample.count++] = value;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    // The start of the function `address` is in, or `address` where the
    // code has no unwind data, as a system call stub has none.
    DWORD64 FunctionStart(const DWORD64 address, bool* const known) {
        *known = false;
        __try {
            DWORD64 base = 0;
            const RUNTIME_FUNCTION* function = RtlLookupFunctionEntry(address, &base, nullptr);
            if (!function) return address;
            // A function in several pieces chains them to its first.
            for (int piece = 0; piece < 8; ++piece) {
                if (function->UnwindData & 1) {
                    function = reinterpret_cast<const RUNTIME_FUNCTION*>(base + (function->UnwindData & ~1u));
                    continue;
                }
                const BYTE* const info = reinterpret_cast<const BYTE*>(base + function->UnwindData);
                if (!((info[0] >> 3) & UNW_FLAG_CHAININFO)) break;
                function = reinterpret_cast<const RUNTIME_FUNCTION*>(info + 4 + ((info[2] + 1) & ~1) * 2);
            }
            *known = true;
            return base + function->BeginAddress;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return address;
        }
    }

    // The export at `address`, or the one `address` lies up to `reach`
    // bytes into.
    bool ExportName(const DWORD64 base, const DWORD64 address, const DWORD reach, char* const name, const std::size_t size) {
        __try {
            const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
            const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
            const IMAGE_DATA_DIRECTORY& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
            if (!directory.VirtualAddress) return false;
            const auto* const exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + directory.VirtualAddress);
            const auto* const names = reinterpret_cast<const DWORD*>(base + exports->AddressOfNames);
            const auto* const ordinals = reinterpret_cast<const WORD*>(base + exports->AddressOfNameOrdinals);
            const auto* const functions = reinterpret_cast<const DWORD*>(base + exports->AddressOfFunctions);
            const DWORD rva = static_cast<DWORD>(address - base);
            const char* best = nullptr;
            DWORD bestRva = 0;
            for (DWORD i = 0; i < exports->NumberOfNames; ++i) {
                const DWORD function = functions[ordinals[i]];
                if (function > rva || rva - function > reach || (best && function <= bestRva)) continue;
                best = reinterpret_cast<const char*>(base + names[i]);
                bestRva = function;
            }
            if (!best) return false;
            strncpy_s(name, size, best, _TRUNCATE);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool StartsWith(const char* const text, const char* const prefix) {
        return std::strncmp(text, prefix, std::strlen(prefix)) == 0;
    }

    SlowKind KindOfSystemCall(const char* const name) {
        for (const char* const prefix : {"NtWait", "NtDelayExecution", "NtSignalAndWait", "NtRemoveIoCompletion", "NtYieldExecution"}) {
            if (StartsWith(name, prefix)) return SlowKind::Waiting;
        }
        for (const char* const prefix : {"NtCreateFile", "NtOpenFile", "NtReadFile", "NtWriteFile", "NtQueryAttributesFile", "NtQueryFullAttributesFile", "NtQueryDirectoryFile", "NtQueryInformationFile", "NtSetInformationFile", "NtFlushBuffersFile", "NtClose"}) {
            if (StartsWith(name, prefix)) return SlowKind::Files;
        }
        for (const char* const prefix : {"NtAllocateVirtualMemory", "NtFreeVirtualMemory", "NtProtectVirtualMemory", "NtQueryVirtualMemory"}) {
            if (StartsWith(name, prefix)) return SlowKind::WindowsMemory;
        }
        return SlowKind::Working;
    }

    struct Module {
        DWORD64 base = 0;
        DWORD64 end = 0;
        std::string name;
        // Part of Windows, so the time belongs to whoever called it.
        bool windows = false;
        bool game = false;
        // Every call into it is a window or input call.
        bool input = false;
    };

    // Watcher thread.
    class Modules {
    public:
        Modules() {
            m_windowsLength = GetSystemWindowsDirectoryW(m_windows.data(), static_cast<UINT>(m_windows.size()));
            if (m_windowsLength >= m_windows.size()) m_windowsLength = 0;
        }

        const Module* Find(const DWORD64 address) {
            for (const Module& module : m_modules) {
                if (address >= module.base && address < module.end) return &module;
            }
            void* base = nullptr;
            if (address < kLowestCodeAddress || !RtlPcToFileHeader(reinterpret_cast<void*>(address), &base)) return nullptr;
            const HMODULE handle = static_cast<HMODULE>(base);
            MODULEINFO info{};
            std::array<wchar_t, MAX_PATH> path{};
            const DWORD length = GetModuleFileNameW(handle, path.data(), static_cast<DWORD>(path.size()));
            if (!GetModuleInformation(GetCurrentProcess(), handle, &info, sizeof(info)) || length == 0 || length >= path.size()) return nullptr;

            Module module;
            module.base = reinterpret_cast<DWORD64>(base);
            module.end = module.base + info.SizeOfImage;
            const wchar_t* const file = FileName(path.data());
            module.name = Utf8(file);
            module.windows = m_windowsLength > 0 && _wcsnicmp(path.data(), m_windows.data(), m_windowsLength) == 0;
            module.game = handle == GetModuleHandleW(nullptr);
            module.input = _wcsicmp(file, L"win32u.dll") == 0 || _wcsicmp(file, L"user32.dll") == 0;
            return &m_modules.emplace_back(std::move(module));
        }

    private:
        static const wchar_t* FileName(const wchar_t* const path) {
            const wchar_t* const slash = std::wcsrchr(path, L'\\');
            return slash ? slash + 1 : path;
        }
        static std::string Utf8(const wchar_t* const text) {
            const int size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
            if (size <= 1) return {};
            std::string result(static_cast<std::size_t>(size - 1), '\0');
            WideCharToMultiByte(CP_UTF8, 0, text, -1, result.data(), size, nullptr, nullptr);
            return result;
        }

        // A deque keeps the modules handed out where they are.
        std::deque<Module> m_modules;
        std::array<wchar_t, MAX_PATH> m_windows{};
        UINT m_windowsLength = 0;
    };

    // Watcher thread. Turns the samples of a slow frame into the match's
    // sites and causes.
    class Notes {
    public:
        Notes() {
            m_cleanUp = reinterpret_cast<DWORD64>(ModuleScanner::FindPattern(kCleanUpPattern, L"Paladins.exe"));
            bool known = false;
            m_eventWait = FunctionStart(reinterpret_cast<DWORD64>(EngineOptions::EventWaitFunction()), &known);
            m_self = m_modules.Find(m_eventWait);
        }

        void Commit(const LONGLONG frameStart, const Sample* const samples, const int count) {
            LONGLONG length = 0;
            LONGLONG usual = 0;
            if (count == 0 || !FindFinished(frameStart, &length, &usual) || length <= usual) return;
            const double lost = Milliseconds(length - usual);
            const double share = lost / count;

            std::array<Placed, kSamplesPerFrame> placed;
            for (int i = 0; i < count; ++i)
                placed[i] = Place(samples[i]);
            int most = 0;
            int mostCount = 0;
            for (int i = 0; i < count; ++i) {
                int same = 0;
                for (int j = 0; j < count; ++j)
                    same += placed[j].kind == placed[i].kind && placed[j].owner == placed[i].owner;
                if (same > mostCount) {
                    most = i;
                    mostCount = same;
                }
            }

            const std::scoped_lock lock(g_results.mutex);
            ++g_results.frames;
            g_results.lostMs += lost;
            g_results.usualMs = Milliseconds(usual);
            if (const double whole = Milliseconds(length); whole > g_results.worst.ms) {
                const MatchHistory::SlowCause& cause = CauseOf(placed[most]);
                g_results.worst = {cause.kind, cause.module, 1, whole};
            }
            for (int i = 0; i < count; ++i) {
                MatchHistory::SlowCause& cause = CauseOf(placed[i]);
                cause.ms += share;
                if (i == most) ++cause.frames;
                if (MatchHistory::SlowSite* const site = SiteOf(placed[i])) {
                    ++site->samples;
                    site->ms += share;
                }
            }
        }

    private:
        struct Leaf {
            std::string name;
            SlowKind kind = SlowKind::Working;
        };
        struct Placed {
            SiteKey key;
            SlowKind kind = SlowKind::Working;
            // Null when no module outside Windows is on the stack.
            const Module* owner = nullptr;
            const Module* leafModule = nullptr;
        };

        static bool FindFinished(const LONGLONG frameStart, LONGLONG* const length, LONGLONG* const usual) {
            const std::uint32_t count = g_finishedCount.load(std::memory_order_acquire);
            for (std::uint32_t back = 1; back <= (std::min)(count, 8u); ++back) {
                const FinishedFrame& frame = g_finished[(count - back) % g_finished.size()];
                if (frame.start.load(std::memory_order_relaxed) != frameStart) continue;
                *length = frame.length.load(std::memory_order_relaxed);
                *usual = frame.usual.load(std::memory_order_relaxed);
                return true;
            }
            return false;
        }

        Placed Place(const Sample& sample) {
            Placed placed;
            const DWORD64 ownWork = g_ownWork.load(std::memory_order_relaxed);
            bool cleanUp = false;
            bool eventWait = false;
            bool underOwnWork = false;
            // The innermost module outside Windows, and outside this mod.
            const Module* innermost = nullptr;
            const Module* other = nullptr;
            std::size_t callers = 0;
            DWORD64 last = 0;
            for (int i = 0; i < sample.count; ++i) {
                const Module* const module = m_modules.Find(sample.addresses[i]);
                bool known = false;
                const DWORD64 start = module ? FunctionStart(sample.addresses[i], &known) : kGeneratedCode;
                if (m_cleanUp && start == m_cleanUp) cleanUp = true;
                if (start == ownWork) underOwnWork = true;
                if (i == 0) {
                    placed.key.leaf = start;
                    placed.leafModule = module;
                    placed.kind = LeafOf(start, module, known).kind;
                    last = start;
                }
                if (!module || module->windows) continue;
                // The wait counts while nothing but Windows runs inside it.
                if (!innermost && start == m_eventWait) eventWait = true;
                if (!innermost) innermost = module;
                if (!other && module != m_self) other = module;
                if (i == 0 || start == last || callers == kCallerLevels) continue;
                placed.key.callers[callers++] = start;
                last = start;
            }
            placed.owner = innermost == m_self && other && !underOwnWork ? other : innermost;
            if (eventWait) placed.kind = SlowKind::Waiting;
            if (cleanUp) placed.kind = SlowKind::CleanUp;
            return placed;
        }

        const Leaf& LeafOf(const DWORD64 start, const Module* const module, const bool known) {
            const auto found = m_leaves.find(start);
            if (found != m_leaves.end()) return found->second;
            Leaf leaf;
            leaf.name = Label(start, module);
            if (module && module->windows) {
                std::array<char, 96> name{};
                // A system call stub has no unwind data and returns a few
                // bytes into itself.
                constexpr DWORD kStubBytes = 0x20;
                if (ExportName(module->base, start, known ? 0 : kStubBytes, name.data(), name.size())) {
                    leaf.name = module->name + "!" + name.data();
                    leaf.kind = KindOfSystemCall(name.data());
                }
                if (module->input) leaf.kind = SlowKind::WindowsInput;
            }
            return m_leaves.emplace(start, std::move(leaf)).first->second;
        }

        static std::string Label(const DWORD64 start, const Module* const module) {
            if (!module) return "generated code";
            std::array<char, 24> offset{};
            std::snprintf(offset.data(), offset.size(), "+%llX", start - module->base);
            return module->name + offset.data();
        }

        MatchHistory::SlowCause& CauseOf(const Placed& placed) {
            std::string module;
            if (placed.kind != SlowKind::CleanUp) {
                if (placed.owner) {
                    if (!placed.owner->game) module = placed.owner->name;
                } else {
                    module = placed.leafModule ? placed.leafModule->name : "Unknown code";
                }
            }
            MatchHistory::SlowCause& cause = g_results.causes[{placed.kind, module}];
            cause.kind = placed.kind;
            cause.module = std::move(module);
            return cause;
        }

        MatchHistory::SlowSite* SiteOf(const Placed& placed) {
            const auto found = g_results.sites.find(placed.key);
            if (found != g_results.sites.end()) return &found->second;
            if (g_results.sites.size() >= kSiteLimit) return nullptr;
            MatchHistory::SlowSite site;
            site.leaf = LeafOf(placed.key.leaf, placed.leafModule, false).name;
            for (const DWORD64 caller : placed.key.callers) {
                if (caller) site.callers.push_back(Label(caller, m_modules.Find(caller)));
            }
            return &g_results.sites.emplace(placed.key, std::move(site)).first->second;
        }

        Modules m_modules;
        std::unordered_map<DWORD64, Leaf> m_leaves;
        DWORD64 m_cleanUp = 0;
        // The mod's stand-in for the game's wait on its other threads.
        DWORD64 m_eventWait = 0;
        const Module* m_self = nullptr;
    };

    // Watcher thread.
    class Sampler {
    public:
        bool Take(Sample& sample) {
            const HANDLE thread = g_gameThread.get();
            // The game thread may hold any lock while it is stopped, the
            // heap's included, so nothing up to ResumeThread may allocate or
            // lock.
            if (SuspendThread(thread) == static_cast<DWORD>(-1)) return false;
            m_context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            const bool read = GetThreadContext(thread, &m_context);
            std::size_t copied = 0;
            if (read && m_context.Rsp >= g_stackLow && m_context.Rsp < g_stackHigh) {
                copied = (std::min)(static_cast<std::size_t>(g_stackHigh - m_context.Rsp), kStackBytes) & ~std::size_t{7};
                std::memcpy(m_stack.data(), reinterpret_cast<const void*>(m_context.Rsp), copied);
            }
            ResumeThread(thread);
            if (!read) return false;
            Walk(m_context, m_stack.data(), copied, sample);
            return sample.count > 0;
        }

    private:
        CONTEXT m_context{};
        std::vector<BYTE> m_stack = std::vector<BYTE>(kStackBytes + kStackSlackBytes);
    };

    void Wait(const HANDLE timer, const LONGLONG ticks) {
        constexpr LONGLONG kShortestWait = 1000; // 0.1 ms in 100 ns units.
        LARGE_INTEGER due{};
        due.QuadPart = -(std::max)(ticks * 10'000'000 / g_ticksPerSecond, kShortestWait);
        if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
            WaitForSingleObject(timer, INFINITE);
        } else {
            Sleep(1);
        }
    }

    struct Watcher {
        ~Watcher() {
            thread.request_stop();
            if (wake) SetEvent(wake.get());
        }

        // Game thread.
        bool Start() {
            if (thread.joinable()) return true;
            wake.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
            if (!wake) return false;
            thread = std::jthread([this](const std::stop_token stop) { Run(stop); });
            return true;
        }

        void Run(const std::stop_token stop) const {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
            const Handle timer(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS));
            const LONGLONG spacing = TicksOf(kSampleSpacingMilliseconds);
            const auto notes = std::make_unique<Notes>();
            const auto sampler = std::make_unique<Sampler>();
            const auto samples = std::make_unique<std::array<Sample, kSamplesPerFrame>>();
            // The slow frame being sampled and its samples so far.
            LONGLONG frame = 0;
            int count = 0;
            while (!stop.stop_requested()) {
                if (!g_recording.load(std::memory_order_acquire)) {
                    frame = 0;
                    count = 0;
                    WaitForSingleObject(wake.get(), INFINITE);
                    continue;
                }
                const LONGLONG start = g_frameStart.load(std::memory_order_acquire);
                if (frame && start != frame) {
                    notes->Commit(frame, samples->data(), count);
                    frame = 0;
                    count = 0;
                }
                const LONGLONG threshold = g_thresholdTicks.load(std::memory_order_relaxed);
                LONGLONG wait = spacing;
                if (threshold > 0) {
                    const LONGLONG overdue = Ticks() - start - threshold;
                    if (overdue < 0) {
                        wait = -overdue;
                    } else if (count < kSamplesPerFrame && sampler->Take((*samples)[count]) && g_frameStart.load(std::memory_order_acquire) == start) {
                        // A frame that ended before the thread stopped is
                        // left out by the check above.
                        frame = start;
                        ++count;
                    }
                }
                Wait(timer.get(), wait);
            }
        }

        Handle wake;
        std::jthread thread; // Last: joins before the event is closed.
    };
    Watcher g_watcher;

    // Game thread.
    bool StartWatching() {
        if (!g_gameThread) {
            HANDLE thread = nullptr;
            if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &thread, THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, 0)) return false;
            g_gameThread.reset(thread);
            GetCurrentThreadStackLimits(&g_stackLow, &g_stackHigh);
        }
        return g_watcher.Start();
    }

    // Game thread. Follows the usual frame length and hands a slow frame to
    // the watcher.
    void NoteFrame(const LONGLONG start, const LONGLONG length) {
        const LONGLONG threshold = g_thresholdTicks.load(std::memory_order_relaxed);
        const bool slow = g_usualTicks > 0.0 && length > threshold;
        g_slowRun = slow ? g_slowRun + 1 : 0;
        if (g_usualTicks <= 0.0 || g_slowRun >= kNewUsualFrames) {
            g_usualTicks = static_cast<double>(length);
            g_slowRun = 0;
        } else {
            if (slow) {
                const std::uint32_t count = g_finishedCount.load(std::memory_order_relaxed);
                FinishedFrame& frame = g_finished[count % g_finished.size()];
                frame.start.store(start, std::memory_order_relaxed);
                frame.length.store(length, std::memory_order_relaxed);
                frame.usual.store(static_cast<LONGLONG>(g_usualTicks), std::memory_order_relaxed);
                g_finishedCount.store(count + 1, std::memory_order_release);
            }
            // A slow frame counts as one at the threshold, so it barely
            // moves the usual length.
            g_usualTicks += (static_cast<double>((std::min)(length, threshold)) - g_usualTicks) / kUsualFrames;
        }
        const double margin = (std::max)(static_cast<double>(TicksOf(kMarginMilliseconds)), g_usualTicks * kMarginShare);
        g_thresholdTicks.store(static_cast<LONGLONG>(g_usualTicks + margin), std::memory_order_relaxed);
    }
} // namespace

namespace SlowFrameWatch {
    // Not inlined, so its return address lies in the caller.
    __declspec(noinline) void Update(const bool record) {
        if (!record) {
            if (g_recording.load(std::memory_order_relaxed)) g_recording.store(false, std::memory_order_release);
            return;
        }
        const LONGLONG now = Ticks();
        if (!g_recording.load(std::memory_order_relaxed)) {
            if (g_startFailed) return;
            if (!StartWatching()) {
                g_startFailed = true;
                return;
            }
            bool known = false;
            g_ownWork.store(FunctionStart(reinterpret_cast<DWORD64>(_ReturnAddress()), &known), std::memory_order_relaxed);
            g_usualTicks = 0.0;
            g_slowRun = 0;
            g_thresholdTicks.store(0, std::memory_order_relaxed);
            g_lastStart = now;
            g_frameStart.store(now, std::memory_order_release);
            g_recording.store(true, std::memory_order_release);
            SetEvent(g_watcher.wake.get());
            return;
        }
        NoteFrame(g_lastStart, now - g_lastStart);
        g_lastStart = now;
        g_frameStart.store(now, std::memory_order_release);
    }

    void Restart() {
        const std::scoped_lock lock(g_results.mutex);
        g_results.sites.clear();
        g_results.causes.clear();
        g_results.frames = 0;
        g_results.lostMs = 0.0;
        g_results.usualMs = 0.0;
        g_results.worst = {};
    }

    MatchHistory::SlowFrames Collect() {
        MatchHistory::SlowFrames result;
        {
            const std::scoped_lock lock(g_results.mutex);
            result.count = g_results.frames;
            result.lostMs = g_results.lostMs;
            result.usualMs = g_results.usualMs;
            result.worst = g_results.worst;
            for (const auto& [key, cause] : g_results.causes)
                result.causes.push_back(cause);
            for (const auto& [key, site] : g_results.sites)
                result.sites.push_back(site);
        }
        std::ranges::sort(result.causes, [](const MatchHistory::SlowCause& a, const MatchHistory::SlowCause& b) { return a.ms > b.ms; });
        std::ranges::sort(result.sites, [](const MatchHistory::SlowSite& a, const MatchHistory::SlowSite& b) { return a.ms > b.ms; });
        if (result.causes.size() > kSavedCauses) result.causes.resize(kSavedCauses);
        if (result.sites.size() > kSavedSites) result.sites.resize(kSavedSites);
        return result;
    }
} // namespace SlowFrameWatch
