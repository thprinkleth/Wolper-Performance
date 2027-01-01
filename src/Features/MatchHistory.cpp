#include "MatchHistory.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <ctime>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <sstream>
#include <stop_token>
#include <system_error>
#include <thread>
#include <utility>

#include "ext/json.hpp"
#include "Proton.h"
#include "src/Runtime/BuildConfig.h"

namespace MatchHistory {
    namespace {
        namespace fs = std::filesystem;
        using Json = nlohmann::json;
        constexpr int kFormat = 1;
        constexpr std::uintmax_t kMaximumSummarySize = 1024 * 1024;
        constexpr std::uintmax_t kMaximumTimelineSize = 16 * 1024 * 1024;
        constexpr std::size_t kMatchLimit = 1000;
        constexpr std::size_t kTimelineLimit = 200000;
        constexpr std::size_t kEventLimit = 4000;
        constexpr const wchar_t* kTimelineSuffix = L".timeline.json";

        struct Pending {
            Record record;
            Timeline timeline;
        };
        std::mutex g_pendingMutex;
        std::vector<Pending> g_pending;
        std::atomic_bool g_hasPending{false};
        std::atomic<std::uint64_t> g_savedGeneration{0};

        // Render thread only. g_names holds the file name of each match in
        // g_matches, in the same order; both stay sorted by name, which is
        // time order because names start with the local finish time.
        std::vector<Record> g_matches;
        std::vector<std::wstring> g_names;
        std::size_t g_unreadable = 0;
        bool g_loading = false;
        bool g_scanned = false;
        std::uint64_t g_scannedGeneration = 0;

        double Rounded(const double value) {
            return std::round(value * 100.0) / 100.0;
        }

        // A finite number within [0, maximum], or zero.
        double Number(const Json& object, const char* key, const double maximum) {
            const auto it = object.find(key);
            if (it == object.end() || !it->is_number()) return 0.0;
            const double value = it->get<double>();
            return std::isfinite(value) ? std::clamp(value, 0.0, maximum) : 0.0;
        }

        // An integer within [minimum, maximum]; a missing one is the minimum.
        int Integer(const Json& object, const char* key, const int minimum, const int maximum) {
            const auto it = object.find(key);
            if (it == object.end() || !it->is_number_integer()) return minimum;
            return static_cast<int>(std::clamp<std::int64_t>(it->get<std::int64_t>(), minimum, maximum));
        }

        std::string Text(const Json& object, const char* key) {
            const auto it = object.find(key);
            if (it == object.end() || !it->is_string()) return {};
            std::string text = it->get<std::string>();
            if (text.size() > 64) text.resize(64);
            return text;
        }

        bool Flag(const Json& object, const char* key) {
            const auto it = object.find(key);
            return it != object.end() && it->is_boolean() && it->get<bool>();
        }

        constexpr std::size_t kSlowCauseLimit = 16;

        Json SlowFramesJson(const SlowFrames& slow) {
            Json causes = Json::array();
            for (const SlowCause& cause : slow.causes)
                causes.push_back({{"kind", static_cast<int>(cause.kind)}, {"module", cause.module}, {"frames", cause.frames}, {"ms", Rounded(cause.ms)}});
            Json sites = Json::array();
            for (const SlowSite& site : slow.sites)
                sites.push_back({{"leaf", site.leaf}, {"callers", site.callers}, {"samples", site.samples}, {"ms", Rounded(site.ms)}});
            Json object = {{"count", slow.count}, {"lostMs", Rounded(slow.lostMs)}, {"usualMs", Rounded(slow.usualMs)}, {"causes", std::move(causes)}, {"sites", std::move(sites)}};
            if (slow.worst.ms > 0.0) object["worst"] = {{"kind", static_cast<int>(slow.worst.kind)}, {"module", slow.worst.module}, {"ms", Rounded(slow.worst.ms)}};
            return object;
        }

        SlowCause ReadSlowCause(const Json& entry) {
            SlowCause cause;
            cause.kind = static_cast<SlowKind>(Integer(entry, "kind", 0, static_cast<int>(SlowKind::CleanUp)));
            cause.module = Text(entry, "module");
            cause.frames = Integer(entry, "frames", 0, INT_MAX);
            cause.ms = Number(entry, "ms", 1e9);
            return cause;
        }

