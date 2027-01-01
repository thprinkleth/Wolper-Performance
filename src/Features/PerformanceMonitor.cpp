#include "PerformanceMonitor.h"

#include <d3d9.h>
#include <dxgi1_4.h>
#include <psapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include "DisplayRate.h"
#include "FrameLimiter.h"
#include "GpuTimer.h"
#include "MatchHistory.h"
#include "Proton.h"
#include "ProtonAffinity.h"
#include "SlowFrameWatch.h"
#include "src/State/OverlayState.h"
#include "src/PerformanceState.h"
#include "src/Hooks/HookRuntime.h"
#include "src/Game/ChampionNames.h"
#include "src/Game/GameContext.h"
#include "FastClock.h"
#include "src/Platform/ReadableMemory.h"

namespace PerformanceMonitor {
    namespace {
        using Clock = std::chrono::steady_clock;
        using Tick = std::int64_t;

        inline Tick TicksForMilliseconds(const std::int64_t milliseconds) {
            return FastClock::Frequency() * milliseconds / 1000;
        }

        inline double TicksToSeconds(const Tick delta) {
            return static_cast<double>(delta) * FastClock::InverseFrequency();
        }

        constexpr double kMinimumFrameSeconds = 0.0001;
        constexpr double kMaximumFrameSeconds = 1.0;
        constexpr double kCurrentFpsWindowSeconds = 0.5;
        constexpr double kRollingAverageWindowSeconds = 10.0;
        constexpr std::size_t kRecentCapacity = 131072;
        constexpr std::size_t kRecentMask = kRecentCapacity - 1;
        constexpr double kGraphBucketSeconds = 0.05;
        constexpr double kFrameBinWidthMs = 0.25;
        constexpr std::size_t kFrameBinCount = 2001;
        constexpr std::size_t kPingBinCount = 1001;
        constexpr auto kSystemRefresh = std::chrono::seconds(1);
        constexpr std::int64_t kSystemRefreshMs = 1000;
        constexpr std::int64_t kPingRefreshMs = 250;
        constexpr std::int64_t kForegroundCheckMs = 50;
        // Four hours of timeline stretches.
        constexpr std::size_t kTimelineCapacity = static_cast<std::size_t>(4.0 * 3600.0 / MatchHistory::TimelineBucketSeconds);
        constexpr std::size_t kHitchEventLimit = 2000;
        constexpr std::size_t kEventLimit = 4000;
        constexpr std::size_t kMaximumRosterSize = 64;
        constexpr std::size_t kMaximumPlayerNameLength = 32;
        // Shorter matches say nothing about performance and are not saved.
        constexpr std::uint64_t kMinimumRecordFrames = 1000;
        constexpr double kMinimumRecordSeconds = 30.0;
        // Match statistics cover play only. Frames are held this long before
        // they count, so the ones just before the game loses focus or a round
        // ends, which carry those stalls, can still be left out.
        constexpr std::int64_t kHoldBeforeCountingMs = 2000;
        // Counting starts this long after the match HUD comes up, which stalls
        // while it loads, and resumes this long after the game regains focus
        // or the next round starts.
        constexpr std::int64_t kLoadInSettleMs = 5000;
        constexpr std::int64_t kResumeSettleMs = 2000;
        static_assert(offsetof(ATgRepInfo_Game, r_eGameTimerState) == 0x30C);

        static_assert((kRecentCapacity & kRecentMask) == 0, "The recent-frame ring capacity must remain a power of two");
        static_assert(kRecentCapacity * kMinimumFrameSeconds > kRollingAverageWindowSeconds, "The recent-frame ring must hold a full rolling window at the fastest accepted frame rate");

        struct GameTelemetry {
            bool matchActive = false;
            // The game ended the match, as opposed to the player leaving it.
            bool matchOver = false;
            // A round or the match is decided, and the scenes after it play.
            bool roundOver = false;
            bool shootingRange = false;
            std::uintptr_t matchIdentity = 0;
            int matchSeconds = 0;
            int pingMs = 0;
            // Pawns the player has had this match, after the first.
            std::uint32_t respawns = 0;
            std::string map;
            std::string champion;
        };

        // A kill or death seen on the scoreboard, waiting for the frame that
        // records it.
        struct GameEvent {
            MatchHistory::EventKind kind = MatchHistory::EventKind::Kill;
            float value = 0.0f;
            std::string detail;
            std::string champion;
        };

        // Game thread. The scoreboard counts last seen for each player, and
        // the champion, whose pawn may be gone by the time a death counts.
        struct PlayerTally {
            int id = 0;
            int kills = 0;
            int deaths = 0;
            const UClass* pawnClass = nullptr;
            std::string champion;
        };

        struct FrameStatistics {
            std::uint64_t frameCount = 0;
            double totalSeconds = 0.0;
            double worstFrameMs = 0.0;
            int hitch33Count = 0;
            int hitch50Count = 0;
            int hitch100Count = 0;
            std::size_t highestOccupiedBin = 0;
            std::array<std::uint64_t, kFrameBinCount> histogram{};
            std::array<double, kFrameBinCount> histogramSums{};

            void Reset() {
                frameCount = 0;
                totalSeconds = 0.0;
                worstFrameMs = 0.0;
                hitch33Count = 0;
                hitch50Count = 0;
                hitch100Count = 0;
                highestOccupiedBin = 0;
                histogram.fill(0);
                histogramSums.fill(0.0);
            }

            void Add(double seconds) {
                const double milliseconds = seconds * 1000.0;
                ++frameCount;
                totalSeconds += seconds;
                worstFrameMs = std::max(worstFrameMs, milliseconds);
                if (milliseconds > 33.333) ++hitch33Count;
                if (milliseconds > 50.0) ++hitch50Count;
                if (milliseconds > 100.0) ++hitch100Count;

                const std::size_t bin = std::min(static_cast<std::size_t>(milliseconds / kFrameBinWidthMs), kFrameBinCount - 1);
                highestOccupiedBin = std::max(highestOccupiedBin, bin);
                ++histogram[bin];
                histogramSums[bin] += milliseconds;
            }

            double LowFps(double slowFraction) const {
                if (frameCount == 0 || slowFraction <= 0.0) return 0.0;
                const std::uint64_t wanted = std::max<std::uint64_t>(1, static_cast<std::uint64_t>(std::ceil(frameCount * slowFraction)));
                std::uint64_t collected = 0;
                double totalMilliseconds = 0.0;
                for (std::size_t i = highestOccupiedBin + 1; i-- > 0;) {
                    const std::uint64_t available = histogram[i];
                    if (available == 0) continue;
                    const std::uint64_t take = std::min(available, wanted - collected);
                    const double binAverage = histogramSums[i] / available;
                    totalMilliseconds += binAverage * take;
                    collected += take;
                    if (collected >= wanted) break;
                }
                if (collected == 0 || totalMilliseconds <= 0.0) return 0.0;
                return 1000.0 / (totalMilliseconds / collected);
            }

            double StabilityPercent(int targetFps) const {
                if (frameCount == 0 || targetFps <= 0) return 0.0;
                const double targetMs = 1000.0 / targetFps;
                // Only the bin containing the target can straddle it. Preserve
                // the existing mean-based decision there, including the overflow bin.
                const auto edge = std::min(static_cast<std::size_t>(targetMs / kFrameBinWidthMs), kFrameBinCount - 1);
                const auto end = std::min(highestOccupiedBin + 1, edge);
                std::uint64_t stable = 0;
                for (std::size_t i = 0; i < end; ++i)
                    stable += histogram[i];
                if (edge <= highestOccupiedBin && histogram[edge] && histogramSums[edge] / histogram[edge] <= targetMs) stable += histogram[edge];
                return static_cast<double>(stable) * 100.0 / frameCount;
            }
        };

