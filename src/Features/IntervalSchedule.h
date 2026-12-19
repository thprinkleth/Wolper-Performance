#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <windows.h>

// Runs per-actor updates less often than frames. Time is cut into intervals
// that start at a different moment for each actor, and an actor updates on
// the first frame of each of its intervals, which spreads the actors over the
// frames instead of updating them all on the same one.
namespace IntervalSchedule {
    // The clock the frame time is read from, in seconds.
    inline double Seconds() {
        static const double perTick = [] {
            LARGE_INTEGER frequency;
            QueryPerformanceFrequency(&frequency);
            return 1.0 / static_cast<double>(frequency.QuadPart);
        }();
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        return static_cast<double>(now.QuadPart) * perTick;
    }

    // Where in an interval the actor's own intervals start, from zero to one.
    inline double IntervalStart(const void* actor) {
        const std::uint64_t hash = (reinterpret_cast<std::uintptr_t>(actor) >> 4) * 0x9E3779B97F4A7C15ull;
        return static_cast<double>(hash >> 40) / static_cast<double>(1 << 24);
    }

    // Whether the actor last updated in the interval the current frame is in.
    // An actor that has waited a whole interval never has, so a frame time
    // that stands still cannot hold an update back.
    inline bool UpdatedThisInterval(const void* actor, const double frameSeconds, const double interval, const double sinceUpdate) {
        const double now = frameSeconds / interval + IntervalStart(actor);
        return std::floor(now) == std::floor(now - sinceUpdate / interval);
    }

    // Spreads updates of things the limiter keeps no record of: each updates
    // on the first frame of each of its intervals, about one interval after
    // its last update, and is handed that much time.
    class Skipper {
    public:
        // Game thread, once per frame. Zero lets every update through; things
        // out of sight use the longer of the two intervals.
        void BeginFrame(const float interval, const float unseenInterval) {
            const double now = Seconds();
            step_.store(now - frameSeconds_.exchange(now, std::memory_order_relaxed), std::memory_order_relaxed);
            interval_.store(interval, std::memory_order_relaxed);
            unseenInterval_.store((std::max)(interval, unseenInterval), std::memory_order_relaxed);
        }

        // Whether to skip the item's update this frame. An update that runs
        // gets the time since the last one in delta; one that comes into
        // sight between two updates gets only its new interval's share.
        // Any thread.
        bool Skip(const void* item, float& delta, const bool seen) const {
            const float interval = (seen ? interval_ : unseenInterval_).load(std::memory_order_relaxed);
            const double step = step_.load(std::memory_order_relaxed);
            if (interval <= 0.f || delta <= 0.f || step <= 0.0) return false;
            if (UpdatedThisInterval(item, frameSeconds_.load(std::memory_order_relaxed), interval, step)) return true;
            delta *= static_cast<float>(std::clamp(interval / step, 1.0, kMaximumCatchUp));
            return false;
        }

        // Whether to skip an update that carries no time, such as handing
        // over a position. Any thread.
        bool Skip(const void* item) const {
            const float interval = interval_.load(std::memory_order_relaxed);
            const double step = step_.load(std::memory_order_relaxed);
            return interval > 0.f && step > 0.0 && UpdatedThisInterval(item, frameSeconds_.load(std::memory_order_relaxed), interval, step);
        }

    private:
        // A frame time that stalls must not make up for more than this many
        // frames at once.
        static constexpr double kMaximumCatchUp = 64.0;
        std::atomic<float> interval_{0.f};
        std::atomic<float> unseenInterval_{0.f};
        std::atomic<double> frameSeconds_{0.0};
        // Wall-clock length of the last frame.
        std::atomic<double> step_{0.0};
    };
} // namespace IntervalSchedule