        SlowFrames ReadSlowFrames(const Json& object) {
            SlowFrames slow;
            slow.count = Integer(object, "count", 0, INT_MAX);
            slow.lostMs = Number(object, "lostMs", 1e9);
            slow.usualMs = Number(object, "usualMs", 1e6);
            if (const auto worst = object.find("worst"); worst != object.end() && worst->is_object()) slow.worst = ReadSlowCause(*worst);
            const auto causes = object.find("causes");
            if (causes == object.end() || !causes->is_array()) return slow;
            for (const Json& entry : *causes) {
                if (!entry.is_object() || slow.causes.size() >= kSlowCauseLimit) break;
                slow.causes.push_back(ReadSlowCause(entry));
            }
            return slow;
        }

        std::string SummaryJson(const Record& r) {
            const PerformanceProduct::BoostSettings& b = r.boost;
            Json root{
                {"format", kFormat},
                {"finishedAt", r.finishedAt},
                {"map", r.map},
                {"champion", r.champion},
                {"completed", r.completed},
                {"seconds", Rounded(r.seconds)},
                {"matchSeconds", r.matchSeconds},
                {"frames", r.frames},
                {"averageFps", Rounded(r.averageFps)},
                {"highestFps", Rounded(r.highestFps)},
                {"onePercentLow", Rounded(r.onePercentLow)},
                {"pointOnePercentLow", Rounded(r.pointOnePercentLow)},
                {"worstFrameMs", Rounded(r.worstFrameMs)},
                {"stabilityPercent", Rounded(r.stabilityPercent)},
                {"targetFps", r.targetFps},
                {"hitches", {r.hitch33Count, r.hitch50Count, r.hitch100Count}},
                {"ping", {{"average", Rounded(r.averagePingMs)}, {"jitter", Rounded(r.pingJitterMs)}, {"p95", r.p95PingMs}, {"max", r.maxPingMs}}},
                {"peakMemoryMb", Rounded(r.peakMemoryMb)},
                {"peakVramMb", Rounded(r.peakVramMb)},
                {"boost",
                 {{"profile", static_cast<int>(r.boostProfile)},
                  {"changed", r.boostChanged},
                  {"dedicatedCore", b.dedicatedCore},
                  {"dedicatedCpu", b.dedicatedCpu},
                  {"dedicatedRenderCore", b.dedicatedRenderCore},
                  {"dedicatedRenderCpu", b.dedicatedRenderCpu},
                  {"cacheCores", b.cacheCores},
                  {"clearReservedCores", b.clearReservedCores},
                  {"avoidInterruptCores", b.avoidInterruptCores},
                  {"hudRefresh", static_cast<int>(b.hudRefresh)},
                  {"animationRate", static_cast<int>(b.animationRate)},
                  {"lightingRate", static_cast<int>(b.lightingRate)},
                  {"outOfSight", b.outOfSight},
                  {"ownHiddenBody", b.ownHiddenBody},
                  {"reuseBounds", b.reuseBounds},
                  {"ambientMapEffects", b.ambientMapEffects},
                  {"stripVisualClutter", b.stripVisualClutter},
                  {"skipDepthPrePass", b.skipDepthPrePass},
                  {"hudAtScreenRate", b.hudAtScreenRate},
                  {"reuseUnchangedHud", b.reuseUnchangedHud},
                  {"reuseHudPicture", b.reuseHudPicture},
                  {"memoryCleanup", static_cast<int>(b.memoryCleanup)},
                  {"fasterCleanup", b.fasterCleanup},
                  {"fasterDecals", b.fasterDecals},
                  {"fastAllocator", b.fastAllocator},
                  {"keepTexturesLoaded", b.keepTexturesLoaded},
                  {"gamePriority", static_cast<int>(b.gamePriority)},
                  {"fullSpeedInBackground", b.fullSpeedInBackground},
                  {"gameScheduling", b.gameScheduling},
                  {"holdProcessor", b.holdProcessor},
                  {"backgroundUsageChecks", b.backgroundUsageChecks},
                  {"fewerPopupChecks", b.fewerPopupChecks},
                  {"fewerMouseMessages", b.fewerMouseMessages},
                  {"mouseReader", b.mouseReader},
                  {"fewerBackgroundUpdates", b.fewerBackgroundUpdates},
                  {"fewerHelperJobs", b.fewerHelperJobs},
                  {"scriptCallCache", b.scriptCallCache},
                  {"scriptVariables", b.scriptVariables},
                  {"fasterControllerPolling", b.fasterControllerPolling},
                  {"fewerServerLookups", b.fewerServerLookups},
                  {"fasterGpuSync", b.fasterGpuSync},
                  {"d3d11StateCache", b.d3d11StateCache},
                  {"spinLocks", b.spinLocks},
                  {"renderHandOff", b.renderHandOff},
                  {"flipPresentation", b.flipPresentation},
                  {"lowLatency", b.lowLatency},
                  {"asyncTick", static_cast<int>(b.asyncTick)},
                  {"threadLag", static_cast<int>(b.threadLag)},
                  {"fastEvents", static_cast<int>(b.fastEvents)},
                  {"fastEventsAwakeMicroseconds", b.fastEventsAwakeMicroseconds}}},
            };
            const auto& launch = Proton::Settings();
            if (launch.active) {
                root["proton"] = {{"build", BuildConfig::ProductVersion}, {"requestedFps", launch.frameLimit}, {"requestedLowLatency", launch.lowLatencyRequested}, {"pinnedSamples", r.pinnedSamples}, {"foregroundSamples", r.foregroundSamples}};
                if (r.pinnedSamples) {
                    root["proton"]["gameCpu"] = launch.gameCpu;
                    root["proton"]["renderCpu"] = launch.renderCpu;
                }
            }
            if (r.slowFrames.count > 0) root["slowFrames"] = SlowFramesJson(r.slowFrames);
            // Replace invalid UTF-8 in names instead of failing the whole save.
            return root.dump(1, ' ', false, Json::error_handler_t::replace);
        }

