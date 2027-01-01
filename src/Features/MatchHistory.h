#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "src/Overlay/SavedData.h"
#include "src/PerformanceState.h"

// Every finished match is kept as two JSON files: a small summary that the
// History view's graph compares across matches, and the match's timeline,
// read only for the match on show. Every function reports failure instead
// of throwing.
namespace MatchHistory {
    // Length of the stretches of a match that the timeline averages over.
    inline constexpr double TimelineBucketSeconds = 0.1;

    enum class EventKind : int {
        // A frame slower than 33 ms; the value is its length in ms.
        Hitch = 0,
        // The game came back to the foreground; the value is the seconds it
        // spent in the background.
        Background = 1,
        BoostChange = 2,
        Respawn = 3,
        // Another player died. The value is 0 when you killed them, 1 when an
        // enemy died otherwise, and 2 when an ally died.
        Kill = 4,
        // You died.
        Death = 5,
    };

    struct Event {
        // Seconds into the match on the timeline's clock.
        float seconds = 0.0f;
        EventKind kind = EventKind::Hitch;
        float value = 0.0f;
        // Who was involved, for kills and deaths.
        std::string detail;
        // The champion who died, or who killed you. Empty in matches saved
        // without it.
        std::string champion;
    };

    struct Timeline {
        // Length of each stretch.
        double seconds = TimelineBucketSeconds;
        // Average FPS and slowest frame of each stretch.
        std::vector<float> fps;
        std::vector<float> worstMs;
        // In time order.
        std::vector<Event> events;
    };

    // What the game thread was doing while a frame ran long.
    enum class SlowKind : int {
        Working = 0,
        // Inside a Windows input or window call.
        WindowsInput = 1,
        Waiting = 2,
        Files = 3,
        // Asking Windows for memory or giving it back.
        WindowsMemory = 4,
        // The game's own memory clean-up.
        CleanUp = 5,
    };

    struct SlowCause {
        SlowKind kind = SlowKind::Working;
        // File name of the module the time belongs to; empty for the game.
        std::string module;
        int frames = 0;
        // Time beyond a usual frame.
        double ms = 0.0;
    };

    // One place in the code that slow frames were seen at.
    struct SlowSite {
        std::string leaf;
        // The nearest callers outside Windows, innermost first.
        std::vector<std::string> callers;
        int samples = 0;
        double ms = 0.0;
    };

    struct SlowFrames {
        int count = 0;
        // Time beyond a usual frame, over all of them.
        double lostMs = 0.0;
        double usualMs = 0.0;
        // The longest of them and what most of it went to; `ms` is its whole
        // length, zero in matches saved without it.
        SlowCause worst;
        // Largest first.
        std::vector<SlowCause> causes;
        // Largest first. Saved for analysis and not read back.
        std::vector<SlowSite> sites;
    };

    struct Record {
        // UTC Unix seconds.
        std::int64_t finishedAt = 0;
        std::string map;
        std::string champion;
        // The game ended the match; false when the player left it early.
        bool completed = false;
        // Seconds with sampled frames, which excludes time in the background.
        double seconds = 0.0;
        // The game's match clock at the end.
        int matchSeconds = 0;
        std::uint64_t frames = 0;
        // Periodic foreground samples, independent of the FPS statistics.
        std::uint64_t pinnedSamples = 0;
        std::uint64_t foregroundSamples = 0;
        double averageFps = 0.0;
        // The highest FPS reading the overlay showed; zero in matches saved
        // before it was recorded.
        double highestFps = 0.0;
        double onePercentLow = 0.0;
        double pointOnePercentLow = 0.0;
        double worstFrameMs = 0.0;
        double stabilityPercent = 0.0;
        // The target the stability was measured against.
        int targetFps = 0;
        int hitch33Count = 0;
        int hitch50Count = 0;
        int hitch100Count = 0;
        double averagePingMs = 0.0;
        double pingJitterMs = 0.0;
        int p95PingMs = 0;
        int maxPingMs = 0;
        double peakMemoryMb = 0.0;
        double peakVramMb = 0.0;
        PerformanceProduct::BoostProfile boostProfile = PerformanceProduct::BoostProfile::Off;
        PerformanceProduct::BoostSettings boost;
        // The Boost options changed while the match ran.
        bool boostChanged = false;
        // Empty in matches saved without it.
        SlowFrames slowFrames;
        // The summary file this record was read from; empty before it is saved.
        std::filesystem::path file;
    };

    std::filesystem::path Directory();

    // Any thread. Hands a finished match to SavePending.
    void Queue(Record record, Timeline timeline);
    // Game thread. Writes every queued match to its files.
    void SavePending();

    // Render thread. The saved matches, oldest first. A background thread
    // reads the files newest first, and each call adds the ones read since
    // the last; Loading reports whether it is still reading, and Unreadable
    // counts the files that could not be read.
    const std::vector<Record>& Matches();
    bool Loading();
    std::size_t Unreadable();
    // Reads the folder again on the next call to Matches.
    void Reload();
    // Render thread. Deletes a saved match's files and removes it from
    // Matches, which invalidates references into it.
    bool Delete(const Record& record);
    // Any thread. Both wait for the disk: how many matches are saved and what
    // they take there, and deleting all of them, which returns how many files
    // are left.
    SavedData::Amount Saved();
    std::size_t DeleteAll();
    // Render thread. Reads a saved match's timeline from its file.
    bool LoadTimeline(const Record& record, Timeline& timeline);
} // namespace MatchHistory
