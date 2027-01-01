#include "HudCapture.h"

#include <atomic>
#include <cstddef>
#include <cstring>
#include <intrin.h>
#include <windows.h>

#include "src/Hooks/DetourTransaction.h"
#include "FastClock.h"
#include "src/Platform/ModuleScanner.h"

#pragma intrinsic(_ReturnAddress)

namespace {
    using HudCapture::Status;

    // Every frame the UI render pass (0x140c2c8e0) captures each visible
    // Scaleform movie for the graphics thread with MovieImpl::Capture(false),
    // which takes a snapshot even when nothing on the movie changed; a match
    // capture showed 6% of the game thread there. Capture(true) returns early
    // for an unchanged movie, after a few extra frames that keep the graphics
    // thread's buffers current, and the graphics thread keeps drawing the last
    // snapshot.
    //
    // At the call site, xor edx, edx becomes mov dl, 1. Only the game thread
    // runs that code, and Update runs on it outside the render pass, so the
    // two bytes never change under a running instruction.
    constexpr char kCapturePattern[] = "48 8B 4B 3C 48 8B 01 33 D2 FF 90 C8 00 00 00";
    constexpr std::size_t kArgumentOffset = 7;
    constexpr std::size_t kCallEnd = 15;
    constexpr BYTE kEveryFrame[] = {0x33, 0xD2};
    constexpr BYTE kOnChange[] = {0xB2, 0x01};

    // In a match something on the HUD changes on nearly every frame, so
    // Capture(true) alone skips little: a capture with it on still showed 6%
    // of the game thread in snapshots at 700 FPS. LimitedCapture lets the
    // render pass take one snapshot per screen refresh; on the frames between,
    // the graphics thread draws the last one, as it does for an unchanged
    // movie, and the changes wait for the next snapshot.
    constexpr char kCaptureFunctionPattern[] = "40 55 53 57 48 8D AC 24 C0 FE FF FF 48 81 EC 40 02 00 00 48 8B 05 ? ? ? ? 48 33 C4 48 89 85 A0 00 00 00 48 8B F9 84 D2 74 ? 48 81 C1 90 43 00 00 E8";
    using MovieCapture = void (*)(void* movie, bool onChangeOnly);

    // Game thread.
    bool g_lookupDone = false;
    BYTE* g_argument = nullptr;
    bool g_patched = false;
    std::atomic<Status> g_status{Status::Off};

    bool g_rateLookupDone = false;
    MovieCapture g_originalCapture = nullptr;
    bool g_rateHooked = false;
    const void* g_passReturn = nullptr;
    // Zero while snapshots are not limited.
    LONGLONG g_snapshotInterval = 0;
    LONGLONG g_nextSnapshot = 0;
    float g_lastSnapshotRate = -1.f;
    const void* g_limitedMovie = nullptr;
    std::atomic<Status> g_rateStatus{Status::Off};

    bool WriteArgument(const BYTE (&bytes)[2]) {
        DWORD protection = 0;
        if (!VirtualProtect(g_argument, sizeof(bytes), PAGE_EXECUTE_READWRITE, &protection)) return false;
        std::memcpy(g_argument, bytes, sizeof(bytes));
        VirtualProtect(g_argument, sizeof(bytes), protection, &protection);
        FlushInstructionCache(GetCurrentProcess(), g_argument, sizeof(bytes));
        return true;
    }

    BYTE* CaptureCallSite() {
        static BYTE* const site = ModuleScanner::FindPattern(kCapturePattern, L"Paladins.exe");
        return site;
    }

    LONGLONG Ticks() {
        return FastClock::Ticks();
    }

    // Snapshots start at the first frame after each interval, so their rate
    // does not fall below the screen's while frames come faster than that.
    void LimitedCapture(void* movie, const bool onChangeOnly) {
        if (g_snapshotInterval > 0 && _ReturnAddress() == g_passReturn) {
            const LONGLONG now = Ticks();
            if (movie == g_limitedMovie && now < g_nextSnapshot) return;
            const bool late = movie != g_limitedMovie || now - g_nextSnapshot > g_snapshotInterval;
            g_limitedMovie = movie;
            g_nextSnapshot = (late ? now : g_nextSnapshot) + g_snapshotInterval;
        }
        g_originalCapture(movie, onChangeOnly);
    }

    bool HookCapture() {
        if (!g_rateLookupDone) {
            g_rateLookupDone = true;
            g_originalCapture = reinterpret_cast<MovieCapture>(ModuleScanner::FindPattern(kCaptureFunctionPattern, L"Paladins.exe"));
            if (g_originalCapture && CaptureCallSite()) {
                g_passReturn = CaptureCallSite() + kCallEnd;
                DetourTransaction transaction("Performance HUD snapshot rate", DetourTransaction::Threads::All);
                transaction.Attach(&g_originalCapture, LimitedCapture);
                g_rateHooked = transaction.Commit();
            }
        }
        return g_rateHooked;
    }

    void UpdateSnapshotRate(const float snapshotsPerSecond) {
        if (snapshotsPerSecond == g_lastSnapshotRate) [[likely]]
            return;
        g_lastSnapshotRate = snapshotsPerSecond;
        if (snapshotsPerSecond <= 0.f) {
            g_snapshotInterval = 0;
            g_rateStatus.store(Status::Off, std::memory_order_relaxed);
            return;
        }
        if (!HookCapture()) {
            g_rateStatus.store(Status::Unsupported, std::memory_order_relaxed);
            return;
        }
        g_snapshotInterval = static_cast<LONGLONG>(static_cast<double>(FastClock::Frequency()) / snapshotsPerSecond);
        g_rateStatus.store(Status::Active, std::memory_order_relaxed);
    }
} // namespace

namespace HudCapture {
    void Update(const bool enabled, const float snapshotsPerSecond) {
        UpdateSnapshotRate(snapshotsPerSecond);
        if (enabled && !g_lookupDone) {
            g_lookupDone = true;
            if (BYTE* site = CaptureCallSite()) g_argument = site + kArgumentOffset;
        }
        if (enabled && !g_argument) {
            g_status.store(Status::Unsupported, std::memory_order_relaxed);
            return;
        }
        if (enabled != g_patched && g_argument && WriteArgument(enabled ? kOnChange : kEveryFrame)) g_patched = enabled;
        g_status.store(g_patched ? Status::Active : Status::Off, std::memory_order_relaxed);
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_relaxed);
    }

    Status SnapshotRateStatus() {
        return g_rateStatus.load(std::memory_order_relaxed);
    }
} // namespace HudCapture
