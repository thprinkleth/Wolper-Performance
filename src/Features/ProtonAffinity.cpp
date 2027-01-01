#include "ProtonAffinity.h"

#include <atomic>
#include <vector>
#include <windows.h>

#include "Proton.h"

namespace {
    using ProtonAffinity::Status;

    static_assert(sizeof(DWORD_PTR) == 8, "64-bit affinity mask required");

    // Keep the original mask for each thread. Do not change the process
    // mask, Wine's CPU sets or the placement of DXVK workers and other apps.
    struct ThreadPin {
        HANDLE handle = nullptr;
        DWORD_PTR previous = 0;
        DWORD_PTR requested = 0;

        ThreadPin() = default;
        ThreadPin(const ThreadPin&) = delete;
        ThreadPin& operator=(const ThreadPin&) = delete;

        void Reset() {
            if (handle) CloseHandle(handle);
            handle = nullptr;
            previous = 0;
            requested = 0;
        }

        bool Apply(const DWORD id, const DWORD_PTR mask) {
            Reset();
            handle = OpenThread(THREAD_QUERY_INFORMATION | THREAD_SET_INFORMATION | SYNCHRONIZE, FALSE, id);
            if (!handle || GetProcessIdOfThread(handle) != GetCurrentProcessId()) {
                Reset();
                return false;
            }
            GROUP_AFFINITY current{};
            if (!GetThreadGroupAffinity(handle, &current) || current.Group != 0 || !(current.Mask & mask)) {
                Reset();
                return false;
            }
            requested = mask;
            previous = SetThreadAffinityMask(handle, mask);
            if (!previous) {
                Reset();
                return false;
            }
            if (!GetThreadGroupAffinity(handle, &current) || current.Mask != mask) {
                if (previous != mask) SetThreadAffinityMask(handle, previous);
                Reset();
                return false;
            }
            return true;
        }

        bool Restore() {
            if (!handle) return true;
            bool restored = true;
            if (previous && previous != requested && WaitForSingleObject(handle, 0) != WAIT_OBJECT_0) {
                // A newer placement chosen by the game or user takes precedence.
                GROUP_AFFINITY current{};
                if (!GetThreadGroupAffinity(handle, &current) || current.Mask == requested) {
                    restored = SetThreadAffinityMask(handle, previous) != 0;
                }
            }
            Reset();
            return restored;
        }
    };

    ThreadPin g_game;
    ThreadPin g_render;
    DWORD g_gameId = 0;
    DWORD g_renderId = 0;
    std::atomic<DWORD> g_presentId{0};
    std::atomic<Status> g_status{Status::Off};

    bool SeparateCores(const DWORD_PTR pair) {
        DWORD_PTR allowed = 0;
        DWORD_PTR system = 0;
        if (GetActiveProcessorGroupCount() != 1 || !GetProcessAffinityMask(GetCurrentProcess(), &allowed, &system) || (pair & allowed) != pair) return false;
        DWORD size = 0;
        if (GetLogicalProcessorInformation(nullptr, &size) || GetLastError() != ERROR_INSUFFICIENT_BUFFER) return false;
        if (!size || size % sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION)) return false;
        std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION> entries(size / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION));
        if (!GetLogicalProcessorInformation(entries.data(), &size)) return false;
        entries.resize(size / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION));
        DWORD_PTR found = 0;
        for (const auto& entry : entries) {
            if (entry.Relationship != RelationProcessorCore) continue;
            const auto part = entry.ProcessorMask & pair;
            if (part == pair) return false;
            found |= part;
        }
        return found == pair;
    }

    bool RestorePair() {
        const bool game = g_game.Restore();
        const bool render = g_render.Restore();
        return game && render;
    }

    Status BindPair(const Proton::Launch& launch) {
        if (!RestorePair()) return Status::RestoreFailed;
        if (!g_gameId) return Status::Off;
        if (!g_renderId) return Status::Waiting;
        if (g_gameId == g_renderId || launch.gameCpu < 0 || launch.gameCpu >= 64 || launch.renderCpu < 0 || launch.renderCpu >= 64) return Status::Unavailable;
        const DWORD_PTR game = DWORD_PTR{1} << launch.gameCpu;
        const DWORD_PTR render = DWORD_PTR{1} << launch.renderCpu;
        if (!SeparateCores(game | render)) return Status::Unavailable;
        if (g_game.Apply(g_gameId, game) && g_render.Apply(g_renderId, render)) return Status::Active;
        return RestorePair() ? Status::Unavailable : Status::RestoreFailed;
    }
} // namespace

namespace ProtonAffinity {
    void Update(const bool enabled) {
        if (!enabled && !g_gameId) return;
        const auto& launch = Proton::Settings();
        const bool want = enabled && launch.active && launch.gameCpu >= 0 && launch.renderCpu >= 0;
        const DWORD game = want ? GetCurrentThreadId() : 0;
        const DWORD render = want && g_gameId ? g_presentId.load(std::memory_order_relaxed) : 0;
        if (game == g_gameId && render == g_renderId) return;
        if (!g_gameId) g_presentId.store(0, std::memory_order_relaxed);
        g_gameId = game;
        g_renderId = render;
        g_status.store(BindPair(launch), std::memory_order_release);
    }

    void OnPresent() {
        const Status status = CurrentStatus();
        if (status == Status::Off || status == Status::RestoreFailed) return;
        const DWORD current = GetCurrentThreadId();
        if (current != g_presentId.load(std::memory_order_relaxed)) g_presentId.store(current, std::memory_order_relaxed);
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_acquire);
    }
} // namespace ProtonAffinity
