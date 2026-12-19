#include "HudRefreshLimiter.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <windows.h>

#include "SDK.hpp"
#include "src/Game/GameContext.h"
#include "src/Platform/ModuleScanner.h"

namespace {
    using HudRefreshLimiter::Status;

    // UUIGameMoviePlayer::Tick pushes HUD data into the Scaleform movie every
    // frame through ActionScript invokes (health, timers, team names). Skipped
    // frames add their delta time to the next run, so HUD timers keep wall-clock
    // time. Only the local HUD's movie is limited.
    constexpr int kTickSlot = 120;
    using MovieTick = void (*)(void*, float);

    // The GFx engine then advances the movie every frame (FGFxEngine::Tick,
    // 0x140c3b0b0), which runs its timeline and ActionScript: 2.3% of the game
    // thread in a match capture. Paladins draws its whole interface with this
    // one movie. In a match, LimitedAdvance lets it advance on frames where
    // the HUD tick ran, or after two intervals without one, with the time of
    // the frames it skipped. The pattern is the engine's call, which confirms
    // where the movie keeps its view and the view's Advance slot.
    constexpr char kAdvanceCallPattern[] = "48 8B 4B 3C 45 33 C9 F2 0F 5A F6 48 8B 01 45 8D 41 02 0F 28 CE FF 90 C0 00 00 00";
    constexpr std::size_t kViewOffset = 0x3C;
    constexpr int kAdvanceSlot = 0xC0 / sizeof(void*);
    static_assert(offsetof(UGFxMoviePlayer, pMovie) == 0x60);
    using MovieAdvance = float (*)(void* view, float delta, unsigned catchUpFrames, bool capture);

    void** g_vtable = nullptr;
    MovieTick g_originalTick = nullptr;
    bool g_limiting = false;
    std::atomic<void*> g_limitedMovie{nullptr};
    std::atomic<Status> g_status{Status::Off};
    LONGLONG g_intervalTicks = 0;
    LONGLONG g_nextTick = 0;
    float g_pendingDelta = 0.f;

    // Game thread.
    bool g_advanceLookupDone = false;
    bool g_advanceCallFound = false;
    void** g_viewVtable = nullptr;
    MovieAdvance g_originalAdvance = nullptr;
    bool g_pacingAdvance = false;
    // The limited movie's view while its advance is paced, else null.
    void* g_pacedView = nullptr;
    bool g_hudTicked = false;
    LONGLONG g_lastAdvance = 0;
    float g_skippedAdvanceTime = 0.f;

    LONGLONG Ticks() {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        return now.QuadPart;
    }

    LONGLONG TicksPerSecond() {
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        return frequency.QuadPart;
    }

    void LimitedTick(void* movie, const float delta) {
        if (movie != g_limitedMovie.load(std::memory_order_relaxed)) return g_originalTick(movie, delta);
        g_pendingDelta += delta;
        const LONGLONG now = Ticks();
        if (now < g_nextTick) return;
        g_nextTick = now + g_intervalTicks;
        const float pending = g_pendingDelta;
        g_pendingDelta = 0.f;
        g_hudTicked = true;
        g_originalTick(movie, pending);
    }

    float LimitedAdvance(void* view, const float delta, const unsigned catchUpFrames, const bool capture) {
        if (view != g_pacedView) return g_originalAdvance(view, delta, catchUpFrames, capture);
        g_skippedAdvanceTime += delta;
        const LONGLONG now = Ticks();
        if (!g_hudTicked && now - g_lastAdvance < 2 * g_intervalTicks) return 0.f;
        g_hudTicked = false;
        g_lastAdvance = now;
        const float elapsed = g_skippedAdvanceTime;
        g_skippedAdvanceTime = 0.f;
        return g_originalAdvance(view, elapsed, catchUpFrames, capture);
    }

    // The tick names the "health" HUD variable; any other slot content means a
    // different game build, so nothing is patched.
    bool ReferencesHealthVariable(const BYTE* function) {
        static constexpr wchar_t kHealth[] = L"health";
        const auto* base = reinterpret_cast<const BYTE*>(GetModuleHandleW(L"Paladins.exe"));
        if (!base) return false;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
        const BYTE* end = base + nt->OptionalHeader.SizeOfImage;
        if (function < base || function + 0x800 > end) return false;
        // lea reg, [rip+target]
        for (const BYTE* at = function; at < function + 0x800; ++at) {
            if (at[0] != 0x48 || at[1] != 0x8D || (at[2] & 0xC7) != 0x05) continue;
            const BYTE* target = at + 7 + *reinterpret_cast<const std::int32_t*>(at + 3);
            if (target >= base && target + sizeof(kHealth) <= end && std::memcmp(target, kHealth, sizeof(kHealth)) == 0) return true;
        }
        return false;
    }

