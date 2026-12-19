#include "ServerLookups.h"

#include <atomic>
#include <cstddef>
#include <windows.h>

#include "src/Hooks/DetourTransaction.h"
#include "src/Platform/ModuleScanner.h"

namespace {
    using ServerLookups::Status;

    // A tick (0x140DA7450) counts a timer at +0x38 down while +0x34 is set and,
    // when it runs out, runs Service Discovery (0x140D7C960) and adds 30
    // seconds. Service Discovery fetches the server list over HTTPS on the
    // game thread: in the lobby each one froze the game for 430 to 480 ms.
    // The game still looks the servers up when it starts and at login.
    constexpr char kTickPattern[] = "48 89 5C 24 08 57 48 83 EC 30 48 8B 3D ? ? ? ? 0F 29 74 24 20 48 8B D9 0F 28 F1 48 85 FF 74 ? 48 8B 8F A4 08 00 00 E8 ? ? ? ? 48 83 BF A4 08 00 00 00 74 ? 48 85 C0 74 ? 48 8B 0D ? ? ? ? 48 85 C9 74 ? 48 8B 01 FF 50 10 83 7B 34 00 74 ? F3 0F 10 4B 38";
    constexpr std::size_t kCountdownOffset = 0x38;
    constexpr float kGameIntervalSeconds = 30.f;
    constexpr float kIntervalSeconds = 600.f;
    // Floor held during matches so a countdown cannot reach zero mid-game.
    constexpr float kMatchHoldSeconds = 60.f;

    using TickFunction = void (*)(void*, float);

    TickFunction g_originalTick = nullptr;
    std::atomic<bool> g_enabled{false};
    std::atomic<bool> g_inMatch{false};
    std::atomic<Status> g_status{Status::Off};
    // Game thread.
    bool g_hookAttempted = false;
    bool g_hooked = false;
    bool g_stretched = false;

    void HookedTick(void* lookups, const float deltaSeconds) {
        float& countdown = *reinterpret_cast<float*>(static_cast<std::byte*>(lookups) + kCountdownOffset);
        const bool enabled = g_enabled.load(std::memory_order_relaxed);
        if (enabled) {
            // Defer lookups completely during active matches, and stretch an
            // existing short countdown immediately instead of waiting for one
            // 450 ms freeze before applying the longer interval.
            if (g_inMatch.load(std::memory_order_relaxed)) {
                if (countdown < kMatchHoldSeconds) countdown = kIntervalSeconds;
            } else if (!g_stretched) {
                g_stretched = true;
                if (countdown < kIntervalSeconds) countdown = kIntervalSeconds;
            }
        } else {
            g_stretched = false;
        }
        const float before = countdown;
        g_originalTick(lookups, deltaSeconds);
        if (!enabled) {
            if (countdown > kGameIntervalSeconds) countdown = kGameIntervalSeconds;
            return;
        }
        // Only a lookup moves the countdown up.
        if (countdown > before) countdown = kIntervalSeconds;
    }
} // namespace

namespace ServerLookups {
    void Update(const bool enabled, const bool inMatch) {
        if (enabled && !g_hookAttempted) {
            g_hookAttempted = true;
            g_originalTick = reinterpret_cast<TickFunction>(ModuleScanner::FindPattern(kTickPattern, L"Paladins.exe"));
            if (g_originalTick) {
                DetourTransaction transaction("Performance server lookups", DetourTransaction::Threads::All);
                transaction.Attach(&g_originalTick, HookedTick);
                g_hooked = transaction.Commit();
            }
        }
        g_inMatch.store(inMatch, std::memory_order_relaxed);
        g_enabled.store(enabled && g_hooked, std::memory_order_relaxed);
        g_status.store(!enabled ? Status::Off : g_hooked ? Status::Active : Status::Unsupported, std::memory_order_relaxed);
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_relaxed);
    }
} // namespace ServerLookups
