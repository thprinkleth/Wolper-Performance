#include "GameAllocator.h"

#include <atomic>
#include <cstddef>
#include <cstring>
#include <windows.h>

#include <detours.h>
#include <mimalloc.h>

#include "src/Hooks/DetourTransaction.h"

namespace {
    using GameAllocator::Status;

    // The engine's allocator (FMallocAnsi, vtable 0x14287e3a0) passes every
    // request to the C runtime's _aligned_malloc, _aligned_realloc, and
    // _aligned_free through Paladins.exe's import table, while Scaleform,
    // Wwise, PhysX, and STL use malloc, calloc, realloc, and free from the
    // same MSVCR110.dll. mimalloc serves most requests from a page owned by
    // the calling thread without taking the Windows heap lock.
    //
    // Turning the option on redirects both sets of Paladins.exe import slots.
    // Because Paladins.exe can pass standard-heap blocks (e.g. std::string)
    // across DLL boundaries into MSVCP110.dll or MSVCR110.dll, we also detour
    // MSVCR110.dll's exported free, realloc, _msize, _expand, and _recalloc
    // so any caller in the process safely dispatches mimalloc blocks. Those
    // dispatchers stay in place when turned off, since mimalloc blocks outlive
    // the toggle.
    using AlignedMallocFn = void*(__cdecl*)(std::size_t, std::size_t);
    using AlignedReallocFn = void*(__cdecl*)(void*, std::size_t, std::size_t);
    using AlignedFreeFn = void(__cdecl*)(void*);
    using AlignedMsizeFn = std::size_t(__cdecl*)(void*, std::size_t, std::size_t);

    using CrtMallocFn = void*(__cdecl*)(std::size_t);
    using CrtCallocFn = void*(__cdecl*)(std::size_t, std::size_t);
    using CrtReallocFn = void*(__cdecl*)(void*, std::size_t);
    using CrtFreeFn = void(__cdecl*)(void*);
    using CrtMsizeFn = std::size_t(__cdecl*)(void*);
    using CrtExpandFn = void*(__cdecl*)(void*, std::size_t);
    using CrtRecallocFn = void*(__cdecl*)(void*, std::size_t, std::size_t);

    struct ImportSlots {
        void** alignedAllocate = nullptr;
        void** alignedReallocate = nullptr;
        void** alignedRelease = nullptr;
        void** crtMalloc = nullptr;
        void** crtCalloc = nullptr;
        void** crtRealloc = nullptr;
        void** crtFree = nullptr;
        HMODULE alignedModule = nullptr;
        HMODULE crtModule = nullptr;
        // The imported module whose functions the enumeration is visiting.
        HMODULE module = nullptr;
    };

    // Set before slots or detours point here, then only read.
    AlignedMallocFn g_runtimeAlignedMalloc = nullptr;
    AlignedReallocFn g_origMsvcrAlignedRealloc = nullptr;
    AlignedFreeFn g_origMsvcrAlignedFree = nullptr;
    AlignedMsizeFn g_origMsvcrAlignedMsize = nullptr;
    std::atomic<AlignedMallocFn> g_currentAlignedMalloc{nullptr};

    CrtMallocFn g_runtimeCrtMalloc = nullptr;
    CrtCallocFn g_runtimeCrtCalloc = nullptr;
    CrtReallocFn g_origMsvcrRealloc = nullptr;
    CrtFreeFn g_origMsvcrFree = nullptr;
    CrtFreeFn g_origMsvcrDelete = nullptr;
    CrtFreeFn g_origMsvcrDeleteArray = nullptr;
    CrtMsizeFn g_origMsvcrMsize = nullptr;
    CrtExpandFn g_origMsvcrExpand = nullptr;
    CrtRecallocFn g_origMsvcrRecalloc = nullptr;
    std::atomic<CrtMallocFn> g_currentCrtMalloc{nullptr};

    // Game thread.
    bool g_lookupDone = false;
    ImportSlots g_slots;
    bool g_alignedDetoured = false;
    bool g_alignedDispatching = false;
    bool g_crtDetoured = false;
    bool g_crtDispatching = false;
    bool g_serving = false;
    std::atomic<Status> g_status{Status::Off};

    void* __cdecl AlignedMalloc(const std::size_t size, const std::size_t alignment) {
        return mi_malloc_aligned(size, alignment);
    }

    void __cdecl AlignedFree(void* block) {
        if (!block) return;
        if (mi_is_in_heap_region(block)) {
            mi_free(block);
        } else {
            g_origMsvcrAlignedFree(block);
        }
    }

