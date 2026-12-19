#include "UsageChecks.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "src/Hooks/DetourTransaction.h"

namespace {
    using UsageChecks::Status;
    using Clock = std::chrono::steady_clock;
    using QueryValue = LSTATUS(WINAPI*)(HKEY, LPCWSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);

    // Every 20 seconds FEngineLoop::Tick runs the game's performance
    // telemetry (0x140D66700), which reads the Process and Processor counter
    // objects through RegQueryValueExW(HKEY_PERFORMANCE_DATA). Windows gathers
    // them for every process on the system, and a match capture showed the
    // game thread held for about 7 ms each time. A worker reads the same
    // objects a few seconds before the game's next check, and the game gets a
    // copy of the latest result. The game turns two consecutive reads into
    // usage, and each read carries its own timestamps, so a copy taken a few
    // seconds earlier still gives a correct average.
    constexpr auto kRefreshAfterCheck = std::chrono::seconds(15);
    // An older copy is read again on the caller's thread, as without the hook.
    constexpr auto kMaximumAge = std::chrono::seconds(20);
    constexpr std::size_t kFirstBufferSize = 256 * 1024;
    constexpr std::size_t kMaximumBufferSize = 64 * 1024 * 1024;

    QueryValue g_originalQuery = ::RegQueryValueExW;
    std::atomic<bool> g_enabled{false};
    std::atomic<Status> g_status{Status::Off};
    // Game thread.
    bool g_hookAttempted = false;
    bool g_hooked = false;

    struct Reading {
        std::wstring name;
        std::vector<BYTE> data;
        DWORD type = REG_NONE;
        Clock::time_point takenAt;
    };

    // Reads a counter object the way the game does, growing the buffer until
    // the data fits.
    std::optional<Reading> Read(const std::wstring& name, const std::size_t sizeHint) {
        std::vector<BYTE> buffer(std::max(sizeHint, kFirstBufferSize));
        while (buffer.size() <= kMaximumBufferSize) {
            DWORD size = static_cast<DWORD>(buffer.size());
            DWORD type = REG_NONE;
            const LSTATUS result = g_originalQuery(HKEY_PERFORMANCE_DATA, name.c_str(), nullptr, &type, buffer.data(), &size);
            if (result == ERROR_SUCCESS) {
                buffer.resize(size);
                return Reading{name, std::move(buffer), type, Clock::now()};
            }
            if (result != ERROR_MORE_DATA) return std::nullopt;
            buffer.resize(buffer.size() * 2);
        }
        return std::nullopt;
    }

    class Readings {
    public:
        // Answers a query from the latest reading, as RegQueryValueExW would,
        // and schedules the next reading ahead of the game's next check.
        LSTATUS Serve(const wchar_t* name, const LPDWORD type, const LPBYTE data, const LPDWORD size) {
            std::unique_lock lock(mutex_);
            Reading* reading = Find(name);
            if (!reading || Clock::now() - reading->takenAt > kMaximumAge) {
                const std::size_t sizeHint = reading ? reading->data.size() : 0;
                lock.unlock();
                std::optional<Reading> fresh = Read(name, sizeHint);
                if (!fresh) return g_originalQuery(HKEY_PERFORMANCE_DATA, name, nullptr, type, data, size);
                lock.lock();
                reading = Store(std::move(*fresh));
            }

            const DWORD needed = static_cast<DWORD>(reading->data.size());
            LSTATUS result = ERROR_SUCCESS;
            if (data && *size < needed) {
                result = ERROR_MORE_DATA;
            } else if (data) {
                std::memcpy(data, reading->data.data(), needed);
            }
            // The game grows its buffer from the returned size.
            *size = needed;
            if (type) *type = reading->type;
            if (!refreshAt_) refreshAt_ = Clock::now() + kRefreshAfterCheck;
            if (!thread_.joinable()) thread_ = std::jthread([this](const std::stop_token stop) { Run(stop); });
            lock.unlock();
            wake_.notify_all();
            return result;
        }

    private:
        Reading* Find(const wchar_t* name) {
            const auto found = std::find_if(readings_.begin(), readings_.end(), [name](const Reading& reading) { return reading.name == name; });
            return found != readings_.end() ? &*found : nullptr;
        }

        Reading* Store(Reading reading) {
            if (Reading* existing = Find(reading.name.c_str())) {
                *existing = std::move(reading);
                return existing;
            }
            return &readings_.emplace_back(std::move(reading));
        }

        void Run(const std::stop_token stop) {
            std::unique_lock lock(mutex_);
            while (!stop.stop_requested()) {
                wake_.wait(lock, stop, [this] { return refreshAt_.has_value(); });
                if (stop.stop_requested()) return;
                // Only this thread clears the time, so it holds while waiting.
                const Clock::time_point refreshAt = *refreshAt_;
                wake_.wait_until(lock, stop, refreshAt, [] { return false; });
                if (stop.stop_requested()) return;
                refreshAt_.reset();

                std::vector<std::pair<std::wstring, std::size_t>> due;
                for (const Reading& reading : readings_)
                    due.emplace_back(reading.name, reading.data.size());
                lock.unlock();
                for (const auto& [name, sizeHint] : due) {
                    std::optional<Reading> fresh = Read(name, sizeHint);
                    if (!fresh) continue;
                    const std::lock_guard storeLock(mutex_);
                    Store(std::move(*fresh));
                }
                lock.lock();
            }
        }

        std::mutex mutex_;
        std::condition_variable_any wake_;
        std::vector<Reading> readings_;
        std::optional<Clock::time_point> refreshAt_;
        std::jthread thread_; // Last: joins before the state above is destroyed.
    };

    Readings g_readings;

    LSTATUS WINAPI HookedQuery(const HKEY key, const LPCWSTR name, const LPDWORD reserved, const LPDWORD type, const LPBYTE data, const LPDWORD size) {
        if (key != HKEY_PERFORMANCE_DATA || !name || reserved || !size || !g_enabled.load(std::memory_order_relaxed)) return g_originalQuery(key, name, reserved, type, data, size);
        return g_readings.Serve(name, type, data, size);
    }
} // namespace

namespace UsageChecks {
    void Update(const bool enabled) {
        if (enabled && !g_hookAttempted) {
            g_hookAttempted = true;
            // Other threads are held while the function is patched, because
            // they may be running it.
            DetourTransaction transaction("Performance usage checks", DetourTransaction::Threads::All);
            transaction.Attach(&g_originalQuery, HookedQuery);
            g_hooked = transaction.Commit();
        }
        g_enabled.store(enabled && g_hooked, std::memory_order_relaxed);
        g_status.store(!enabled ? Status::Off : g_hooked ? Status::Active : Status::Unsupported, std::memory_order_relaxed);
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_relaxed);
    }
} // namespace UsageChecks