        bool ReadSummary(const std::string& text, Record& result) {
            try {
                const Json root = Json::parse(text, nullptr, false);
                if (!root.is_object() || Integer(root, "format", 0, INT_MAX) != kFormat) return false;
                Record r;
                r.finishedAt = static_cast<std::int64_t>(Number(root, "finishedAt", 1e12));
                r.map = Text(root, "map");
                r.champion = Text(root, "champion");
                r.completed = Flag(root, "completed");
                r.seconds = Number(root, "seconds", 864000.0);
                r.matchSeconds = Integer(root, "matchSeconds", 0, 864000);
                r.frames = static_cast<std::uint64_t>(Number(root, "frames", 1e12));
                r.averageFps = Number(root, "averageFps", 100000.0);
                r.highestFps = Number(root, "highestFps", 100000.0);
                r.onePercentLow = Number(root, "onePercentLow", 100000.0);
                r.pointOnePercentLow = Number(root, "pointOnePercentLow", 100000.0);
                r.worstFrameMs = Number(root, "worstFrameMs", 1e6);
                r.stabilityPercent = Number(root, "stabilityPercent", 100.0);
                r.targetFps = Integer(root, "targetFps", 0, 1000);
                if (const auto hitches = root.find("hitches"); hitches != root.end() && hitches->is_array() && hitches->size() == 3) {
                    int* const counts[] = {&r.hitch33Count, &r.hitch50Count, &r.hitch100Count};
                    for (std::size_t i = 0; i < 3; ++i) {
                        if ((*hitches)[i].is_number_integer()) *counts[i] = static_cast<int>(std::clamp<std::int64_t>((*hitches)[i].get<std::int64_t>(), 0, INT_MAX));
                    }
                }
                if (const auto ping = root.find("ping"); ping != root.end() && ping->is_object()) {
                    r.averagePingMs = Number(*ping, "average", 100000.0);
                    r.pingJitterMs = Number(*ping, "jitter", 100000.0);
                    r.p95PingMs = Integer(*ping, "p95", 0, 100000);
                    r.maxPingMs = Integer(*ping, "max", 0, 100000);
                }
                r.peakMemoryMb = Number(root, "peakMemoryMb", 1e9);
                r.peakVramMb = Number(root, "peakVramMb", 1e9);
                if (const auto boost = root.find("boost"); boost != root.end() && boost->is_object()) {
                    PerformanceProduct::BoostSettings& b = r.boost;
                    // Light and Medium ran options no current profile has.
                    r.boostProfile = PerformanceProduct::SavedBoostProfile(Integer(*boost, "profile", 0, 6), PerformanceProduct::BoostProfile::Custom);
                    r.boostChanged = Flag(*boost, "changed");
                    b.dedicatedCore = Flag(*boost, "dedicatedCore");
                    b.dedicatedCpu = Integer(*boost, "dedicatedCpu", -1, 1024);
                    b.dedicatedRenderCore = Flag(*boost, "dedicatedRenderCore");
                    b.dedicatedRenderCpu = Integer(*boost, "dedicatedRenderCpu", -1, 1024);
                    b.cacheCores = Flag(*boost, "cacheCores");
                    b.clearReservedCores = Flag(*boost, "clearReservedCores");
                    b.avoidInterruptCores = Flag(*boost, "avoidInterruptCores");
                    b.hudRefresh = static_cast<PerformanceProduct::UpdateRate>(Integer(*boost, "hudRefresh", 0, 3));
                    b.animationRate = static_cast<PerformanceProduct::UpdateRate>(Integer(*boost, "animationRate", 0, 3));
                    b.lightingRate = static_cast<PerformanceProduct::UpdateRate>(Integer(*boost, "lightingRate", 0, 3));
                    b.outOfSight = Flag(*boost, "outOfSight");
                    b.ownHiddenBody = Flag(*boost, "ownHiddenBody");
                    b.reuseBounds = Flag(*boost, "reuseBounds");
                    b.ambientMapEffects = Flag(*boost, "ambientMapEffects");
                    b.stripVisualClutter = Flag(*boost, "stripVisualClutter");
                    b.skipDepthPrePass = Flag(*boost, "skipDepthPrePass");
                    b.hudAtScreenRate = Flag(*boost, "hudAtScreenRate");
                    b.reuseUnchangedHud = Flag(*boost, "reuseUnchangedHud");
                    b.reuseHudPicture = Flag(*boost, "reuseHudPicture");
                    b.memoryCleanup = static_cast<PerformanceProduct::MemoryCleanup>(Integer(*boost, "memoryCleanup", 0, 3));
                    b.fasterCleanup = Flag(*boost, "fasterCleanup");
                    b.fasterDecals = Flag(*boost, "fasterDecals");
                    b.fastAllocator = Flag(*boost, "fastAllocator");
                    b.keepTexturesLoaded = Flag(*boost, "keepTexturesLoaded");
                    b.gamePriority = static_cast<PerformanceProduct::GamePriority>(Integer(*boost, "gamePriority", 0, 2));
                    b.fullSpeedInBackground = Flag(*boost, "fullSpeedInBackground");
                    b.gameScheduling = Flag(*boost, "gameScheduling");
                    b.holdProcessor = Flag(*boost, "holdProcessor");
                    b.backgroundUsageChecks = Flag(*boost, "backgroundUsageChecks");
                    b.fewerPopupChecks = Flag(*boost, "fewerPopupChecks");
                    b.fewerMouseMessages = Flag(*boost, "fewerMouseMessages");
                    b.mouseReader = Flag(*boost, "mouseReader");
                    b.fewerBackgroundUpdates = Flag(*boost, "fewerBackgroundUpdates");
                    b.fewerHelperJobs = Flag(*boost, "fewerHelperJobs");
                    b.scriptCallCache = Flag(*boost, "scriptCallCache");
                    b.scriptVariables = Flag(*boost, "scriptVariables");
                    b.fasterControllerPolling = Flag(*boost, "fasterControllerPolling");
                    b.fewerServerLookups = Flag(*boost, "fewerServerLookups");
                    b.fasterGpuSync = Flag(*boost, "fasterGpuSync");
                    b.d3d11StateCache = Flag(*boost, "d3d11StateCache");
                    b.spinLocks = Flag(*boost, "spinLocks");
                    b.renderHandOff = Flag(*boost, "renderHandOff");
                    b.flipPresentation = Flag(*boost, "flipPresentation");
                    b.lowLatency = Flag(*boost, "lowLatency");
                    b.asyncTick = static_cast<PerformanceProduct::EngineSwitch>(Integer(*boost, "asyncTick", 0, 2));
                    b.threadLag = static_cast<PerformanceProduct::EngineSwitch>(Integer(*boost, "threadLag", 0, 2));
                    b.fastEvents = static_cast<PerformanceProduct::FastEvents>(Integer(*boost, "fastEvents", 0, 2));
                    b.fastEventsAwakeMicroseconds = Integer(*boost, "fastEventsAwakeMicroseconds", 40, 4000);
                }
                if (const auto slow = root.find("slowFrames"); slow != root.end() && slow->is_object()) r.slowFrames = ReadSlowFrames(*slow);
                if (r.finishedAt <= 0 || r.frames == 0 || r.seconds <= 0.0) return false;
                result = std::move(r);
                return true;
            } catch (...) {
                return false;
            }
        }

