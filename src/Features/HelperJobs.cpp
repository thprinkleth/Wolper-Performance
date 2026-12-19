#include "HelperJobs.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <windows.h>

#include "src/Platform/ModuleScanner.h"

namespace {
    using HelperJobs::Status;

    // The engine hands skeletal mesh and particle updates to its helper
    // threads through two managers of 32 jobs each (globals 0x143999b3c and
    // 0x143998ec0). Every mesh or effect it adds goes to the next job,
    // round-robin, so below 32 of them each gets a job of its own; in a live
    // match each hand-off started 12 to 14 jobs of one item. Starting, waking,
    // and waiting for each job takes the game thread several kernel calls: 9%
    // of the game thread in a match capture, about as much as the work it
    // handed off. Narrowing the round-robin mask from 31 to 3 makes every
    // hand-off fill at most four jobs, which the helper threads still run in
    // parallel. A job runs its items one after another, which the engine
    // already does whenever more than 32 are added.
    //
    // UWorld::Tick resets both counters between hand-offs, and a counter left
    // above 3 when the mask changes only picks one valid job before it wraps.
    // Each patch changes one byte, so a thread running the code sees either
    // mask.
    //
    //   movsxd rcx, [counter]  lea eax, [rcx+1]  and eax, 8000001Fh  ...
    constexpr std::array kSitePatterns = {
        // Actor component updates, two lists (manager 2).
        "48 63 0D ? ? ? ? 8D 41 01 25 1F 00 00 80 7D 07 FF C8 83 C8 E0 FF C0 89 05 ? ? ? ? 48 8B F9 48 6B FF 58 4A 63 74 2F 1C",
        "48 63 0D ? ? ? ? 8D 41 01 25 1F 00 00 80 7D 07 FF C8 83 C8 E0 FF C0 89 05 ? ? ? ? 48 8B F9 48 6B FF 58 4A 63 74 2F 2C",
        "48 63 0D ? ? ? ? 8D 41 01 25 1F 00 00 80 7D 07 FF C8 83 C8 E0 FF C0 48 6B C9 58 89 05 ? ? ? ? 48 8D 05",
        // Skeletal meshes (manager 1, counter at +0xA00).
        "48 63 8F 00 0A 00 00 8D 41 01 25 1F 00 00 80 7D 07 FF C8 83 C8 E0 FF C0 48 8D 0C 89 89 87 00 0A 00 00",
        // Particle systems (manager 1).
        "48 63 0D ? ? ? ? 8D 41 01 25 1F 00 00 80 7D 07 FF C8 83 C8 E0 FF C0 89 05 ? ? ? ? 48 8D 3C 89 48 C1 E7 04",
    };
    constexpr std::size_t kCounterLoadSize = 7;
    constexpr std::size_t kMaskOffset = 11;
    constexpr BYTE kEngineMask = 0x1F;
    constexpr BYTE kFewerJobsMask = 0x03;

    // Game thread.
    bool g_lookupDone = false;
    std::array<BYTE*, kSitePatterns.size()> g_masks{};
    bool g_found = false;
    bool g_patched = false;
    std::atomic<Status> g_status{Status::Off};

    const void* CounterOf(const BYTE* site) {
        return site + kCounterLoadSize + *reinterpret_cast<const std::int32_t*>(site + 3);
    }

    // Every site must be there, and the first three must share manager 2's
    // counter.
    bool Lookup() {
        std::array<BYTE*, kSitePatterns.size()> sites{};
        for (std::size_t i = 0; i < sites.size(); ++i) {
            sites[i] = ModuleScanner::FindPattern(kSitePatterns[i], L"Paladins.exe");
            if (!sites[i] || sites[i][kMaskOffset] != kEngineMask) return false;
        }
        if (CounterOf(sites[1]) != CounterOf(sites[0]) || CounterOf(sites[2]) != CounterOf(sites[0])) return false;
        for (std::size_t i = 0; i < sites.size(); ++i)
            g_masks[i] = sites[i] + kMaskOffset;
        return true;
    }

    bool WriteMasks(const BYTE mask) {
        for (BYTE* at : g_masks) {
            DWORD protection = 0;
            if (!VirtualProtect(at, 1, PAGE_EXECUTE_READWRITE, &protection)) return false;
            *reinterpret_cast<volatile BYTE*>(at) = mask;
            VirtualProtect(at, 1, protection, &protection);
            FlushInstructionCache(GetCurrentProcess(), at, 1);
        }
        return true;
    }
} // namespace

namespace HelperJobs {
    void Update(const bool enabled) {
        if (enabled && !g_lookupDone) {
            g_lookupDone = true;
            g_found = Lookup();
        }
        if (enabled && !g_found) {
            g_status.store(Status::Unsupported, std::memory_order_relaxed);
            return;
        }
        if (enabled != g_patched && g_found && WriteMasks(enabled ? kFewerJobsMask : kEngineMask)) g_patched = enabled;
        g_status.store(g_patched ? Status::Active : Status::Off, std::memory_order_relaxed);
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_relaxed);
    }
} // namespace HelperJobs