    // Matches _aligned_realloc: no block allocates, and size zero frees.
    void* __cdecl AlignedRealloc(void* block, const std::size_t size, const std::size_t alignment) {
        if (!block) return g_currentAlignedMalloc.load(std::memory_order_relaxed)(size, alignment);
        if (!mi_is_in_heap_region(block)) return g_origMsvcrAlignedRealloc(block, size, alignment);
        if (size == 0) {
            mi_free(block);
            return nullptr;
        }
        return mi_realloc_aligned(block, size, alignment);
    }

    void* __cdecl DetouredMsvcrAlignedRealloc(void* block, const std::size_t size, const std::size_t alignment) {
        if (!block || !mi_is_in_heap_region(block)) return g_origMsvcrAlignedRealloc(block, size, alignment);
        if (size == 0) {
            mi_free(block);
            return nullptr;
        }
        return mi_realloc_aligned(block, size, alignment);
    }

    std::size_t __cdecl DetouredMsvcrAlignedMsize(void* block, const std::size_t alignment, const std::size_t offset) {
        if (block && mi_is_in_heap_region(block)) return mi_usable_size(block);
        return g_origMsvcrAlignedMsize(block, alignment, offset);
    }

    void* __cdecl CrtMalloc(const std::size_t size) {
        return mi_malloc(size);
    }

    void* __cdecl CrtCalloc(const std::size_t count, const std::size_t size) {
        return mi_calloc(count, size);
    }

    void __cdecl CrtFree(void* block) {
        if (!block) return;
        if (mi_is_in_heap_region(block)) {
            mi_free(block);
        } else {
            g_origMsvcrFree(block);
        }
    }

    void* __cdecl CrtRealloc(void* block, const std::size_t size) {
        if (!block) return g_currentCrtMalloc.load(std::memory_order_relaxed)(size);
        if (!mi_is_in_heap_region(block)) return g_origMsvcrRealloc(block, size);
        if (size == 0) {
            mi_free(block);
            return nullptr;
        }
        return mi_realloc(block, size);
    }

    void* __cdecl DetouredMsvcrRealloc(void* block, const std::size_t size) {
        if (!block || !mi_is_in_heap_region(block)) return g_origMsvcrRealloc(block, size);
        if (size == 0) {
            mi_free(block);
            return nullptr;
        }
        return mi_realloc(block, size);
    }

    std::size_t __cdecl DetouredMsvcrMsize(void* block) {
        if (block && mi_is_in_heap_region(block)) return mi_usable_size(block);
        return g_origMsvcrMsize(block);
    }

    // Standard _expand returns nullptr when a block cannot grow in place,
    // causing callers to fall back to realloc.
    void* __cdecl DetouredMsvcrExpand(void* block, const std::size_t size) {
        if (block && mi_is_in_heap_region(block)) return nullptr;
        return g_origMsvcrExpand(block, size);
    }

    void __cdecl DetouredMsvcrDelete(void* block) {
        if (!block) return;
        if (mi_is_in_heap_region(block)) {
            mi_free(block);
        } else {
            g_origMsvcrDelete(block);
        }
    }

    void __cdecl DetouredMsvcrDeleteArray(void* block) {
        if (!block) return;
        if (mi_is_in_heap_region(block)) {
            mi_free(block);
        } else {
            g_origMsvcrDeleteArray(block);
        }
    }

    void* __cdecl DetouredMsvcrRecalloc(void* block, const std::size_t count, const std::size_t size) {
        if (!block || !mi_is_in_heap_region(block)) return g_origMsvcrRecalloc(block, count, size);
        if (count == 0 || size == 0) {
            mi_free(block);
            return nullptr;
        }
        return mi_recalloc(block, count, size);
    }

    BOOL CALLBACK VisitImportedModule(void* context, const HMODULE module, LPCSTR) {
        static_cast<ImportSlots*>(context)->module = module;
        return TRUE;
    }

    // Takes a slot only while it still holds the runtime's own function.
    BOOL CALLBACK VisitImport(void* context, DWORD, const LPCSTR name, void** slot) {
        auto& slots = *static_cast<ImportSlots*>(context);
        if (!name || !slot || !slots.module || *slot != reinterpret_cast<void*>(GetProcAddress(slots.module, name))) return TRUE;
        if (std::strcmp(name, "_aligned_malloc") == 0) {
            slots.alignedAllocate = slot;
            slots.alignedModule = slots.module;
        }
        if (std::strcmp(name, "_aligned_realloc") == 0) slots.alignedReallocate = slot;
        if (std::strcmp(name, "_aligned_free") == 0) slots.alignedRelease = slot;
        if (std::strcmp(name, "malloc") == 0) {
            slots.crtMalloc = slot;
            slots.crtModule = slots.module;
        }
        if (std::strcmp(name, "calloc") == 0) slots.crtCalloc = slot;
        if (std::strcmp(name, "realloc") == 0) slots.crtRealloc = slot;
        if (std::strcmp(name, "free") == 0) slots.crtFree = slot;
        return TRUE;
    }

