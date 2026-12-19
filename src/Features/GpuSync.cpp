#include "GpuSync.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <d3d11.h>
#include <intrin.h>
#include <windows.h>

#include "src/Hooks/DetourTransaction.h"
#include "src/Platform/ModuleScanner.h"

namespace {
    using GpuSync::Status;

    // ==================== Occlusion-query spin loop ====================
    // FD3D11DynamicRHI::GetQueryData (0x140ca3174) flushes on its first
    // GetData call (0x140ca30ae), then spins on a second GetData call that
    // also passes Flags = 0, forcing redundant flush attempts on every poll.
    // Changing that immediate byte from 0 to D3D11_ASYNC_GETDATA_DONOTFLUSH
    // (1) stops the redundant flushes while keeping the initial flush intact.
    constexpr char kQuerySpinPattern[] = "48 8B 86 00 02 00 00 48 8B 48 04 48 8B 01 C7 44 24 20 00 00 00 00 45 8B CE 4D 8B C7 49 8B D4 FF 90 E8 00 00 00 8B D8 85 FF 74 0D 48 8D 0D ? ? ? ? FF 15 ? ? ? ? 48 8D 8C 24 B0 00 00 00";
    constexpr std::size_t kQueryFlagOffset = 0x12;

    // ==================== Frame-end GPU event query ====================
    // FD3D11EventQuery::WaitForCompletion (0x140cb35e0) busy-spins calling
    // ID3D11DeviceContext::GetData(..., Flags = 0) with no pause instruction,
    // triggering flush attempts and starving sibling threads while waiting
    // for the previous frame's GPU work.
    constexpr char kWaitForCompletionPattern[] = "40 53 55 56 57 41 54 41 55 41 56 41 57 48 81 EC 88 00 00 00 48 C7 44 24 38 FE FF FF FF 0F 29 74 24 70 0F 29 7C 24 60 4C 8B F9 45 33 ED 44 89 AC 24 D0 00 00 00";
    constexpr std::size_t kLockFlagInstructionOffset = 0x5D; // 8B 1D <disp32>
    constexpr std::size_t kCritSecInstructionOffset = 0x74;  // 48 8D 0D <disp32>
    constexpr std::size_t kD3DRhiOffset = 0x24;
    constexpr std::size_t kQueryOffset = 0x2C;
    constexpr std::size_t kContextWrapperOffset = 0x200;
    constexpr std::size_t kContextInWrapperOffset = 0x04;
    constexpr double kTimeoutSeconds = 0.5;

    using WaitForCompletionFn = void (*)(void* eventQuery);

    // Game thread.
    bool g_lookupDone = false;
    BYTE* g_queryFlagByte = nullptr;
    bool g_queryPatched = false;
    bool g_waitHooked = false;

    // Shared with render thread (written before hook attaches, then read-only).
    WaitForCompletionFn g_originalWait = nullptr;
    const volatile LONG* g_lockEnabled = nullptr;
    CRITICAL_SECTION* g_contextLock = nullptr;
    std::atomic<bool> g_waitEnabled{false};
    std::atomic<bool> g_measureWait{false};
    std::atomic<std::int64_t> g_frameWaitTicks{0};
    std::atomic<Status> g_status{Status::Off};

    template<typename T>
    T* RipTarget(BYTE* instruction, const std::size_t length) {
        return reinterpret_cast<T*>(instruction + length + *reinterpret_cast<const std::int32_t*>(instruction + length - 4));
    }

    std::int64_t Now() {
        LARGE_INTEGER ticks{};
        QueryPerformanceCounter(&ticks);
        return ticks.QuadPart;
    }

    std::int64_t TimeoutTicks() {
        static const std::int64_t ticks = [] {
            LARGE_INTEGER freq{};
            QueryPerformanceFrequency(&freq);
            return static_cast<std::int64_t>(static_cast<double>(freq.QuadPart) * kTimeoutSeconds);
        }();
        return ticks;
    }

    HRESULT PollEventQuery(ID3D11DeviceContext* context, ID3D11Query* query, UINT32& data, const UINT flags) {
        const bool lock = g_lockEnabled && *g_lockEnabled != 0;
        if (lock) EnterCriticalSection(g_contextLock);
        const HRESULT result = context->GetData(query, &data, sizeof(data), flags);
        if (lock) LeaveCriticalSection(g_contextLock);
        return result;
    }

