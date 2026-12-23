#include "PendingCleanup.h"

#include <cstddef>
#include <windows.h>

#include "src/Hooks/DetourTransaction.h"
#include "src/Platform/ModuleScanner.h"
#include "src/Platform/RelativeAddress.h"

namespace {
    // The engine deletes what the rendering thread may still be using later,
    // from one of two lists: 0 for the game's objects, 1 for the renderer's
    // resources. BeginCleanup (0x140704e30) adds to a list under its lock from
    // any thread. The function that takes a list away to delete what is on it
    // (0x14070ea20) doesn't lock, so an add in progress went on writing to a
    // list that was being read and freed: the object was never deleted, or
    // the loop over the list called into a place not written yet.
    constexpr char kTakePattern[] = "48 8D 05 ? ? ? ? 48 8D 15 ? ? ? ? 85 C9 48 0F 44 D0 48 8B 02 48 C7 02 00 00 00 00 C3";
    constexpr std::size_t kTakenListAt[] = {0x00, 0x07};
    // In BeginCleanup, where it picks the lock and the list.
    constexpr char kPickPattern[] = "48 8D 3D ? ? ? ? 48 8D 1D ? ? ? ? 85 D2 74 0E 48 8D 3D ? ? ? ? 48 8D 1D ? ? ? ? 48 89 7C 24 60 48 8B 47 38 FF 00 48 8D 4F 08 FF 15";
    constexpr std::size_t kLockAt[] = {0x00, 0x12};
    constexpr std::size_t kListAt[] = {0x07, 0x19};
    constexpr std::size_t kCriticalSectionOffset = 8;

    using TakeFunction = void* (*)(int list);

    TakeFunction g_originalTake = nullptr;
    CRITICAL_SECTION* g_locks[2]{};

    void* LockedTake(const int list) {
        CRITICAL_SECTION* const lock = g_locks[list ? 1 : 0];
        EnterCriticalSection(lock);
        void* const taken = g_originalTake(list);
        LeaveCriticalSection(lock);
        return taken;
    }

    void Install() {
        BYTE* const take = ModuleScanner::FindPattern(kTakePattern, L"Paladins.exe");
        const BYTE* const pick = ModuleScanner::FindPattern(kPickPattern, L"Paladins.exe");
        if (!take || !pick) return;
        for (int list = 0; list < 2; ++list) {
            if (RelativeAddress::ResolveRipRelativeTarget<void*>(take + kTakenListAt[list]) != RelativeAddress::ResolveRipRelativeTarget<void*>(pick + kListAt[list])) return;
            g_locks[list] = reinterpret_cast<CRITICAL_SECTION*>(RelativeAddress::ResolveRipRelativeTarget<BYTE*>(pick + kLockAt[list]) + kCriticalSectionOffset);
        }
        g_originalTake = reinterpret_cast<TakeFunction>(take);
        DetourTransaction transaction("Performance pending clean-up", DetourTransaction::Threads::All);
        transaction.Attach(&g_originalTake, LockedTake);
        transaction.Commit();
    }
} // namespace

namespace PendingCleanup {
    void Update() {
        static bool tried = false;
        if (tried) return;
        tried = true;
        Install();
    }
} // namespace PendingCleanup
