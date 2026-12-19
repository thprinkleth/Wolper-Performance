#include "SpinLocks.h"

#include <atomic>
#include <cstring>
#include <windows.h>

#include <detours.h>

namespace {
    using SpinLocks::Status;

    // 4000 is Microsoft's recommended spin count for hot heap/engine locks
    // (~2-4 us of pause iterations on modern CPUs). Windows stores flags such
    // as RTL_CRITICAL_SECTION_FLAG_DYNAMIC_SPIN in the upper byte of
    // SpinCount, while the low 24 bits hold the effective spin count.
    constexpr DWORD kSpinCount = 4000;
    constexpr ULONG_PTR kSpinCountMask = 0x00FFFFFFu;

    using InitCriticalSectionFn = void(WINAPI*)(LPCRITICAL_SECTION);
    using EnterCriticalSectionFn = void(WINAPI*)(LPCRITICAL_SECTION);

    struct ImportSlots {
        void** initCriticalSection = nullptr;
        void** enterCriticalSection = nullptr;
        HMODULE module = nullptr;
    };

    // Written once before any IAT slot points at our functions.
    InitCriticalSectionFn g_origInitCriticalSection = nullptr;
    EnterCriticalSectionFn g_origEnterCriticalSection = nullptr;

    // Game thread.
    bool g_lookupDone = false;
    bool g_supported = false;
    bool g_active = false;
    ImportSlots g_slots;
    std::atomic<Status> g_status{Status::Off};

    void WINAPI HookedInitCriticalSection(const LPCRITICAL_SECTION cs) {
        if (!cs || !InitializeCriticalSectionAndSpinCount(cs, kSpinCount)) {
            g_origInitCriticalSection(cs);
        }
    }

    void WINAPI HookedEnterCriticalSection(const LPCRITICAL_SECTION cs) {
        if (cs && (cs->SpinCount & kSpinCountMask) < kSpinCount) {
            SetCriticalSectionSpinCount(cs, kSpinCount);
        }
        g_origEnterCriticalSection(cs);
    }

    BOOL CALLBACK VisitImportedModule(void* context, const HMODULE module, LPCSTR) {
        static_cast<ImportSlots*>(context)->module = module;
        return TRUE;
    }

    BOOL CALLBACK VisitImport(void* context, DWORD, const LPCSTR name, void** slot) {
        auto& slots = *static_cast<ImportSlots*>(context);
        if (!name || !slot || !slots.module || *slot != reinterpret_cast<void*>(GetProcAddress(slots.module, name))) return TRUE;
        if (std::strcmp(name, "InitializeCriticalSection") == 0) slots.initCriticalSection = slot;
        if (std::strcmp(name, "EnterCriticalSection") == 0) slots.enterCriticalSection = slot;
        return TRUE;
    }

    bool WriteSlot(void** slot, void* function) {
        DWORD protection = 0;
        if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &protection)) return false;
        InterlockedExchangePointer(slot, function);
        VirtualProtect(slot, sizeof(void*), protection, &protection);
        return true;
    }

    bool Lookup() {
        SYSTEM_INFO info{};
        GetSystemInfo(&info);
        if (info.dwNumberOfProcessors <= 1) return false;
        const HMODULE game = GetModuleHandleW(L"Paladins.exe");
        if (!game || !DetourEnumerateImportsEx(game, &g_slots, VisitImportedModule, VisitImport)) return false;
        if (!g_slots.initCriticalSection || !g_slots.enterCriticalSection) return false;
        g_origInitCriticalSection = reinterpret_cast<InitCriticalSectionFn>(*g_slots.initCriticalSection);
        g_origEnterCriticalSection = reinterpret_cast<EnterCriticalSectionFn>(*g_slots.enterCriticalSection);
        return g_origInitCriticalSection && g_origEnterCriticalSection;
    }

    bool Apply(const bool enabled) {
        const bool initOk = WriteSlot(g_slots.initCriticalSection, reinterpret_cast<void*>(enabled ? &HookedInitCriticalSection : g_origInitCriticalSection));
        const bool enterOk = WriteSlot(g_slots.enterCriticalSection, reinterpret_cast<void*>(enabled ? &HookedEnterCriticalSection : g_origEnterCriticalSection));
        return initOk && enterOk;
    }
} // namespace

namespace SpinLocks {
    void Update(const bool enabled) {
        if (enabled && !g_lookupDone) {
            g_lookupDone = true;
            g_supported = Lookup();
        }
        if (enabled && !g_supported) {
            g_status.store(Status::Unsupported, std::memory_order_relaxed);
            return;
        }
        if (enabled != g_active && g_supported && Apply(enabled)) g_active = enabled;
        g_status.store(g_active ? Status::Active : Status::Off, std::memory_order_relaxed);
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_relaxed);
    }
} // namespace SpinLocks