    void WaitForCompletion(void* eventQuery) {
        if (!g_waitEnabled.load(std::memory_order_relaxed) || !eventQuery) {
            g_originalWait(eventQuery);
            return;
        }
        auto* bytes = static_cast<BYTE*>(eventQuery);
        auto* query = *reinterpret_cast<ID3D11Query**>(bytes + kQueryOffset);
        auto* rhi = *reinterpret_cast<BYTE**>(bytes + kD3DRhiOffset);
        auto* wrapper = rhi ? *reinterpret_cast<BYTE**>(rhi + kContextWrapperOffset) : nullptr;
        auto* context = wrapper ? *reinterpret_cast<ID3D11DeviceContext**>(wrapper + kContextInWrapperOffset) : nullptr;
        if (!query || !context) {
            g_originalWait(eventQuery);
            return;
        }

        const std::int64_t timeoutTicks = TimeoutTicks();
        for (;;) {
            UINT32 data = 0;
            // Flush once on the initial poll, matching the engine.
            HRESULT result = PollEventQuery(context, query, data, 0);
            if (result == S_FALSE) {
                const std::int64_t start = Now();
                while (result == S_FALSE) {
                    for (int pause = 0; pause < 16; ++pause)
                        _mm_pause();
                    result = PollEventQuery(context, query, data, D3D11_ASYNC_GETDATA_DONOTFLUSH);
                    if (Now() - start > timeoutTicks) {
                        // Fall back to the engine's timeout/logging path.
                        g_originalWait(eventQuery);
                        return;
                    }
                }
            }
            if (result == S_OK) {
                if (data != 0) return;
                continue;
            }
            // Device removed / hung / unexpected HRESULT: let the engine handle it.
            g_originalWait(eventQuery);
            return;
        }
    }

    void HookedWaitForCompletion(void* eventQuery) {
        if (!g_measureWait.load(std::memory_order_relaxed)) {
            WaitForCompletion(eventQuery);
            return;
        }
        const std::int64_t start = Now();
        WaitForCompletion(eventQuery);
        g_frameWaitTicks.store(Now() - start, std::memory_order_relaxed);
    }

    bool WriteQueryFlag(const BYTE flag) {
        if (!g_queryFlagByte) return false;
        DWORD protection = 0;
        if (!VirtualProtect(g_queryFlagByte, 1, PAGE_EXECUTE_READWRITE, &protection)) return false;
        *reinterpret_cast<volatile BYTE*>(g_queryFlagByte) = flag;
        VirtualProtect(g_queryFlagByte, 1, protection, &protection);
        FlushInstructionCache(GetCurrentProcess(), g_queryFlagByte, 1);
        return true;
    }

    bool HookWaitForCompletion() {
        BYTE* fn = ModuleScanner::FindPattern(kWaitForCompletionPattern, L"Paladins.exe");
        if (!fn) return false;
        BYTE* lockInst = fn + kLockFlagInstructionOffset;
        BYTE* csInst = fn + kCritSecInstructionOffset;
        if (lockInst[0] != 0x8B || lockInst[1] != 0x1D || csInst[0] != 0x48 || csInst[1] != 0x8D || csInst[2] != 0x0D) return false;
        g_lockEnabled = RipTarget<const volatile LONG>(lockInst, 6);
        g_contextLock = RipTarget<CRITICAL_SECTION>(csInst, 7);
        g_originalWait = reinterpret_cast<WaitForCompletionFn>(fn);
        DetourTransaction transaction("Performance GPU sync", DetourTransaction::Threads::All);
        transaction.Attach(&g_originalWait, HookedWaitForCompletion);
        return transaction.Commit();
    }

    void Lookup() {
        g_lookupDone = true;
        if (BYTE* querySite = ModuleScanner::FindPattern(kQuerySpinPattern, L"Paladins.exe")) {
            g_queryFlagByte = querySite + kQueryFlagOffset;
        }
        g_waitHooked = HookWaitForCompletion();
    }
} // namespace

namespace GpuSync {
    void Update(const bool enabled, const bool measureFrameWait) {
        if ((enabled || measureFrameWait) && !g_lookupDone) Lookup();
        if (g_queryFlagByte && enabled != g_queryPatched) {
            if (WriteQueryFlag(enabled ? D3D11_ASYNC_GETDATA_DONOTFLUSH : 0)) g_queryPatched = enabled;
        }
        g_waitEnabled.store(enabled && g_waitHooked, std::memory_order_relaxed);
        g_measureWait.store(measureFrameWait && g_waitHooked, std::memory_order_relaxed);

        const int activeParts = (g_queryPatched ? 1 : 0) + (enabled && g_waitHooked ? 1 : 0);
        Status status = Status::Off;
        if (enabled) status = activeParts == 2 ? Status::Active : activeParts == 1 ? Status::Partial : Status::Unsupported;
        g_status.store(status, std::memory_order_relaxed);
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_relaxed);
    }

    std::int64_t TakeFrameWaitTicks() {
        return g_frameWaitTicks.exchange(0, std::memory_order_relaxed);
    }
} // namespace GpuSync
