#pragma once

#include "common/telemetry.h"

#include <d3d12.h>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace xsx::d3d {

class ScopedPsoTelemetry {
public:
    ScopedPsoTelemetry() noexcept : start_qpc_(xsx::QueryQpcNow()) {}

    void Finish(bool created_native, bool failed_d3d_or_compile) noexcept;

private:
    std::int64_t start_qpc_ = 0;
    bool finished_ = false;
};

void RecordDrawTelemetry(bool executed) noexcept;
void RecordDispatchTelemetry(bool executed) noexcept;
void RecordIndirectTelemetry(bool executed) noexcept;
void RecordMeshDispatchTelemetry(bool executed) noexcept;
void RecordDesktopPresent(std::uint64_t frame) noexcept;
bool DredShaderMarkersEnabled() noexcept;
void RecordSubmittedShaderMarkers(ID3D12GraphicsCommandList* list, const std::vector<std::string>& markers);

// Diagnostic only. Samples native fence values without adding a GPU wait.
class QueueFenceTrace {
public:
    explicit QueueFenceTrace(ID3D12CommandQueue* queue);
    ~QueueFenceTrace();
    void Observe(const char* operation, ID3D12Fence* fence, UINT64 target, HRESULT result,
                 const std::string& lists = {});
private:
    struct State;
    std::unique_ptr<State> state_;
};

void RecordFormatSanitizeTelemetry(DXGI_FORMAT before_fmt, DXGI_FORMAT after_fmt) noexcept;
void RecordTopologyApproxTelemetry() noexcept;
void LogDredReportOnce(ID3D12Device* dev) noexcept;
void PollDeviceRemovedTelemetry(ID3D12Device* native_dev) noexcept;
// PKT-33 (RA N-01): logs the shader loop safety-net records of the device (d3d12_xs_wrappers.cpp).
void DrainNetReportsForNative(ID3D12Device* native_dev, const char* when) noexcept;
// Diagnostic only (XSX_TRACE_COMPUTE_TABLES): folded indirect arguments recorded for the traced shader.
void DumpTracedIndirectFolds() noexcept;
// Logs DRED as soon as the device is removed, independent of the API call that notices it first.
// Uses a fence event for UINT64_MAX, which signals on device removal.
void WatchDeviceRemoval(ID3D12Device* native_dev) noexcept;
void UnwatchDeviceRemoval(ID3D12Device* native_dev) noexcept;
void UnwatchDeviceRemoval(ID3D12Device* native_dev) noexcept;

} // namespace xsx::d3d