        Json Values(const std::vector<float>& values) {
            Json result = Json::array();
            for (const float value : values)
                result.push_back(std::round(static_cast<double>(value) * 10.0) / 10.0);
            return result;
        }

        // Any invalid value drops the whole line, since its stretches must
        // line up with the other line's.
        std::vector<float> ReadValues(const Json& object, const char* key) {
            std::vector<float> result;
            const auto it = object.find(key);
            if (it == object.end() || !it->is_array()) return result;
            result.reserve(std::min(it->size(), kTimelineLimit));
            for (const auto& value : *it) {
                if (result.size() >= kTimelineLimit) break;
                if (!value.is_number()) return {};
                const double number = value.get<double>();
                if (!std::isfinite(number) || number < 0.0 || number > 100000.0) return {};
                result.push_back(static_cast<float>(number));
            }
            return result;
        }

        // Each event is [seconds, kind, value], with the detail text fourth
        // and the champion fifth when there are any.
        Json EventsJson(const std::vector<Event>& events) {
            Json result = Json::array();
            for (const Event& e : events) {
                Json entry{std::round(static_cast<double>(e.seconds) * 100.0) / 100.0, static_cast<int>(e.kind), std::round(static_cast<double>(e.value) * 10.0) / 10.0};
                if (!e.detail.empty() || !e.champion.empty()) entry.push_back(e.detail);
                if (!e.champion.empty()) entry.push_back(e.champion);
                result.push_back(std::move(entry));
            }
            return result;
        }