    bool HasCrtSlots() {
        return g_slots.crtModule && g_slots.crtMalloc && g_slots.crtCalloc && g_slots.crtRealloc && g_slots.crtFree && g_origMsvcrFree && g_origMsvcrRealloc && g_origMsvcrMsize && g_origMsvcrExpand && g_origMsvcrRecalloc;
    }

    bool Lookup() {
        const HMODULE game = GetModuleHandleW(L"Paladins.exe");
        if (!game || !DetourEnumerateImportsEx(game, &g_slots, VisitImportedModule, VisitImport)) return false;
        if (!g_slots.alignedAllocate || !g_slots.alignedReallocate || !g_slots.alignedRelease) return false;
        g_runtimeAlignedMalloc = reinterpret_cast<AlignedMallocFn>(*g_slots.alignedAllocate);
        g_origMsvcrAlignedRealloc = reinterpret_cast<AlignedReallocFn>(*g_slots.alignedReallocate);
        g_origMsvcrAlignedFree = reinterpret_cast<AlignedFreeFn>(*g_slots.alignedRelease);
        if (g_slots.alignedModule) {
            g_origMsvcrAlignedMsize = reinterpret_cast<AlignedMsizeFn>(GetProcAddress(g_slots.alignedModule, "_aligned_msize"));
        }
        g_currentAlignedMalloc.store(g_runtimeAlignedMalloc, std::memory_order_relaxed);

        if (g_slots.crtModule && g_slots.crtMalloc && g_slots.crtCalloc && g_slots.crtRealloc && g_slots.crtFree) {
            g_runtimeCrtMalloc = reinterpret_cast<CrtMallocFn>(*g_slots.crtMalloc);
            g_runtimeCrtCalloc = reinterpret_cast<CrtCallocFn>(*g_slots.crtCalloc);
            g_origMsvcrFree = reinterpret_cast<CrtFreeFn>(GetProcAddress(g_slots.crtModule, "free"));
            g_origMsvcrDelete = reinterpret_cast<CrtFreeFn>(GetProcAddress(g_slots.crtModule, "??3@YAXPEAX@Z"));
            g_origMsvcrDeleteArray = reinterpret_cast<CrtFreeFn>(GetProcAddress(g_slots.crtModule, "??_V@YAXPEAX@Z"));
            g_origMsvcrRealloc = reinterpret_cast<CrtReallocFn>(GetProcAddress(g_slots.crtModule, "realloc"));
            g_origMsvcrMsize = reinterpret_cast<CrtMsizeFn>(GetProcAddress(g_slots.crtModule, "_msize"));
            g_origMsvcrExpand = reinterpret_cast<CrtExpandFn>(GetProcAddress(g_slots.crtModule, "_expand"));
            g_origMsvcrRecalloc = reinterpret_cast<CrtRecallocFn>(GetProcAddress(g_slots.crtModule, "_recalloc"));
            g_currentCrtMalloc.store(g_runtimeCrtMalloc, std::memory_order_relaxed);
        }
        return true;
    }