        struct PingStatistics {
            std::uint64_t count = 0;
            std::uint64_t total = 0;
            std::uint64_t deltaCount = 0;
            double totalAbsoluteDelta = 0.0;
            int previous = 0;
            int maximum = 0;
            std::array<std::uint64_t, kPingBinCount> histogram{};

            void Reset() {
                count = 0;
                total = 0;
                deltaCount = 0;
                totalAbsoluteDelta = 0.0;
                previous = 0;
                maximum = 0;
                histogram.fill(0);
            }

            void Add(int ping) {
                if (ping <= 0) return;
                ++count;
                total += static_cast<std::uint64_t>(ping);
                maximum = std::max(maximum, ping);
                if (previous > 0) {
                    totalAbsoluteDelta += std::abs(ping - previous);
                    ++deltaCount;
                }
                previous = ping;
                ++histogram[std::min<std::size_t>(ping, kPingBinCount - 1)];
            }

            int Percentile(double percentile) const {
                if (count == 0) return 0;
                const std::uint64_t wanted = std::max<std::uint64_t>(1, static_cast<std::uint64_t>(std::ceil(count * percentile)));
                std::uint64_t seen = 0;
                for (std::size_t i = 0; i < kPingBinCount; ++i) {
                    seen += histogram[i];
                    if (seen >= wanted) return static_cast<int>(i);
                }
                return static_cast<int>(kPingBinCount - 1);
            }
        };

        std::mutex g_gameTelemetryMutex;
        GameTelemetry g_gameTelemetry;
        // Guarded by g_gameTelemetryMutex until the Present thread takes them.
        std::vector<GameEvent> g_pendingGameEvents;
        std::vector<PlayerTally> g_tallies;
        std::uintptr_t g_talliedMatch = 0;
        std::atomic<std::uint64_t> g_gameTelemetryGeneration{0};
        std::uint64_t g_appliedGameTelemetryGeneration = 0;
        std::atomic<bool> g_restartRequested{false};

        Snapshot g_snapshot;
        GameTelemetry g_displayGame;
        FrameStatistics g_matchFrames;
        std::uint64_t g_pinnedSamples = 0;
        std::uint64_t g_foregroundSamples = 0;
        PingStatistics g_matchPing;

        Tick g_lastPresent = 0;
        Tick g_lastDerivedRefresh = 0;
        Tick g_lastSystemRefresh = 0;
        Tick g_lastPingRefresh = 0;
        bool g_hasPresentTimestamp = false;
        bool g_matchActive = false;
        std::uintptr_t g_matchIdentity = 0;
        int g_lastMatchSeconds = 0;
        // Carried into the match's history record.
        std::string g_matchMap;
        std::string g_matchChampion;
        // Shooting Range sessions are not saved.
        bool g_matchShootingRange = false;
        PerformanceProduct::BoostProfile g_matchBoostProfile = PerformanceProduct::BoostProfile::Off;
        PerformanceProduct::BoostSettings g_matchBoost;
        bool g_matchBoostChanged = false;
        // The options at the last check, so each change is one event.
        PerformanceProduct::BoostProfile g_lastSeenBoostProfile = PerformanceProduct::BoostProfile::Off;
        PerformanceProduct::BoostSettings g_lastSeenBoost;
        std::vector<MatchHistory::Event> g_events;
        std::size_t g_hitchEvents = 0;
        // When the game left the foreground during the match.
        Tick g_backgroundSince = 0;
        std::uint32_t g_appliedRespawns = 0;

        // One stretch of the match's timeline, averaged once it is full.
        struct TimelineBucket {
            double seconds = 0.0;
            std::uint64_t frames = 0;
            float worstMs = 0.0f;
        };
        TimelineBucket g_timelineBucket;
        std::vector<float> g_timelineFps;
        std::vector<float> g_timelineWorstMs;

        struct HeldFrame {
            Tick presentedAt = 0;
            double seconds = 0.0;
        };

        // Contiguous circular queue: MSVC's std::deque allocates one heap
        // block per 16-byte element, causing thousands of allocs/sec at high FPS.
        class HeldFrameRing {
        public:
            bool empty() const {
                return count_ == 0;
            }
            const HeldFrame& front() const {
                return data_[head_];
            }
            void push_back(const HeldFrame& frame) {
                if (count_ == data_.size()) Grow();
                data_[(head_ + count_) & (data_.size() - 1)] = frame;
                ++count_;
            }
            void pop_front() {
                head_ = (head_ + 1) & (data_.size() - 1);
                --count_;
            }
            void clear() {
                head_ = 0;
                count_ = 0;
            }

        private:
            void Grow() {
                const std::size_t nextCapacity = data_.empty() ? 512 : data_.size() * 2;
                std::vector<HeldFrame> next(nextCapacity);
                const std::size_t mask = data_.size() - 1;
                for (std::size_t i = 0; i < count_; ++i)
                    next[i] = data_[(head_ + i) & mask];
                data_.swap(next);
                head_ = 0;
            }

            std::vector<HeldFrame> data_;
            std::size_t head_ = 0;
            std::size_t count_ = 0;
        };

        HeldFrameRing g_heldFrames;
        double g_heldSeconds = 0.0;
        // Frames presented earlier do not count.
        Tick g_countFrom = 0;
        // For other threads.
        std::atomic<bool> g_countsMatchFrames{false};
        std::atomic<bool> g_hostForeground{false};
        bool g_roundOver = false;
        Tick g_nextForegroundCheck = 0;
        bool g_cachedForeground = false;

        std::array<double, kRecentCapacity> g_recentFrames{};
        std::size_t g_recentStart = 0;
        std::size_t g_recentCount = 0;
        double g_recentTotalSeconds = 0.0;
        // The highest FPS reading the overlay has shown this match.
        double g_highestShownFps = 0.0;

        std::array<float, GraphSampleCapacity> g_graph{};
        std::size_t g_graphCount = 0;
        std::size_t g_graphHead = 0;
        std::uint64_t g_graphRevision = 0;
        std::uint64_t g_snapshotGraphRevision = 0;
        double g_graphBucketSeconds = 0.0;
        float g_graphBucketMaximumMs = 0.0f;

        bool g_wasForeground = false;

        double g_processCpuPercent = 0.0;
        double g_workingSetMb = 0.0;
        double g_committedMemoryMb = 0.0;
        double g_peakWorkingSetMb = 0.0;
        double g_vramUsageMb = 0.0;
        double g_vramBudgetMb = 0.0;
        double g_peakVramUsageMb = 0.0;
        std::string g_gpuName;
        unsigned g_displayWidth = 0;
        unsigned g_displayHeight = 0;
        unsigned g_presentSyncInterval = 0;
        bool g_exclusiveFullscreen = false;
        IUnknown* g_metadataDevice = nullptr;
        bool g_displayMetadataDirty = true;
        // The adapter of the game's device, for its name and memory use.
        Microsoft::WRL::ComPtr<IDXGIAdapter3> g_adapter;
        IUnknown* g_adapterDevice = nullptr;