        // Malformed events are skipped rather than dropping the match.
        std::vector<Event> ReadEvents(const Json& object) {
            std::vector<Event> result;
            const auto it = object.find("events");
            if (it == object.end() || !it->is_array()) return result;
            for (const auto& entry : *it) {
                if (result.size() >= kEventLimit) break;
                if (!entry.is_array() || entry.size() < 3 || entry.size() > 5 || !entry[0].is_number() || !entry[1].is_number_integer() || !entry[2].is_number()) continue;
                const double seconds = entry[0].get<double>();
                const std::int64_t kind = entry[1].get<std::int64_t>();
                const double value = entry[2].get<double>();
                if (!std::isfinite(seconds) || seconds < 0.0 || seconds > 1e6 || kind < 0 || kind > static_cast<int>(EventKind::Death) || !std::isfinite(value) || value < 0.0 || value > 1e6) continue;
                Event event{static_cast<float>(seconds), static_cast<EventKind>(kind), static_cast<float>(value), {}, {}};
                if (entry.size() > 3 && entry[3].is_string()) {
                    event.detail = entry[3].get<std::string>();
                    if (event.detail.size() > 96) event.detail.resize(96);
                }
                if (entry.size() > 4 && entry[4].is_string()) {
                    event.champion = entry[4].get<std::string>();
                    if (event.champion.size() > 32) event.champion.resize(32);
                }
                result.push_back(std::move(event));
            }
            return result;
        }

        std::string TimelineJson(const Timeline& t) {
            const Json root{{"format", kFormat}, {"seconds", t.seconds}, {"fps", Values(t.fps)}, {"worstMs", Values(t.worstMs)}, {"events", EventsJson(t.events)}};
            return root.dump(-1, ' ', false, Json::error_handler_t::replace);
        }

        // `values` holds the stretches and `events` the events; they are the
        // same object in a timeline file.
        bool ReadTimeline(const Json& values, const Json& events, Timeline& result) {
            if (!values.is_object()) return false;
            Timeline t;
            // Files from before the stretch length was written used
            // five-second stretches.
            t.seconds = Number(values, "seconds", 3600.0);
            if (t.seconds <= 0.0) t.seconds = 5.0;
            t.fps = ReadValues(values, "fps");
            t.worstMs = ReadValues(values, "worstMs");
            if (t.worstMs.size() != t.fps.size()) t.worstMs.assign(t.fps.size(), 0.0f);
            if (events.is_object()) t.events = ReadEvents(events);
            result = std::move(t);
            return true;
        }

