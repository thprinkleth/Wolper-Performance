#include "ScriptCallCache.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <windows.h>

#include "IntervalSchedule.h"
#include "SDK.hpp"
#include "src/Hooks/DetourTransaction.h"
#include "src/Platform/ModuleScanner.h"

namespace {
    using ScriptCallCache::Status;

    // UObject::FindFunction(FName Name, UBOOL Global) (0x1401c72b0) searches
    // the object's state and its parent states unless Global, then its class
    // and every parent class, one hash map per level: about seven levels for
    // a champion's pawn. Every virtual or global script call and every event
    // the engine sends to script runs it.
    //   mov r10, [rcx+20h] (StateFrame)   mov r10, [r10+44h] (StateNode)
    //   test r8d, r8d (Global)            je class search: mov r10, [rbx+50h]
    constexpr char kFindFunctionPattern[] = "48 89 5C 24 08 4C 8B 51 20 33 C0 48 8B D9 4D 85 D2 0F 84 ? ? ? ? 4D 8B 52 44 4D 85 D2 0F 84 ? ? ? ? 45 85 C0 0F 85 ? ? ? ? 0F 1F 00 48 85 C0 0F 85 ? ? ? ? 45 8B 9A 20 01 00 00";
    constexpr std::size_t kClassSearchJumpEnd = 0x17;
    constexpr BYTE kClassLoad[] = {0x4C, 0x8B, 0x53, 0x50};
    constexpr std::size_t kStateNodeOffset = 0x44;
    static_assert(offsetof(UObject, ObjectFlags) == 0x10);
    static_assert(offsetof(UObject, StateFrame) == 0x20);
    static_assert(offsetof(UObject, Class) == 0x50);
    // RF_DisregardForGC: objects loaded at start-up into the permanent pool,
    // which garbage collection never frees. Only lookups on such classes and
    // states are kept, so an entry can never outlive what it names and the
    // cache never has to be emptied.
    constexpr std::uint64_t kDisregardForGC = 0x0000008000000000ull;

    using FindFunction = void* (*)(void* object, std::uint64_t name, int global);

    struct Entry {
        const void* owner;
        const void* state;
        std::uint64_t name;
        void* function;
    };

    // Two entries to a cache line, the newer first.
    struct alignas(64) Set {
        Entry ways[2];
    };
    constexpr int kSetBits = 12;

    FindFunction g_originalFindFunction = nullptr;
    // Zero pages until the cache first runs, and never freed, since the game
    // can still search while the process shuts down.
    Set g_sets[std::size_t{1} << kSetBits];
    std::atomic<bool> g_enabled{false};
    // Only the game thread uses the cache, so its entries need no locking;
    // other threads keep the game's own search.
    std::atomic<DWORD> g_gameThread{0};
    std::atomic<Status> g_status{Status::Off};
    std::atomic<float> g_lookupsPerFrame{0.f};
    std::atomic<float> g_hitShare{0.f};

    // Game thread.
    bool g_installAttempted = false;
    bool g_installed = false;
    std::uint64_t g_lookups = 0;
    std::uint64_t g_hits = 0;
    std::uint32_t g_frames = 0;
    double g_windowStart = 0.0;

    template<typename T>
    T Read(const void* base, const std::size_t offset) {
        T value;
        std::memcpy(&value, static_cast<const std::byte*>(base) + offset, sizeof(T));
        return value;
    }

    bool Permanent(const void* object) {
        return (Read<std::uint64_t>(object, offsetof(UObject, ObjectFlags)) & kDisregardForGC) != 0;
    }

    Set& SetFor(const void* owner, const void* state, const std::uint64_t name) {
        const std::uint64_t key = reinterpret_cast<std::uintptr_t>(owner) ^ (reinterpret_cast<std::uintptr_t>(state) << 1) ^ (name * 0x9E3779B97F4A7C15ull);
        return g_sets[(key * 0x9E3779B97F4A7C15ull) >> (64 - kSetBits)];
    }

    void* CachedFindFunction(void* object, const std::uint64_t name, const int global) {
        if (!g_enabled.load(std::memory_order_relaxed) || GetCurrentThreadId() != g_gameThread.load(std::memory_order_relaxed)) return g_originalFindFunction(object, name, global);
        const void* owner = Read<const void*>(object, offsetof(UObject, Class));
        if (!owner) return g_originalFindFunction(object, name, global);
        // The key holds what the search reads: the state only matters when it
        // is searched.
        const void* stateFrame = Read<const void*>(object, offsetof(UObject, StateFrame));
        const void* state = stateFrame && !global ? Read<const void*>(stateFrame, kStateNodeOffset) : nullptr;

        ++g_lookups;
        Set& set = SetFor(owner, state, name);
        if (set.ways[0].name == name && set.ways[0].owner == owner && set.ways[0].state == state) [[likely]] {
            ++g_hits;
            return set.ways[0].function;
        }
        if (set.ways[1].name == name && set.ways[1].owner == owner && set.ways[1].state == state) {
            ++g_hits;
            // Promote to MRU using registers already holding the key so no
            // temporary Entry struct forces a stack frame or stack canary.
            void* const function = set.ways[1].function;
            set.ways[1] = set.ways[0];
            set.ways[0] = {owner, state, name, function};
            return function;
        }
        void* function = g_originalFindFunction(object, name, global);
        if (Permanent(owner) && (!state || Permanent(state))) {
            set.ways[1] = set.ways[0];
            set.ways[0] = {owner, state, name, function};
        }
        return function;
    }

    bool Install() {
        BYTE* findFunction = ModuleScanner::FindPattern(kFindFunctionPattern, L"Paladins.exe");
        if (!findFunction) return false;
        // The class search the pattern jumps to must read the class where the
        // cache does.
        const BYTE* classSearch = findFunction + kClassSearchJumpEnd + *reinterpret_cast<const std::int32_t*>(findFunction + kClassSearchJumpEnd - 4);
        if (std::memcmp(classSearch, kClassLoad, sizeof(kClassLoad)) != 0) return false;
        g_originalFindFunction = reinterpret_cast<FindFunction>(findFunction);
        DetourTransaction transaction("Performance script call cache", DetourTransaction::Threads::All);
        transaction.Attach(&g_originalFindFunction, CachedFindFunction);
        return transaction.Commit();
    }

    void MeasureUsage() {
        ++g_frames;
        const double now = IntervalSchedule::Seconds();
        if (now - g_windowStart < 1.0) return;
        if (g_windowStart > 0.0) {
            g_lookupsPerFrame.store(static_cast<float>(g_lookups) / static_cast<float>(g_frames), std::memory_order_relaxed);
            g_hitShare.store(g_lookups ? static_cast<float>(g_hits) / static_cast<float>(g_lookups) : 0.f, std::memory_order_relaxed);
        }
        g_windowStart = now;
        g_lookups = 0;
        g_hits = 0;
        g_frames = 0;
    }
} // namespace

namespace ScriptCallCache {
    void Update(const bool enabled) {
        if (enabled) {
            g_gameThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
            if (!g_installAttempted) {
                g_installAttempted = true;
                g_installed = Install();
            }
        }
        const bool active = enabled && g_installed;
        g_enabled.store(active, std::memory_order_relaxed);
        if (active) MeasureUsage();
        g_status.store(!enabled ? Status::Off : active ? Status::Active : Status::Unsupported, std::memory_order_relaxed);
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_relaxed);
    }

    Usage CurrentUsage() {
        return {g_lookupsPerFrame.load(std::memory_order_relaxed), g_hitShare.load(std::memory_order_relaxed)};
    }
} // namespace ScriptCallCache