    bool WriteSlot(void** slot, void* function) {
        DWORD protection = 0;
        if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &protection)) return false;
        InterlockedExchangePointer(slot, function);
        VirtualProtect(slot, sizeof(void*), protection, &protection);
        return true;
    }

    bool StartAlignedDispatching() {
        if (g_alignedDispatching) return true;
        if (!g_alignedDetoured) {
            // Detour MSVCR110's exported aligned deallocation/resize entry points
            // so sibling DLLs (such as MctsInterface.dll) never dereference a
            // mimalloc block header or pass it straight to Wine's HeapFree.
            DetourTransaction transaction("Performance aligned allocator", DetourTransaction::Threads::All);
            transaction.Attach(&g_origMsvcrAlignedFree, AlignedFree);
            transaction.Attach(&g_origMsvcrAlignedRealloc, DetouredMsvcrAlignedRealloc);
            if (g_origMsvcrAlignedMsize) transaction.Attach(&g_origMsvcrAlignedMsize, DetouredMsvcrAlignedMsize);
            if (!transaction.Commit()) return false;
            g_alignedDetoured = true;
        }
        // Free first: realloc may hand a block to it.
        g_alignedDispatching = WriteSlot(g_slots.alignedRelease, reinterpret_cast<void*>(&AlignedFree)) && WriteSlot(g_slots.alignedReallocate, reinterpret_cast<void*>(&AlignedRealloc));
        return g_alignedDispatching;
    }

    bool StartCrtDispatching() {
        if (g_crtDispatching) return true;
        if (!HasCrtSlots()) return false;
        if (!g_crtDetoured) {
            // Detour MSVCR110's exported deallocation/resize entry points first so
            // blocks passed into other DLLs (MSVCP110, MctsInterface) dispatch
            // safely. Under Wine, operator delete (??3@YAXPEAX@Z) and delete[]
            // (??_V@YAXPEAX@Z) can jump straight to HeapFree instead of free.
            DetourTransaction transaction("Performance CRT allocator", DetourTransaction::Threads::All);
            transaction.Attach(&g_origMsvcrFree, CrtFree);
            if (g_origMsvcrDelete && g_origMsvcrDelete != g_origMsvcrFree) transaction.Attach(&g_origMsvcrDelete, DetouredMsvcrDelete);
            if (g_origMsvcrDeleteArray && g_origMsvcrDeleteArray != g_origMsvcrFree && g_origMsvcrDeleteArray != g_origMsvcrDelete) {
                transaction.Attach(&g_origMsvcrDeleteArray, DetouredMsvcrDeleteArray);
            }
            transaction.Attach(&g_origMsvcrRealloc, DetouredMsvcrRealloc);
            transaction.Attach(&g_origMsvcrMsize, DetouredMsvcrMsize);
            transaction.Attach(&g_origMsvcrExpand, DetouredMsvcrExpand);
            transaction.Attach(&g_origMsvcrRecalloc, DetouredMsvcrRecalloc);
            if (!transaction.Commit()) return false;
            g_crtDetoured = true;
        }
        g_crtDispatching = WriteSlot(g_slots.crtFree, reinterpret_cast<void*>(&CrtFree)) && WriteSlot(g_slots.crtRealloc, reinterpret_cast<void*>(&CrtRealloc));
        return g_crtDispatching;
    }

    bool Serve(const bool enabled) {
        if (enabled && !StartAlignedDispatching()) return false;
        const AlignedMallocFn alignedAllocate = enabled ? &AlignedMalloc : g_runtimeAlignedMalloc;
        const AlignedMallocFn previousAligned = g_currentAlignedMalloc.load(std::memory_order_relaxed);
        g_currentAlignedMalloc.store(alignedAllocate, std::memory_order_relaxed);
        if (!WriteSlot(g_slots.alignedAllocate, reinterpret_cast<void*>(alignedAllocate))) {
            g_currentAlignedMalloc.store(previousAligned, std::memory_order_relaxed);
            return false;
        }

        if (enabled ? StartCrtDispatching() : g_crtDispatching) {
            const CrtMallocFn crtMalloc = enabled ? &CrtMalloc : g_runtimeCrtMalloc;
            const CrtCallocFn crtCalloc = enabled ? &CrtCalloc : g_runtimeCrtCalloc;
            const CrtMallocFn previousCrt = g_currentCrtMalloc.load(std::memory_order_relaxed);
            g_currentCrtMalloc.store(crtMalloc, std::memory_order_relaxed);
            const bool mallocOk = WriteSlot(g_slots.crtMalloc, reinterpret_cast<void*>(crtMalloc));
            const bool callocOk = WriteSlot(g_slots.crtCalloc, reinterpret_cast<void*>(crtCalloc));
            if (!mallocOk) g_currentCrtMalloc.store(previousCrt, std::memory_order_relaxed);
            if (!mallocOk && callocOk) WriteSlot(g_slots.crtCalloc, reinterpret_cast<void*>(enabled ? g_runtimeCrtCalloc : &CrtCalloc));
        }
        return true;
    }
} // namespace

namespace GameAllocator {
    void Update(const bool enabled) {
        if (enabled && !g_lookupDone) {
            g_lookupDone = true;
            Lookup();
        }
        if (enabled && !g_runtimeAlignedMalloc) {
            g_status.store(Status::Unsupported, std::memory_order_relaxed);
            return;
        }
        if (enabled != g_serving && g_runtimeAlignedMalloc && Serve(enabled)) g_serving = enabled;
        g_status.store(g_serving ? Status::Active : Status::Off, std::memory_order_relaxed);
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_relaxed);
    }
} // namespace GameAllocator