    UUIGameMoviePlayer* LocalHudMovie() {
        auto* hud = GameContext::LocalHud;
        if (!hud || !hud->IsA(ATgClientHUD::StaticClass())) return nullptr;
        return static_cast<ATgClientHUD*>(hud)->m_pMovie;
    }

    // Replay playback makes the demo spectator the local controller. Paced,
    // the followed player's HUD and item bars flicker, so replays run unpaced.
    bool IsWatchingReplay() {
        const APlayerController* controller = GameContext::LocalController;
        return controller && controller->IsA(ATgDemoRecSpectator::StaticClass());
    }

    // The Scaleform view the GFx engine advances for the movie, or null.
    void* ViewOf(UUIGameMoviePlayer* movie) {
        if (!movie) return nullptr;
        const auto* gfxMovie = *reinterpret_cast<const BYTE* const*>(&movie->pMovie);
        return gfxMovie ? *reinterpret_cast<void* const*>(gfxMovie + kViewOffset) : nullptr;
    }

    bool CaptureTick(void* movie) {
        void** vtable = *static_cast<void***>(movie);
        if (!ReferencesHealthVariable(static_cast<const BYTE*>(vtable[kTickSlot]))) return false;
        g_vtable = vtable;
        g_originalTick = reinterpret_cast<MovieTick>(vtable[kTickSlot]);
        return true;
    }

    // Every movie shares the view class, so its table is captured once.
    bool CaptureAdvance(void* view) {
        if (!g_advanceLookupDone) {
            g_advanceLookupDone = true;
            g_advanceCallFound = ModuleScanner::FindPattern(kAdvanceCallPattern, L"Paladins.exe") != nullptr;
        }
        if (!g_advanceCallFound) return false;
        void** vtable = *static_cast<void***>(view);
        if (g_viewVtable) return vtable == g_viewVtable;
        g_viewVtable = vtable;
        g_originalAdvance = reinterpret_cast<MovieAdvance>(vtable[kAdvanceSlot]);
        return true;
    }

    bool WriteSlot(void** slot, void* function) {
        DWORD protection = 0;
        if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &protection)) return false;
        InterlockedExchangePointer(slot, function);
        VirtualProtect(slot, sizeof(void*), protection, &protection);
        return true;
    }

    void PaceAdvance(void* view) {
        const bool pace = view && CaptureAdvance(view);
        if (pace != g_pacingAdvance && WriteSlot(&g_viewVtable[kAdvanceSlot], pace ? reinterpret_cast<void*>(LimitedAdvance) : reinterpret_cast<void*>(g_originalAdvance))) g_pacingAdvance = pace;
        void* const pacedView = g_pacingAdvance ? view : nullptr;
        if (pacedView != g_pacedView) {
            g_pacedView = pacedView;
            g_hudTicked = false;
            g_lastAdvance = Ticks();
            g_skippedAdvanceTime = 0.f;
        }
    }
} // namespace

namespace HudRefreshLimiter {
    void Update(const float updatesPerSecond, const bool inMatch) {
        const bool requested = updatesPerSecond > 0.f;
        const bool limit = requested && !IsWatchingReplay();
        UUIGameMoviePlayer* movie = LocalHudMovie();
        g_limitedMovie.store(movie, std::memory_order_relaxed);
        if (limit && !g_vtable && movie && !CaptureTick(movie)) {
            g_status.store(Status::Unsupported, std::memory_order_relaxed);
            return;
        }
        if (!g_vtable) {
            g_status.store(requested ? Status::Waiting : Status::Off, std::memory_order_relaxed);
            return;
        }
        static const LONGLONG ticksPerSecond = TicksPerSecond();
        g_intervalTicks = limit ? static_cast<LONGLONG>(static_cast<double>(ticksPerSecond) / updatesPerSecond) : 0;
        if (limit != g_limiting && WriteSlot(&g_vtable[kTickSlot], limit ? reinterpret_cast<void*>(LimitedTick) : reinterpret_cast<void*>(g_originalTick))) g_limiting = limit;
        PaceAdvance(g_limiting && inMatch ? ViewOf(movie) : nullptr);
        g_status.store(g_limiting ? Status::Active : requested ? Status::Waiting : Status::Off, std::memory_order_relaxed);
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_relaxed);
    }
} // namespace HudRefreshLimiter