        std::wstring Stamp(const Record& record) {
            const std::time_t finished = static_cast<std::time_t>(record.finishedAt);
            std::tm local{};
            wchar_t stamp[32] = L"match";
            if (localtime_s(&local, &finished) == 0) std::wcsftime(stamp, std::size(stamp), L"%Y-%m-%d_%H-%M-%S", &local);
            return stamp;
        }

        fs::path TimelinePath(const fs::path& summary) {
            fs::path path = summary;
            path.replace_extension();
            path += kTimelineSuffix;
            return path;
        }

        // Writes through a temporary file, so readers never see a partial file.
        bool WriteFile(const fs::path& path, const std::string& text) {
            fs::path temporary = path;
            temporary += L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetCurrentThreadId());
            try {
                std::error_code error;
                {
                    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
                    if (!output) return false;
                    output.write(text.data(), static_cast<std::streamsize>(text.size()));
                    if (!output) {
                        output.close();
                        fs::remove(temporary, error);
                        return false;
                    }
                }
                if (!MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                    fs::remove(temporary, error);
                    return false;
                }
                return true;
            } catch (...) {
                std::error_code ignored;
                fs::remove(temporary, ignored);
                return false;
            }
        }

        // Reads directly from the open stream with a strict byte ceiling,
        // avoiding file_size TOCTOU (CWE-367) and unbounded reads (CWE-400).
        bool ReadFile(const fs::path& path, const std::uintmax_t maximum, std::string& text) {
            try {
                std::ifstream input(path, std::ios::binary);
                if (!input) return false;
                text.clear();
                std::array<char, 8192> chunk{};
                while (input) {
                    input.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
                    const std::streamsize got = input.gcount();
                    if (got <= 0) break;
                    if (static_cast<std::uintmax_t>(text.size()) + static_cast<std::uintmax_t>(got) > maximum) {
                        text.clear();
                        return false;
                    }
                    text.append(chunk.data(), static_cast<std::size_t>(got));
                }
                return !input.bad();
            } catch (...) {
                text.clear();
                return false;
            }
        }

        // The timeline goes first, so a summary never appears without it.
        bool Save(const Pending& pending) {
            const fs::path directory = Directory();
            if (directory.empty()) return false;
            std::error_code error;
            fs::create_directories(directory, error);
            if (error) return false;
            const fs::path summary = directory / (Stamp(pending.record) + L".json");
            return WriteFile(TimelinePath(summary), TimelineJson(pending.timeline)) && WriteFile(summary, SummaryJson(pending.record));
        }

        bool LoadSummary(const fs::path& path, Record& record) {
            std::string text;
            if (!ReadFile(path, kMaximumSummarySize, text) || !ReadSummary(text, record)) return false;
            record.file = path;
            return true;
        }

        // The newest summary files, oldest first.
        std::vector<fs::path> List(const fs::path& directory) {
            std::vector<fs::path> result;
            try {
                std::error_code error;
                if (directory.empty() || !fs::is_directory(directory, error)) return result;
                for (fs::directory_iterator it(directory, error), end; !error && it != end; it.increment(error)) {
                    if (!it->is_regular_file(error) || it->path().extension() != L".json") continue;
                    if (it->path().filename().native().ends_with(kTimelineSuffix)) continue;
                    result.push_back(it->path());
                }
                std::sort(result.begin(), result.end(), [](const fs::path& a, const fs::path& b) { return a.filename().native() < b.filename().native(); });
                if (result.size() > kMatchLimit) result.erase(result.begin(), result.end() - static_cast<std::ptrdiff_t>(kMatchLimit));
            } catch (...) {
                result.clear();
            }
            return result;
        }

        void AddFiles(std::vector<fs::path>& files, const fs::path& directory, const wchar_t* extension) {
            std::error_code error;
            for (fs::directory_iterator it(directory, error), end; !error && it != end; it.increment(error)) {
                std::error_code unreadable;
                if (it->is_regular_file(unreadable) && it->path().extension() == extension) files.push_back(it->path());
            }
        }

        // Every match's files, and the recordings an early version kept beside
        // them.
        std::vector<fs::path> SavedFiles() {
            std::vector<fs::path> files;
            const fs::path directory = Directory();
            if (directory.empty()) return files;
            AddFiles(files, directory, L".json");
            AddFiles(files, directory.parent_path() / L"captures", L".csv");
            return files;
        }