        struct SystemSample {
            double processCpuPercent = 0.0;
            double workingSetMb = 0.0;
            double committedMemoryMb = 0.0;
            double vramUsageMb = 0.0;
            double vramBudgetMb = 0.0;
            std::uint64_t generation = 0;
        };

        std::uint64_t FileTimeValue(const FILETIME& value) {
            ULARGE_INTEGER result{};
            result.LowPart = value.dwLowDateTime;
            result.HighPart = value.dwHighDateTime;
            return result.QuadPart;
        }

        // Samples CPU, working set, and VRAM on a low-priority background
        // thread once per second during matches so the presentation thread
        // never blocks on kernel working-set locks or D3DKMT queries.
        class SystemSampler {
        public:
            void SetActive(const bool active, const bool resetCpu) {
                {
                    std::lock_guard lock(mutex_);
                    active_ = active;
                    if (resetCpu) resetCpu_ = true;
                }
                if (active && !thread_.joinable()) {
                    thread_ = std::jthread([this](const std::stop_token stop) { Run(stop); });
                }
                wake_.notify_one();
            }

            void SetAdapter(Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter) {
                std::lock_guard lock(mutex_);
                adapter_ = std::move(adapter);
            }

            bool Take(SystemSample& out, std::uint64_t& lastGeneration) {
                // A new sample arrives once a second. Avoid a mutex operation
                // on every other Present, including when the worker is asleep.
                if (published_.load(std::memory_order_acquire) == lastGeneration) return false;
                std::unique_lock lock(mutex_, std::try_to_lock);
                if (!lock.owns_lock() || sample_.generation == lastGeneration) return false;
                out = sample_;
                lastGeneration = sample_.generation;
                return true;
            }

        private:
            void Run(const std::stop_token stop) {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                SYSTEM_INFO systemInfo{};
                GetSystemInfo(&systemInfo);
                const unsigned processorCount = std::max(1u, static_cast<unsigned>(systemInfo.dwNumberOfProcessors));

                std::uint64_t lastProcessTime = 0;
                Clock::time_point lastCpuWall{};
                bool hasCpuSample = false;

                std::unique_lock lock(mutex_);
                while (!stop.stop_requested()) {
                    wake_.wait(lock, stop, [this] { return active_; });
                    if (stop.stop_requested()) return;
                    if (resetCpu_) {
                        hasCpuSample = false;
                        resetCpu_ = false;
                    }
                    Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter = adapter_;
                    lock.unlock();

                    const Clock::time_point now = Clock::now();
                    double cpuPercent = 0.0;
                    FILETIME creation{};
                    FILETIME exit{};
                    FILETIME kernel{};
                    FILETIME user{};
                    if (GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user)) {
                        const std::uint64_t processTime = FileTimeValue(kernel) + FileTimeValue(user);
                        if (hasCpuSample && processTime >= lastProcessTime) {
                            const double wall100ns = std::chrono::duration<double>(now - lastCpuWall).count() * 10000000.0;
                            if (wall100ns > 0.0) {
                                const double raw = static_cast<double>(processTime - lastProcessTime) / wall100ns * 100.0 / processorCount;
                                cpuPercent = std::clamp(raw, 0.0, 100.0);
                            }
                        }
                        lastProcessTime = processTime;
                        lastCpuWall = now;
                        hasCpuSample = true;
                    }

                    double workingSetMb = 0.0;
                    double committedMemoryMb = 0.0;
                    PROCESS_MEMORY_COUNTERS_EX memory{};
                    memory.cb = sizeof(memory);
                    if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory))) {
                        constexpr double bytesPerMb = 1024.0 * 1024.0;
                        workingSetMb = memory.WorkingSetSize / bytesPerMb;
                        committedMemoryMb = memory.PrivateUsage / bytesPerMb;
                    }

