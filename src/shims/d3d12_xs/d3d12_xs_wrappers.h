#pragma once

#include "shims/d3d12_xs/d3d12_xs_types.h"

namespace xsx::d3d {

HRESULT CreateXboxDeviceObject(void* adapter,
                               const D3D12XBOX_CREATE_DEVICE_PARAMETERS* params,
                               REFIID riid,
                               void** pp_device) noexcept;

void SetVirtualMemoryConfig(const D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION& cfg) noexcept;

} // namespace xsx::d3d
