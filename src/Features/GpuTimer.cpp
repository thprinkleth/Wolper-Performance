#include "GpuTimer.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <d3d11.h>
#include <wrl/client.h>

namespace {
    using Microsoft::WRL::ComPtr;

    // Four slots keep queries three frames behind the GPU so GetData with
    // DONOTFLUSH completes without ever stalling the render thread.
    constexpr std::size_t kSlotCount = 4;

    struct QuerySlot {
        ComPtr<ID3D11Query> disjoint;
        ComPtr<ID3D11Query> start;
        ComPtr<ID3D11Query> end;
        bool pending = false;

        void Reset() {
            disjoint.Reset();
            start.Reset();
            end.Reset();
            pending = false;
        }
    };

    // Presentation thread only.
    IUnknown* g_deviceKey = nullptr;
    ComPtr<ID3D11DeviceContext> g_context;
    std::array<QuerySlot, kSlotCount> g_slots;
    std::size_t g_activeSlot = 0;
    bool g_hasActiveSlot = false;
    bool g_queriesReady = false;
    double g_smoothedMs = 0.0;

    std::atomic<double> g_gpuTimeMs{0.0};

    void ReleaseQueries() {
        for (QuerySlot& slot : g_slots)
            slot.Reset();
        g_context.Reset();
        g_deviceKey = nullptr;
        g_activeSlot = 0;
        g_hasActiveSlot = false;
        g_queriesReady = false;
        g_smoothedMs = 0.0;
        g_gpuTimeMs.store(0.0, std::memory_order_relaxed);
    }

    bool EnsureQueries(ID3D11Device* device) {
        if (g_queriesReady && g_deviceKey == device) return true;
        ReleaseQueries();
        if (!device) return false;

        device->GetImmediateContext(&g_context);
        if (!g_context) return false;

        D3D11_QUERY_DESC disjointDesc{};
        disjointDesc.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
        D3D11_QUERY_DESC timestampDesc{};
        timestampDesc.Query = D3D11_QUERY_TIMESTAMP;

        for (QuerySlot& slot : g_slots) {
            if (FAILED(device->CreateQuery(&disjointDesc, &slot.disjoint)) || FAILED(device->CreateQuery(&timestampDesc, &slot.start)) || FAILED(device->CreateQuery(&timestampDesc, &slot.end))) {
                ReleaseQueries();
                return false;
            }
        }
        g_deviceKey = device;
        g_queriesReady = true;
        return true;
    }

    void CollectReadySlots() {
        ID3D11DeviceContext* context = g_context.Get();
        for (std::size_t i = 0; i < kSlotCount; ++i) {
            QuerySlot& slot = g_slots[i];
            if (!slot.pending) continue;
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjointData{};
            const HRESULT disjointHr = context->GetData(slot.disjoint.Get(), &disjointData, sizeof(disjointData), D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (disjointHr == S_FALSE) continue;
            if (FAILED(disjointHr)) {
                slot.pending = false;
                continue;
            }
            std::uint64_t startTime = 0;
            std::uint64_t endTime = 0;
            const HRESULT startHr = context->GetData(slot.start.Get(), &startTime, sizeof(startTime), D3D11_ASYNC_GETDATA_DONOTFLUSH);
            const HRESULT endHr = context->GetData(slot.end.Get(), &endTime, sizeof(endTime), D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (startHr == S_FALSE || endHr == S_FALSE) continue;
            slot.pending = false;
            if (FAILED(startHr) || FAILED(endHr) || disjointData.Disjoint || disjointData.Frequency == 0 || endTime < startTime) continue;

            const double ms = static_cast<double>(endTime - startTime) * 1000.0 / static_cast<double>(disjointData.Frequency);
            if (ms > 0.0 && ms < 500.0) {
                g_smoothedMs = g_smoothedMs <= 0.0 ? ms : g_smoothedMs + (ms - g_smoothedMs) * 0.15;
                g_gpuTimeMs.store(g_smoothedMs, std::memory_order_relaxed);
            }
        }
    }
} // namespace

namespace GpuTimer {
    void OnPresent(const ProductPresentFrame& frame, const bool enabled) {
        if (!enabled || frame.graphics.renderer != ProductRenderer::D3D11 || !frame.graphics.device) {
            if (g_queriesReady) ReleaseQueries();
            return;
        }
        auto* device = static_cast<ID3D11Device*>(frame.graphics.device);
        if (!EnsureQueries(device)) return;

        ID3D11DeviceContext* context = g_context.Get();
        if (g_hasActiveSlot) {
            QuerySlot& closing = g_slots[g_activeSlot];
            context->End(closing.end.Get());
            context->End(closing.disjoint.Get());
            closing.pending = true;
            g_hasActiveSlot = false;
        }

        CollectReadySlots();

        const std::size_t nextSlot = (g_activeSlot + 1) % kSlotCount;
        if (!g_slots[nextSlot].pending) {
            g_activeSlot = nextSlot;
            QuerySlot& opening = g_slots[g_activeSlot];
            context->Begin(opening.disjoint.Get());
            context->End(opening.start.Get());
            g_hasActiveSlot = true;
        }
    }

    void OnResize() {
        if (g_queriesReady) ReleaseQueries();
    }

    double GpuTimeMs() {
        return g_gpuTimeMs.load(std::memory_order_relaxed);
    }
} // namespace GpuTimer