                    double vramUsageMb = 0.0;
                    double vramBudgetMb = 0.0;
                    DXGI_QUERY_VIDEO_MEMORY_INFO vram{};
                    if (adapter && SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vram))) {
                        constexpr double bytesPerMb = 1024.0 * 1024.0;
                        vramUsageMb = vram.CurrentUsage / bytesPerMb;
                        vramBudgetMb = vram.Budget / bytesPerMb;
                    }

                    lock.lock();
                    sample_.processCpuPercent = cpuPercent;
                    if (workingSetMb > 0.0) sample_.workingSetMb = workingSetMb;
                    if (committedMemoryMb > 0.0) sample_.committedMemoryMb = committedMemoryMb;
                    if (vramBudgetMb > 0.0) {
                        sample_.vramUsageMb = vramUsageMb;
                        sample_.vramBudgetMb = vramBudgetMb;
                    }
                    published_.store(++sample_.generation, std::memory_order_release);
                    wake_.wait_for(lock, stop, kSystemRefresh, [this] { return !active_ || resetCpu_; });
                }
            }

            std::mutex mutex_;
            std::condition_variable_any wake_;
            bool active_ = false;
            bool resetCpu_ = false;
            Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter_;
            SystemSample sample_;
            std::atomic<std::uint64_t> published_{0};
            std::jthread thread_; // Last: joins before members above are destroyed.
        };

        SystemSampler g_systemSampler;
        std::uint64_t g_appliedSystemGeneration = 0;

        std::string WideToUtf8(const wchar_t* text) {
            if (!text || !*text) return {};
            const int count = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
            if (count <= 1) return {};
            std::string result(static_cast<std::size_t>(count), '\0');
            WideCharToMultiByte(CP_UTF8, 0, text, -1, result.data(), count, nullptr, nullptr);
            result.pop_back();
            return result;
        }

        void ResetRecentFrames() {
            g_recentStart = 0;
            g_recentCount = 0;
            g_recentTotalSeconds = 0.0;
        }

        void AddRecentFrame(double seconds) {
            if (g_recentCount == kRecentCapacity) {
                g_recentTotalSeconds -= g_recentFrames[g_recentStart];
                g_recentStart = (g_recentStart + 1) & kRecentMask;
                --g_recentCount;
            }
            const std::size_t insertion = (g_recentStart + g_recentCount) & kRecentMask;
            g_recentFrames[insertion] = seconds;
            ++g_recentCount;
            g_recentTotalSeconds += seconds;

            while (g_recentCount > 1 && g_recentTotalSeconds - g_recentFrames[g_recentStart] >= kRollingAverageWindowSeconds) {
                g_recentTotalSeconds -= g_recentFrames[g_recentStart];
                g_recentStart = (g_recentStart + 1) & kRecentMask;
                --g_recentCount;
            }
        }

        double RecentFps(const double windowSeconds) {
            if (g_recentCount == 0 || windowSeconds <= 0.0) return 0.0;

            std::size_t count = 0;
            double totalSeconds = 0.0;
            while (count < g_recentCount && totalSeconds < windowSeconds) {
                const std::size_t index = (g_recentStart + g_recentCount - count - 1) & kRecentMask;
                totalSeconds += g_recentFrames[index];
                ++count;
            }
            return totalSeconds > 0.0 ? static_cast<double>(count) / totalSeconds : 0.0;
        }

        void AddGraphFrame(double seconds) {
            const float milliseconds = static_cast<float>(seconds * 1000.0);
            g_graphBucketSeconds += seconds;
            g_graphBucketMaximumMs = std::max(g_graphBucketMaximumMs, milliseconds);
            if (g_graphBucketSeconds < kGraphBucketSeconds) return;

            g_graph[g_graphHead] = g_graphBucketMaximumMs;
            g_graphHead = (g_graphHead + 1) % GraphSampleCapacity;
            g_graphCount = std::min(g_graphCount + 1, GraphSampleCapacity);
            ++g_graphRevision;
            g_graphBucketSeconds -= kGraphBucketSeconds;
            g_graphBucketMaximumMs = 0.0f;
        }

        // Hitches have their own limit so a bad match leaves room for the
        // other events. A hitch is added as its frame counts; any other event
        // belongs after the held frames, which count before the next one.
        void AddEvent(const MatchHistory::EventKind kind, const float value, std::string detail = {}, std::string champion = {}) {
            const bool hitch = kind == MatchHistory::EventKind::Hitch;
            if (!g_matchActive || g_events.size() >= kEventLimit || (hitch && g_hitchEvents >= kHitchEventLimit)) return;
            if (hitch) ++g_hitchEvents;
            const double seconds = g_matchFrames.totalSeconds + (hitch ? 0.0 : g_heldSeconds);
            g_events.push_back({static_cast<float>(seconds), kind, value, std::move(detail), std::move(champion)});
        }

        void PushTimelineBucket() {
            if (g_timelineBucket.frames == 0 || g_timelineBucket.seconds <= 0.0 || g_timelineFps.size() >= kTimelineCapacity) return;
            g_timelineFps.push_back(static_cast<float>(g_timelineBucket.frames / g_timelineBucket.seconds));
            g_timelineWorstMs.push_back(g_timelineBucket.worstMs);
        }

        void AddTimelineFrame(double seconds) {
            g_timelineBucket.seconds += seconds;
            ++g_timelineBucket.frames;
            g_timelineBucket.worstMs = std::max(g_timelineBucket.worstMs, static_cast<float>(seconds * 1000.0));
            if (g_timelineBucket.seconds < MatchHistory::TimelineBucketSeconds) return;
            PushTimelineBucket();
            g_timelineBucket = {};
        }

        void CountFrame(const double seconds) {
            AddTimelineFrame(seconds);
            g_matchFrames.Add(seconds);
            if (seconds * 1000.0 > 33.333) AddEvent(MatchHistory::EventKind::Hitch, static_cast<float>(seconds * 1000.0));
        }

        void HoldFrame(const Tick now, const double seconds) {
            g_heldFrames.push_back({now, seconds});
            g_heldSeconds += seconds;
        }

        void CountHeldFrames(const Tick now) {
            const Tick holdTicks = TicksForMilliseconds(kHoldBeforeCountingMs);
            while (!g_heldFrames.empty() && now - g_heldFrames.front().presentedAt >= holdTicks) {
                const double seconds = g_heldFrames.front().seconds;
                g_heldFrames.pop_front();
                g_heldSeconds = g_heldFrames.empty() ? 0.0 : g_heldSeconds - seconds;
                CountFrame(seconds);
            }
        }

        void DropHeldFrames() {
            g_heldFrames.clear();
            g_heldSeconds = 0.0;
        }

        void ResetMatchSamples() {
            g_matchFrames.Reset();
            g_pinnedSamples = g_foregroundSamples = 0;
            g_matchPing.Reset();
            ResetRecentFrames();
            g_highestShownFps = 0.0;
            g_graph.fill(0.0f);
            g_graphCount = 0;
            g_graphHead = 0;
            ++g_graphRevision;
            g_graphBucketSeconds = 0.0;
            g_graphBucketMaximumMs = 0.0f;
            g_timelineBucket = {};
            g_timelineFps.clear();
            g_timelineWorstMs.clear();
            g_events.clear();
            g_hitchEvents = 0;
            DropHeldFrames();
        }

        void ResetMatchSnapshot() {
            ++g_snapshot.revision;
            g_snapshot.currentFps = 0.0;
            g_snapshot.rollingTenSecondAverageFps = 0.0;
            g_snapshot.frameTimeMs = 0.0;
            g_snapshot.gpuTimeMs = 0.0;
            g_snapshot.gameTimeMs = 0.0;
            g_snapshot.averageFps = 0.0;
            g_snapshot.highestFps = 0.0;
            g_snapshot.onePercentLow = 0.0;
            g_snapshot.pointOnePercentLow = 0.0;
            g_snapshot.worstFrameMs = 0.0;
            g_snapshot.stabilityPercent = 0.0;
            g_snapshot.hitchesPerMinute = 0.0;
            g_snapshot.sampledFrames = 0;
            g_snapshot.hitch33Count = 0;
            g_snapshot.hitch50Count = 0;
            g_snapshot.hitch100Count = 0;
            g_snapshot.currentPingMs = 0;
            g_snapshot.averagePingMs = 0.0;
            g_snapshot.pingJitterMs = 0.0;
            g_snapshot.p95PingMs = 0;
            g_snapshot.maxPingMs = 0;
            g_snapshot.matchSeconds = 0;
            g_snapshot.peakWorkingSetMb = 0.0;
            g_snapshot.peakVramUsageMb = 0.0;
            g_snapshot.graphSamples.fill(0.0f);
            g_snapshot.graphCount = 0;
            g_snapshot.graphHead = 0;
            g_snapshotGraphRevision = g_graphRevision;
        }

        // Frames, ping, and the memory peaks start over. The match and its
        // clock carry on, and its record covers the Boost options from here.
        void RestartStatistics() {
            ResetMatchSamples();
            ResetMatchSnapshot();
            g_peakWorkingSetMb = g_workingSetMb;
            g_peakVramUsageMb = g_vramUsageMb;
            g_lastDerivedRefresh = 0;
            g_matchBoostProfile = PerformanceProduct::state.boostProfile;
            g_matchBoost = PerformanceProduct::state.boost;
            g_lastSeenBoostProfile = g_matchBoostProfile;
            g_lastSeenBoost = g_matchBoost;
            g_matchBoostChanged = false;
            if (!Proton::Active()) SlowFrameWatch::Restart();
        }

        // Hands the match's statistics to the history. Matches too short to
        // say anything and Shooting Range sessions are skipped.
        void FinishMatchRecord(const bool completed) {
            if (g_matchShootingRange || g_matchFrames.frameCount < kMinimumRecordFrames || g_matchFrames.totalSeconds < kMinimumRecordSeconds) return;
            const int targetFps = PerformanceProduct::state.targetFps;
            MatchHistory::Record record;
            record.finishedAt = static_cast<std::int64_t>(std::time(nullptr));
            record.map = g_matchMap;
            record.champion = g_matchChampion;
            record.completed = completed;
            record.seconds = g_matchFrames.totalSeconds;
            record.matchSeconds = g_lastMatchSeconds;
            record.frames = g_matchFrames.frameCount;
            record.pinnedSamples = g_pinnedSamples;
            record.foregroundSamples = g_foregroundSamples;
            record.averageFps = g_matchFrames.frameCount / g_matchFrames.totalSeconds;
            record.highestFps = g_highestShownFps;
            record.onePercentLow = g_matchFrames.LowFps(0.01);
            record.pointOnePercentLow = g_matchFrames.LowFps(0.001);
            record.worstFrameMs = g_matchFrames.worstFrameMs;
            record.stabilityPercent = g_matchFrames.StabilityPercent(targetFps);
            record.targetFps = targetFps;
            record.hitch33Count = g_matchFrames.hitch33Count;
            record.hitch50Count = g_matchFrames.hitch50Count;
            record.hitch100Count = g_matchFrames.hitch100Count;
            record.averagePingMs = g_matchPing.count > 0 ? static_cast<double>(g_matchPing.total) / g_matchPing.count : 0.0;
            record.pingJitterMs = g_matchPing.deltaCount > 0 ? g_matchPing.totalAbsoluteDelta / g_matchPing.deltaCount : 0.0;
            record.p95PingMs = g_matchPing.Percentile(0.95);
            record.maxPingMs = g_matchPing.maximum;
            record.peakMemoryMb = g_peakWorkingSetMb;
            record.peakVramMb = g_peakVramUsageMb;
            record.boostProfile = g_matchBoostProfile;
            record.boost = g_matchBoost;
            record.boostChanged = g_matchBoostChanged || PerformanceProduct::state.boost != g_matchBoost || PerformanceProduct::state.boostProfile != g_matchBoostProfile;
            if (!Proton::Active()) record.slowFrames = SlowFrameWatch::Collect();
            // A last stretch of at least half a bucket still counts.
            if (g_timelineBucket.seconds >= MatchHistory::TimelineBucketSeconds * 0.5) PushTimelineBucket();
            MatchHistory::Timeline timeline;
            timeline.seconds = MatchHistory::TimelineBucketSeconds;
            timeline.fps = std::move(g_timelineFps);
            timeline.worstMs = std::move(g_timelineWorstMs);
            timeline.events = std::move(g_events);
            MatchHistory::Queue(std::move(record), std::move(timeline));
        }

        void BeginMatch(const GameTelemetry& game, const Tick now) {
            g_matchActive = true;
            g_matchIdentity = game.matchIdentity;
            g_lastMatchSeconds = game.matchSeconds;
            g_displayGame = game;
            g_matchMap = game.map;
            g_matchChampion = game.champion;
            g_matchShootingRange = game.shootingRange;
            g_appliedRespawns = game.respawns;
            g_backgroundSince = 0;
            g_countFrom = now + TicksForMilliseconds(kLoadInSettleMs);
            g_roundOver = game.roundOver;
            RestartStatistics();
            g_processCpuPercent = 0.0;
            g_lastSystemRefresh = 0;
            g_lastPingRefresh = now - TicksForMilliseconds(kPingRefreshMs);
            g_systemSampler.SetActive(true, true);
        }

        void EndMatch() {
            g_matchActive = false;
            g_systemSampler.SetActive(false, false);
            g_displayGame = {};
            ResetMatchSamples();
            ResetMatchSnapshot();
            g_peakWorkingSetMb = 0.0;
            g_peakVramUsageMb = 0.0;
            g_lastDerivedRefresh = 0;
        }

        void ApplyGameTelemetry(const GameTelemetry& game, const Tick now) {
            const bool restarted = game.matchActive && g_matchActive && (game.matchIdentity != g_matchIdentity || game.matchSeconds + 5 < g_lastMatchSeconds);
            if (game.matchActive && (!g_matchActive || restarted)) {
                if (restarted) FinishMatchRecord(false);
                BeginMatch(game, now);
            } else if (!game.matchActive && g_matchActive) {
                FinishMatchRecord(game.matchOver);
                EndMatch();
            }

            if (game.matchActive) {
                g_displayGame = game;
                g_lastMatchSeconds = game.matchSeconds;
                if (!game.map.empty()) g_matchMap = game.map;
                if (!game.champion.empty()) g_matchChampion = game.champion;
                if (game.shootingRange) g_matchShootingRange = true;
                if (game.respawns < g_appliedRespawns) g_appliedRespawns = game.respawns;
                for (; g_appliedRespawns < game.respawns; ++g_appliedRespawns)
                    AddEvent(MatchHistory::EventKind::Respawn, 0.0f);
                // The frames just before a round is decided carry its stall.
                if (game.roundOver && !g_roundOver) DropHeldFrames();
                if (!game.roundOver && g_roundOver) g_countFrom = std::max(g_countFrom, now + TicksForMilliseconds(kResumeSettleMs));
                g_roundOver = game.roundOver;
            }

            if (g_matchActive && now - g_lastPingRefresh >= TicksForMilliseconds(kPingRefreshMs)) {
                g_matchPing.Add(game.pingMs);
                g_lastPingRefresh = now;
            }
        }

        void ApplyPendingGameTelemetry(const Tick now) {
            const std::uint64_t generation = g_gameTelemetryGeneration.load(std::memory_order_acquire);
            if (generation == g_appliedGameTelemetryGeneration) return;

            GameTelemetry game;
            std::vector<GameEvent> events;
            std::unique_lock<std::mutex> lock(g_gameTelemetryMutex, std::try_to_lock);
            if (!lock.owns_lock()) return;
            game = g_gameTelemetry;
            events.swap(g_pendingGameEvents);
            lock.unlock();

            g_appliedGameTelemetryGeneration = generation;
            ApplyGameTelemetry(game, now);
            for (GameEvent& event : events)
                AddEvent(event.kind, event.value, std::move(event.detail), std::move(event.champion));
        }

        bool D3D9PresentParameters(IDirect3DDevice9* device, D3DPRESENT_PARAMETERS& parameters) {
            Microsoft::WRL::ComPtr<IDirect3DSwapChain9> swapChain;
            return SUCCEEDED(device->GetSwapChain(0, &swapChain)) && SUCCEEDED(swapChain->GetPresentParameters(&parameters));
        }

        // D3D9 does not name its DXGI adapter, so it is the adapter that
        // drives the monitor of the D3D9 device's adapter.
        Microsoft::WRL::ComPtr<IDXGIAdapter> D3D9Adapter(IDirect3DDevice9* device) {
            Microsoft::WRL::ComPtr<IDirect3D9> direct3D;
            D3DDEVICE_CREATION_PARAMETERS creation{};
            if (FAILED(device->GetDirect3D(&direct3D)) || FAILED(device->GetCreationParameters(&creation))) return {};
            const HMONITOR monitor = direct3D->GetAdapterMonitor(creation.AdapterOrdinal);
            Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
            if (!monitor || FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return {};
            Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
            for (UINT adapterIndex = 0; factory->EnumAdapters1(adapterIndex, adapter.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++adapterIndex) {
                Microsoft::WRL::ComPtr<IDXGIOutput> output;
                for (UINT outputIndex = 0; adapter->EnumOutputs(outputIndex, output.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++outputIndex) {
                    DXGI_OUTPUT_DESC description{};
                    if (SUCCEEDED(output->GetDesc(&description)) && description.Monitor == monitor) return adapter;
                }
            }
            return {};
        }

        void UpdateAdapter(const ProductGraphicsDevice& graphics) {
            if (!graphics.device || graphics.device == g_adapterDevice) return;
            g_adapterDevice = graphics.device;
            g_adapter.Reset();

            Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
            if (graphics.renderer == ProductRenderer::D3D11) {
                Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
                if (SUCCEEDED(graphics.device->QueryInterface(IID_PPV_ARGS(&dxgiDevice)))) dxgiDevice->GetAdapter(&adapter);
            } else if (graphics.renderer == ProductRenderer::D3D9) {
                adapter = D3D9Adapter(static_cast<IDirect3DDevice9*>(graphics.device));
            }
            if (!adapter) return;
            DXGI_ADAPTER_DESC description{};
            if (SUCCEEDED(adapter->GetDesc(&description))) {
                g_gpuName = WideToUtf8(description.Description);
            }
            adapter.As(&g_adapter);
            g_systemSampler.SetAdapter(g_adapter);
        }

        void UpdateDisplayMetadata(const ProductPresentFrame& frame) {
            g_metadataDevice = frame.graphics.device;
            g_displayMetadataDirty = false;

            g_displayWidth = 0;
            g_displayHeight = 0;
            if (frame.swapChain) {
                DXGI_SWAP_CHAIN_DESC swapDescription{};
                if (SUCCEEDED(frame.swapChain->GetDesc(&swapDescription))) {
                    g_displayWidth = swapDescription.BufferDesc.Width;
                    g_displayHeight = swapDescription.BufferDesc.Height;
                }
            } else if (frame.graphics.renderer == ProductRenderer::D3D9) {
                D3DPRESENT_PARAMETERS parameters{};
                if (D3D9PresentParameters(static_cast<IDirect3DDevice9*>(frame.graphics.device), parameters)) {
                    g_displayWidth = parameters.BackBufferWidth;
                    g_displayHeight = parameters.BackBufferHeight;
                }
            }
            if ((!g_displayWidth || !g_displayHeight) && frame.window) {
                RECT client{};
                if (GetClientRect(frame.window, &client)) {
                    g_displayWidth = static_cast<unsigned>(std::max<LONG>(0, client.right - client.left));
                    g_displayHeight = static_cast<unsigned>(std::max<LONG>(0, client.bottom - client.top));
                }
            }
        }

        void UpdateDynamicDisplayStatistics(const ProductPresentFrame& frame) {
            if (PerformanceProduct::state.showDisplay) {
                BOOL fullscreen = FALSE;
                D3DPRESENT_PARAMETERS parameters{};
                if (frame.swapChain && SUCCEEDED(frame.swapChain->GetFullscreenState(&fullscreen, nullptr))) {
                    g_exclusiveFullscreen = fullscreen != FALSE;
                } else if (frame.graphics.renderer == ProductRenderer::D3D9 && D3D9PresentParameters(static_cast<IDirect3DDevice9*>(frame.graphics.device), parameters)) {
                    g_exclusiveFullscreen = !parameters.Windowed;
                }
            }

            UpdateAdapter(frame.graphics);
        }

        void UpdateSystemStatistics(const ProductPresentFrame& frame, const Tick now) {
            if (!g_matchActive || !frame.graphics.device) return;

            SystemSample sample;
            if (g_systemSampler.Take(sample, g_appliedSystemGeneration)) {
                g_processCpuPercent = sample.processCpuPercent;
                g_workingSetMb = sample.workingSetMb;
                g_committedMemoryMb = sample.committedMemoryMb;
                g_vramUsageMb = sample.vramUsageMb;
                g_vramBudgetMb = sample.vramBudgetMb;
                g_peakWorkingSetMb = std::max(g_peakWorkingSetMb, g_workingSetMb);
                g_peakVramUsageMb = std::max(g_peakVramUsageMb, g_vramUsageMb);
            }

            if (g_lastSystemRefresh != 0 && now - g_lastSystemRefresh < TicksForMilliseconds(kSystemRefreshMs)) {
                return;
            }
            g_lastSystemRefresh = now;
            const bool needsDisplayMetadata = PerformanceProduct::state.showGpu || PerformanceProduct::state.showDisplay;
            if (needsDisplayMetadata && (g_displayMetadataDirty || g_metadataDevice != frame.graphics.device)) {
                UpdateDisplayMetadata(frame);
            }
            UpdateDynamicDisplayStatistics(frame);
        }

        void UpdateSnapshot(const Tick now, double frameSeconds, bool foreground) {
            g_snapshot.matchActive = g_matchActive;
            g_snapshot.foreground = foreground;

            if (!g_matchActive) return;

            const Tick displayRefresh = TicksForMilliseconds(std::clamp(PerformanceProduct::state.updateIntervalMs, 50, 2000));
            const bool refreshDerived = g_lastDerivedRefresh == 0 || now - g_lastDerivedRefresh >= displayRefresh;

            if (refreshDerived) {
                ++g_snapshot.revision;
                if (Proton::Active() && foreground && !g_roundOver && now >= g_countFrom) {
                    ++g_foregroundSamples;
                    if (ProtonAffinity::CurrentStatus() == ProtonAffinity::Status::Active) ++g_pinnedSamples;
                }
                if (frameSeconds > 0.0) {
                    g_snapshot.frameTimeMs = frameSeconds * 1000.0;
                }
                g_snapshot.gpuTimeMs = GpuTimer::GpuTimeMs();
                g_snapshot.gameTimeMs = FrameLimiter::GameTimeMs();
                g_snapshot.currentFps = RecentFps(kCurrentFpsWindowSeconds);
                g_highestShownFps = std::max(g_highestShownFps, g_snapshot.currentFps);
                g_snapshot.highestFps = g_highestShownFps;
                g_snapshot.rollingTenSecondAverageFps = g_recentTotalSeconds > 0.0 ? static_cast<double>(g_recentCount) / g_recentTotalSeconds : 0.0;
                g_snapshot.sampledFrames = g_matchFrames.frameCount;
                g_snapshot.averageFps = g_matchFrames.totalSeconds > 0.0 ? g_matchFrames.frameCount / g_matchFrames.totalSeconds : 0.0;
                if (PerformanceProduct::state.showOnePercentLow) {
                    g_snapshot.onePercentLow = g_matchFrames.LowFps(0.01);
                }
                if (PerformanceProduct::state.showPointOnePercentLow) {
                    g_snapshot.pointOnePercentLow = g_matchFrames.LowFps(0.001);
                }
                g_snapshot.worstFrameMs = g_matchFrames.worstFrameMs;
                if (PerformanceProduct::state.showStability) {
                    g_snapshot.stabilityPercent = g_matchFrames.StabilityPercent(PerformanceProduct::state.targetFps);
                }
                g_snapshot.hitch33Count = g_matchFrames.hitch33Count;
                g_snapshot.hitch50Count = g_matchFrames.hitch50Count;
                g_snapshot.hitch100Count = g_matchFrames.hitch100Count;
                g_snapshot.hitchesPerMinute = g_matchFrames.totalSeconds > 0.0 ? g_matchFrames.hitch33Count * 60.0 / g_matchFrames.totalSeconds : 0.0;
                if (PerformanceProduct::state.showPingStats) {
                    g_snapshot.averagePingMs = g_matchPing.count > 0 ? static_cast<double>(g_matchPing.total) / g_matchPing.count : 0.0;
                    g_snapshot.pingJitterMs = g_matchPing.deltaCount > 0 ? g_matchPing.totalAbsoluteDelta / g_matchPing.deltaCount : 0.0;
                    g_snapshot.p95PingMs = g_matchPing.Percentile(0.95);
                    g_snapshot.maxPingMs = g_matchPing.maximum;
                }

                g_snapshot.currentPingMs = g_displayGame.pingMs;
                g_snapshot.matchSeconds = g_displayGame.matchSeconds;

                g_snapshot.processCpuPercent = g_processCpuPercent;
                g_snapshot.workingSetMb = g_workingSetMb;
                g_snapshot.committedMemoryMb = g_committedMemoryMb;
                g_snapshot.peakWorkingSetMb = g_peakWorkingSetMb;
                g_snapshot.vramUsageMb = g_vramUsageMb;
                g_snapshot.vramBudgetMb = g_vramBudgetMb;
                g_snapshot.peakVramUsageMb = g_peakVramUsageMb;
                if (g_snapshot.gpuName != g_gpuName) g_snapshot.gpuName = g_gpuName;
                g_snapshot.displayWidth = g_displayWidth;
                g_snapshot.displayHeight = g_displayHeight;
                g_snapshot.refreshRateHz = DisplayRate::Hertz();
                g_snapshot.presentSyncInterval = g_presentSyncInterval;
                g_snapshot.exclusiveFullscreen = g_exclusiveFullscreen;
                if (PerformanceProduct::state.showGraph && PerformanceProduct::state.layout == PerformanceProduct::Layout::Expanded && g_snapshotGraphRevision != g_graphRevision) {
                    g_snapshot.graphSamples = g_graph;
                    g_snapshot.graphCount = g_graphCount;
                    g_snapshot.graphHead = g_graphHead;
                    g_snapshotGraphRevision = g_graphRevision;
                }
                if (PerformanceProduct::state.boost != g_lastSeenBoost || PerformanceProduct::state.boostProfile != g_lastSeenBoostProfile) {
                    g_lastSeenBoost = PerformanceProduct::state.boost;
                    g_lastSeenBoostProfile = PerformanceProduct::state.boostProfile;
                    g_matchBoostChanged = true;
                    AddEvent(MatchHistory::EventKind::BoostChange, 0.0f);
                }
                g_lastDerivedRefresh = now;
            }
        }

        // The level package that owns the world is named after the map.
        std::string MapNameOf(AWorldInfo* world, AGameReplicationInfo* game) {
            static AWorldInfo* namedWorld = nullptr;
            static AGameReplicationInfo* namedGame = nullptr;
            static std::string name;
            if (world != namedWorld || game != namedGame) {
                namedWorld = world;
                namedGame = game;
                name.clear();
                UObject* outer = world;
                for (int depth = 0; outer && depth < 12; ++depth) {
                    const std::string current = outer->GetName();
                    if (!current.empty()) name = current;
                    outer = outer->Outer;
                }
            }
            return name;
        }

        // A pawn that replaces an earlier one in the same match is a respawn;
        // the pawn stays null while the player is dead.
        std::uint32_t CountRespawns(const std::uintptr_t matchIdentity, APawn* pawn) {
            static std::uintptr_t countedMatch = 0;
            static APawn* lastPawn = nullptr;
            static std::uint32_t respawns = 0;
            if (matchIdentity != countedMatch) {
                countedMatch = matchIdentity;
                lastPawn = nullptr;
                respawns = 0;
            }
            if (pawn) {
                if (lastPawn && pawn != lastPawn) ++respawns;
                lastPawn = pawn;
            }
            return respawns;
        }

        std::string PlayerName(ATgRepInfo_Player* player) {
            std::string name = player->PlayerName.IsValid() ? WideToUtf8(player->PlayerName.c_str()) : std::string();
            if (name.size() > kMaximumPlayerNameLength) name.resize(kMaximumPlayerNameLength);
            return name.empty() ? "Someone" : name;
        }

        int TallyId(ATgRepInfo_Player* player) {
            return player->r_nPlayerId > 0 ? player->r_nPlayerId : -player->ObjectInternalInteger;
        }

        void NoteChampion(PlayerTally& tally, ATgRepInfo_Player* player, ReadableMemory::RegionCache& memory) {
            const ATgPawn* pawn = player->r_PawnOwner;
            if (!pawn || !memory.IsReadable(pawn, sizeof(ATgPawn)) || !pawn->Class || pawn->Class == tally.pawnClass) return;
            tally.pawnClass = pawn->Class;
            tally.champion = std::string(ChampionNames::FromPawnClassName(pawn->Class->GetName()));
        }

        std::string TalliedChampion(ATgRepInfo_Player* player) {
            const auto tally = std::find_if(g_tallies.begin(), g_tallies.end(), [id = TallyId(player)](const PlayerTally& t) { return t.id == id; });
            return tally == g_tallies.end() ? std::string() : tally->champion;
        }

        // One event per death on the scoreboard, named after the killer the
        // game recorded for it. When the game names nobody, the one player
        // whose kills rose in the same pass is the killer.
        void CollectKillEvents(AGameReplicationInfo* game, const std::uintptr_t matchIdentity, std::vector<GameEvent>& events) {
            if (matchIdentity != g_talliedMatch) {
                g_talliedMatch = matchIdentity;
                g_tallies.clear();
            }
            // The array's members are private; its layout is the engine's.
            struct RosterView {
                APlayerReplicationInfo** data;
                int count;
                int capacity;
            };
            static_assert(sizeof(RosterView) == sizeof(game->PRIArray));
            RosterView roster{};
            std::memcpy(&roster, &game->PRIArray, sizeof(roster));
            const std::size_t count = static_cast<std::size_t>(std::max(0, roster.count));
            ReadableMemory::RegionCache memory;
            if (count == 0 || count > kMaximumRosterSize || !memory.IsReadable(roster.data, count * sizeof(APlayerReplicationInfo*))) return;

            std::array<ATgRepInfo_Player*, kMaximumRosterSize> players{};
            std::size_t playerCount = 0;
            for (std::size_t i = 0; i < count; ++i) {
                APlayerReplicationInfo* entry = roster.data[i];
                if (!entry || !memory.IsReadable(entry, sizeof(ATgRepInfo_Player)) || !entry->IsA(ATgRepInfo_Player::StaticClass()) || entry->bOnlySpectator) continue;
                players[playerCount++] = static_cast<ATgRepInfo_Player*>(entry);
            }

            ATgRepInfo_Player* const local = GameContext::ReplicationInfo;
            const auto teamOf = [](ATgRepInfo_Player* player) { return player->r_TaskForce ? player->r_TaskForce->TeamIndex : -1; };
            const int localTeam = local ? teamOf(local) : -1;
            struct Death {
                ATgRepInfo_Player* victim;
                ATgRepInfo_Player* killer;
            };
            std::array<Death, kMaximumRosterSize> deaths{};
            std::size_t deathCount = 0;
            ATgRepInfo_Player* risenKiller = nullptr;
            int risenKills = 0;
            for (std::size_t i = 0; i < playerCount; ++i) {
                ATgRepInfo_Player* player = players[i];
                const int id = TallyId(player);
                const int kills = std::max(0, player->r_Scores[static_cast<std::size_t>(ESCORE_TYPE::STYPE_KILLS)]);
                const int playerDeaths = std::max(0, player->r_Scores[static_cast<std::size_t>(ESCORE_TYPE::STYPE_DEATHS)]);
                const auto tally = std::find_if(g_tallies.begin(), g_tallies.end(), [id](const PlayerTally& t) { return t.id == id; });
                if (tally == g_tallies.end()) {
                    g_tallies.push_back({id, kills, playerDeaths, nullptr, {}});
                    NoteChampion(g_tallies.back(), player, memory);
                    continue;
                }
                NoteChampion(*tally, player, memory);
                if (kills > tally->kills) {
                    ++risenKills;
                    risenKiller = player;
                }
                if (playerDeaths > tally->deaths) {
                    // Only a killer still on the roster is trusted.
                    ATgRepInfo_Player* killer = nullptr;
                    for (std::size_t j = 0; j < playerCount; ++j) {
                        if (players[j] == player->s_LastKillerPRI) killer = players[j];
                    }
                    deaths[deathCount++] = {player, killer};
                }
                tally->kills = kills;
                tally->deaths = playerDeaths;
            }

            for (std::size_t i = 0; i < deathCount; ++i) {
                ATgRepInfo_Player* killer = deaths[i].killer;
                ATgRepInfo_Player* victim = deaths[i].victim;
                if (!killer && risenKills == 1 && risenKiller != victim) killer = risenKiller;
                if (killer == victim) killer = nullptr;
                GameEvent event;
                if (victim == local) {
                    event.kind = MatchHistory::EventKind::Death;
                    event.detail = killer ? "Killed by " + PlayerName(killer) : "Died";
                    if (killer) event.champion = TalliedChampion(killer);
                } else {
                    event.kind = MatchHistory::EventKind::Kill;
                    event.value = killer == local ? 0.0f : teamOf(victim) == localTeam ? 2.0f : 1.0f;
                    event.detail = killer ? PlayerName(killer) + " killed " + PlayerName(victim) : PlayerName(victim) + " died";
                    event.champion = TalliedChampion(victim);
                }
                events.push_back(std::move(event));
            }
        }

        // The pawn's class names the champion and stays the same through
        // respawns.
        std::string ChampionOf(APawn* pawn) {
            static const UClass* namedClass = nullptr;
            static std::string champion;
            if (!pawn || !pawn->Class) return {};
            if (pawn->Class != namedClass) {
                namedClass = pawn->Class;
                champion = std::string(ChampionNames::FromPawnClassName(pawn->Class->GetName()));
            }
            return champion;
        }
    } // namespace

    void CaptureGameTelemetry(const bool foreground) {
        // The shared overlay already checked focus on the game thread.
        if (Proton::Active() && foreground != g_hostForeground.load(std::memory_order_relaxed)) g_hostForeground.store(foreground, std::memory_order_relaxed);
        static ULONGLONG lastCapture = 0;
        const ULONGLONG now = GetTickCount64();
        if (lastCapture != 0 && now - lastCapture < 100) return;
        lastCapture = now;

        GameTelemetry telemetry;
        std::vector<GameEvent> events;
        AWorldInfo* world = GameContext::WorldInfo;
        AGameReplicationInfo* game = world ? world->GRI : nullptr;
        ATgRepInfo_Player* player = GameContext::ReplicationInfo;

        if (game) {
            telemetry.matchIdentity = reinterpret_cast<std::uintptr_t>(game);
            telemetry.matchSeconds = std::max(0, game->ElapsedTime);
            telemetry.matchOver = game->bMatchIsOver != 0;
            telemetry.matchActive = !telemetry.matchOver && GameContext::matchStarted.load(std::memory_order_acquire);
            if (game->IsA(ATgRepInfo_Game::StaticClass())) {
                auto* tgGame = static_cast<ATgRepInfo_Game*>(game);
                const EGameTimerState timer = tgGame->r_eGameTimerState;
                telemetry.roundOver = timer == EGameTimerState::TGMTS_MISSION_COMPLETE || timer == EGameTimerState::TGMTS_ROUND_COMPLETE;
                const ETG_GAME_TYPE type = tgGame->r_GameType.GetValue();
                telemetry.shootingRange = type == ETG_GAME_TYPE::TGT_BATTLE_SHOOTINGRANGE || type == ETG_GAME_TYPE::TGT_CHAOS_SHOOTINGRANGE;
            }
            telemetry.map = MapNameOf(world, game);
            telemetry.champion = ChampionOf(GameContext::LocalPawn);
            telemetry.respawns = CountRespawns(telemetry.matchIdentity, GameContext::LocalPawn);
            if (telemetry.matchActive) CollectKillEvents(game, telemetry.matchIdentity, events);
        }

        if (player) {
            telemetry.pingMs = static_cast<int>(player->Ping) * 4;
        }

        {
            std::lock_guard<std::mutex> lock(g_gameTelemetryMutex);
            g_gameTelemetry = telemetry;
            for (GameEvent& event : events)
                g_pendingGameEvents.push_back(std::move(event));
            // Events nobody has taken for a long time belong to no frame.
            if (g_pendingGameEvents.size() > kMaximumRosterSize * 4) g_pendingGameEvents.clear();
        }
        g_gameTelemetryGeneration.fetch_add(1, std::memory_order_release);
    }

    void OnPresent(const ProductPresentFrame& frame) {
        const Tick now = FastClock::Ticks();
        g_presentSyncInterval = frame.syncInterval;

        double frameSeconds = 0.0;
        if (g_hasPresentTimestamp) {
            frameSeconds = TicksToSeconds(now - g_lastPresent);
        }
        g_lastPresent = now;
        g_hasPresentTimestamp = true;

        ApplyPendingGameTelemetry(now);
        if (g_restartRequested.load(std::memory_order_relaxed) && g_restartRequested.exchange(false, std::memory_order_relaxed) && g_matchActive) RestartStatistics();

        if (Proton::Active()) {
            g_cachedForeground = g_hostForeground.load(std::memory_order_relaxed);
        } else if (g_nextForegroundCheck == 0 || now >= g_nextForegroundCheck) {
            g_cachedForeground = HookRuntime::window && GetForegroundWindow() == HookRuntime::window;
            g_nextForegroundCheck = now + TicksForMilliseconds(kForegroundCheckMs);
        }
        const bool foreground = g_cachedForeground;
        if (!foreground && g_wasForeground) {
            ResetRecentFrames();
            g_graphBucketSeconds = 0.0;
            g_graphBucketMaximumMs = 0.0f;
            g_backgroundSince = now;
            // Switching away stalls the frames just before it.
            DropHeldFrames();
        }
        if (foreground && !g_wasForeground) {
            g_countFrom = std::max(g_countFrom, now + TicksForMilliseconds(kResumeSettleMs));
            if (g_matchActive && g_backgroundSince != 0) {
                AddEvent(MatchHistory::EventKind::Background, static_cast<float>(TicksToSeconds(now - g_backgroundSince)));
                g_backgroundSince = 0;
            }
        }
        const bool validFrame = foreground && g_wasForeground && frameSeconds >= kMinimumFrameSeconds && frameSeconds <= kMaximumFrameSeconds;
        const bool validMatchFrame = validFrame && g_matchActive;
        if (validMatchFrame) {
            AddRecentFrame(frameSeconds);
            AddGraphFrame(frameSeconds);
            if (!g_roundOver && now >= g_countFrom) HoldFrame(now, frameSeconds);
        } else if (frameSeconds > kMaximumFrameSeconds) {
            ResetRecentFrames();
            g_graphBucketSeconds = 0.0;
            g_graphBucketMaximumMs = 0.0f;
        }
        CountHeldFrames(now);
        g_wasForeground = foreground;
        const bool countsFrames = g_matchActive && !g_roundOver && now >= g_countFrom;
        if (countsFrames != g_countsMatchFrames.load(std::memory_order_relaxed)) g_countsMatchFrames.store(countsFrames, std::memory_order_relaxed);

        UpdateSystemStatistics(frame, now);
        UpdateSnapshot(now, validMatchFrame ? frameSeconds : 0.0, foreground);
    }

    void OnResize() {
        g_lastSystemRefresh = 0;
        g_displayMetadataDirty = true;
    }

    bool CountsMatchFrames() {
        return g_countsMatchFrames.load(std::memory_order_relaxed);
    }

    void RestartMatchStatistics() {
        g_restartRequested.store(true, std::memory_order_relaxed);
    }

    const Snapshot& GetSnapshot() {
        return g_snapshot;
    }
} // namespace PerformanceMonitor
