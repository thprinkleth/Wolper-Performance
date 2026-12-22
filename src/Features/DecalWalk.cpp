#include "DecalWalk.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <windows.h>

#include "EngineCode.h"
#include "MeshTreeWalk.h"
#include "src/Hooks/DetourTransaction.h"
#include "src/Platform/ModuleScanner.h"
#include "src/Platform/RelativeAddress.h"

namespace {
    using DecalWalk::Status;
    using WalkFunction = int (*)(const std::uint8_t*, const MeshTreeWalk::Node*, MeshTreeWalk::Query*);

    constexpr char kWalkPattern[] = "40 53 55 57 48 81 EC 30 01 00 00 48 8B 05 ? ? ? ? 48 33 C4 48 89 84 24 90 00 00 00 48 8B FA 48 8B E9 49 8D 50 20 48 8B CF 49 8B D8 E8";
    constexpr std::size_t kWalkBytes = 0x438;
    constexpr std::uint64_t kWalkHash = 0x44210DF053403AC9ull;
    // Where the engine's walk calls its array growth, from its first byte.
    constexpr std::size_t kGrowAt = 0x3CF;
    constexpr std::size_t kReallocateAt = 0x3F0;

    // Game thread.
    WalkFunction g_originalWalk = nullptr;
    MeshTreeWalk::Memory g_memory{};
    bool g_lookupDone = false;
    bool g_found = false;
    bool g_attached = false;
    bool g_failed = false;
    std::atomic<Status> g_status{Status::Off};

    int HookedWalk(const std::uint8_t* bytes, const MeshTreeWalk::Node* root, MeshTreeWalk::Query* query) {
        if (!MeshTreeWalk::Supports(bytes, *root, *query)) return g_originalWalk(bytes, root, query);
        thread_local MeshTreeWalk::Levels levels;
        return MeshTreeWalk::Walk(*root, *query, g_memory, levels);
    }

    bool FindEngine() {
        if (g_lookupDone) return g_found;
        g_lookupDone = true;
        const BYTE* walk = ModuleScanner::FindPattern(kWalkPattern, L"Paladins.exe");
        if (!walk || EngineCode::Hash(walk, kWalkBytes) != kWalkHash) return false;
        g_memory.grow = RelativeAddress::ResolveCallTarget<decltype(g_memory.grow)>(walk + kGrowAt);
        g_memory.reallocate = RelativeAddress::ResolveCallTarget<decltype(g_memory.reallocate)>(walk + kReallocateAt);
        g_originalWalk = reinterpret_cast<WalkFunction>(const_cast<BYTE*>(walk));
        g_found = true;
        return true;
    }
} // namespace

namespace DecalWalk {
    void Update(const bool enabled) {
        if (enabled == g_attached || g_failed) return;
        if (enabled && !FindEngine()) {
            g_failed = true;
            g_status.store(Status::Unsupported, std::memory_order_relaxed);
            return;
        }
        DetourTransaction transaction("Performance decal walk", DetourTransaction::Threads::All);
        if (enabled) {
            transaction.Attach(&g_originalWalk, HookedWalk);
        } else {
            transaction.Detach(&g_originalWalk, HookedWalk);
        }
        if (!transaction.Commit()) {
            g_failed = true;
            g_status.store(g_attached ? Status::Active : Status::Unsupported, std::memory_order_relaxed);
            return;
        }
        g_attached = enabled;
        g_status.store(enabled ? Status::Active : Status::Off, std::memory_order_relaxed);
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_relaxed);
    }
} // namespace DecalWalk
