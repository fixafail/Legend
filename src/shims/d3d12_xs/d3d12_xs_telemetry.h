#pragma once

#include "common/telemetry.h"

#include <d3d12.h>
#include <cstdint>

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

void RecordFormatSanitizeTelemetry(DXGI_FORMAT before_fmt, DXGI_FORMAT after_fmt) noexcept;
void RecordTopologyApproxTelemetry() noexcept;
void PollDeviceRemovedTelemetry(ID3D12Device* native_dev) noexcept;

} // namespace xsx::d3d