        // What a scan found since the render thread last took it.
        struct Found {
            // Every summary file in the folder, sorted; set once the scan
            // has listed it.
            std::optional<std::vector<std::wstring>> listing;
            // Matches the render thread did not have, by file name.
            std::vector<std::pair<std::wstring, Record>> matches;
            std::size_t unreadable = 0;
            bool done = false;
        };

        // Reads the folder on its own thread, so the menu never waits on the
        // disk. A scan lists the summary files and reads the ones the render
        // thread does not have yet, newest first, handing each over as soon
        // as it is read.
        class Reader {
        public:
            // Render thread. Starts a scan that skips the files named in
            // `known`, which is sorted, replacing any scan in progress.
            void Scan(std::vector<std::wstring> known) {
                {
                    std::lock_guard lock(mutex_);
                    ++scan_;
                    known_ = std::move(known);
                    found_ = {};
                }
                if (thread_.joinable()) {
                    wake_.notify_one();
                } else {
                    thread_ = std::jthread([this](const std::stop_token stop) { Run(stop); });
                }
            }

            // Render thread.
            Found Take() {
                std::lock_guard lock(mutex_);
                return std::exchange(found_, {});
            }

        private:
            void Run(const std::stop_token stop) {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                std::uint64_t handled = 0;
                std::unique_lock lock(mutex_);
                while (wake_.wait(lock, stop, [&] { return scan_ != handled; })) {
                    handled = scan_;
                    const std::vector<std::wstring> known = std::move(known_);
                    lock.unlock();
                    ReadFolder(handled, known, stop);
                    lock.lock();
                }
            }

            void ReadFolder(const std::uint64_t scan, const std::vector<std::wstring>& known, const std::stop_token& stop) {
                const std::vector<fs::path> files = List(Directory());
                std::vector<std::wstring> names;
                names.reserve(files.size());
                for (const fs::path& file : files)
                    names.push_back(file.filename().native());
                if (!Hand(scan, [&](Found& found) { found.listing = names; })) return;
                for (std::size_t i = files.size(); i-- > 0;) {
                    if (stop.stop_requested()) return;
                    if (std::binary_search(known.begin(), known.end(), names[i])) continue;
                    Record record;
                    const bool read = LoadSummary(files[i], record);
                    const bool current = Hand(scan, [&](Found& found) {
                        if (read) {
                            found.matches.emplace_back(std::move(names[i]), std::move(record));
                        } else {
                            ++found.unreadable;
                        }
                    });
                    if (!current) return;
                }
                Hand(scan, [](Found& found) { found.done = true; });
            }

            // Applies `update` to what the render thread takes next. False
            // once a newer scan has replaced `scan`.
            template<typename Update>
            bool Hand(const std::uint64_t scan, Update&& update) {
                std::lock_guard lock(mutex_);
                if (scan_ != scan) return false;
                update(found_);
                return true;
            }

            std::mutex mutex_;
            std::condition_variable_any wake_;
            std::uint64_t scan_ = 0;
            std::vector<std::wstring> known_;
            Found found_;
            std::jthread thread_; // Last: joins before the state above is destroyed.
        };

        Reader g_reader;

        // Render thread. Adds what the reader found to the matches on show.
        void TakeFound() {
            Found found = g_reader.Take();
            g_unreadable += found.unreadable;
            if (found.done) g_loading = false;
            if (found.listing) {
                // Drops the matches whose files are gone.
                std::size_t kept = 0;
                for (std::size_t i = 0; i < g_names.size(); ++i) {
                    if (!std::binary_search(found.listing->begin(), found.listing->end(), g_names[i])) continue;
                    if (kept != i) {
                        g_names[kept] = std::move(g_names[i]);
                        g_matches[kept] = std::move(g_matches[i]);
                    }
                    ++kept;
                }
                g_names.resize(kept);
                g_matches.resize(kept);
            }
            if (found.matches.empty()) return;

            // Both lists sorted by name merge in one pass.
            std::sort(found.matches.begin(), found.matches.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            std::vector<Record> matches;
            std::vector<std::wstring> names;
            matches.reserve(g_matches.size() + found.matches.size());
            names.reserve(matches.capacity());
            std::size_t next = 0;
            // Moves over the matches already on show that sort before `name`,
            // or all the rest without one.
            const auto keepBefore = [&](const std::wstring* name) {
                for (; next < g_names.size() && (!name || g_names[next] < *name); ++next) {
                    names.push_back(std::move(g_names[next]));
                    matches.push_back(std::move(g_matches[next]));
                }
            };
            for (auto& [name, record] : found.matches) {
                keepBefore(&name);
                names.push_back(std::move(name));
                matches.push_back(std::move(record));
            }
            keepBefore(nullptr);
            g_names = std::move(names);
            g_matches = std::move(matches);
        }
    } // namespace

    fs::path Directory() {
        const DWORD required = GetEnvironmentVariableW(L"APPDATA", nullptr, 0);
        if (!required) return {};
        std::wstring appData(required, L'\0');
        const DWORD length = GetEnvironmentVariableW(L"APPDATA", appData.data(), required);
        if (!length || length >= required) return {};
        appData.resize(length);
        return fs::path(appData) / L"Wolper" / L"performance" / L"matches";
    }

    void Queue(Record record, Timeline timeline) {
        std::lock_guard<std::mutex> lock(g_pendingMutex);
        g_pending.push_back({std::move(record), std::move(timeline)});
        g_hasPending.store(true, std::memory_order_release);
    }

    void SavePending() {
        if (!g_hasPending.load(std::memory_order_acquire)) return;
        std::vector<Pending> pending;
        {
            std::lock_guard<std::mutex> lock(g_pendingMutex);
            pending.swap(g_pending);
            g_hasPending.store(false, std::memory_order_release);
        }
        bool saved = false;
        for (const Pending& match : pending) {
            if (Save(match)) saved = true;
        }
        if (saved) g_savedGeneration.fetch_add(1, std::memory_order_release);
    }

    const std::vector<Record>& Matches() {
        const std::uint64_t generation = g_savedGeneration.load(std::memory_order_acquire);
        if (!g_scanned || g_scannedGeneration != generation) {
            g_scanned = true;
            g_scannedGeneration = generation;
            g_loading = true;
            g_unreadable = 0;
            g_reader.Scan(g_names);
        }
        TakeFound();
        return g_matches;
    }

    bool Loading() {
        return g_loading;
    }

    std::size_t Unreadable() {
        return g_unreadable;
    }

    void Reload() {
        g_scanned = false;
    }

    bool Delete(const Record& record) {
        if (record.file.empty()) return false;
        const fs::path summary = record.file;
        std::error_code error;
        // The summary goes first, since a match without one is not listed.
        fs::remove(summary, error);
        if (error) return false;
        fs::remove(TimelinePath(summary), error);
        const std::wstring name = summary.filename().native();
        const auto at = std::lower_bound(g_names.begin(), g_names.end(), name);
        if (at != g_names.end() && *at == name) {
            g_matches.erase(g_matches.begin() + (at - g_names.begin()));
            g_names.erase(at);
        }
        return true;
    }

    SavedData::Amount Saved() {
        const std::vector<fs::path> files = SavedFiles();
        const auto matches = std::count_if(files.begin(), files.end(), [](const fs::path& file) { return file.extension() == L".json" && !file.filename().native().ends_with(kTimelineSuffix); });
        return {static_cast<std::size_t>(matches), SavedData::SizeOf(files)};
    }

    std::size_t DeleteAll() {
        const std::size_t left = SavedData::Delete(SavedFiles());
        g_savedGeneration.fetch_add(1, std::memory_order_release);
        return left;
    }

    bool LoadTimeline(const Record& record, Timeline& timeline) {
        if (record.file.empty()) return false;
        try {
            std::string text;
            if (ReadFile(TimelinePath(record.file), kMaximumTimelineSize, text)) {
                const Json root = Json::parse(text, nullptr, false);
                return ReadTimeline(root, root, timeline);
            }
            // Matches saved before the timeline had its own file carry it
            // inside the summary.
            if (!ReadFile(record.file, kMaximumTimelineSize, text)) return false;
            const Json root = Json::parse(text, nullptr, false);
            if (!root.is_object()) return false;
            const auto embedded = root.find("timeline");
            return embedded != root.end() && ReadTimeline(*embedded, root, timeline);
        } catch (...) {
            return false;
        }
    }
} // namespace MatchHistory
