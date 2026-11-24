#pragma once

#include "shims/d3d12_xs/d3d12_xs_types.h"

namespace xsx::d3d {

HRESULT CreateXboxDeviceObject(void* adapter,
                               const D3D12XBOX_CREATE_DEVICE_PARAMETERS* params,
                               REFIID riid,
                               void** pp_device) noexcept;

void SetVirtualMemoryConfig(const D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION& cfg) noexcept;

HRESULT SerializeRootSignatureWithAgility(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc,
                                          ID3DBlob** blob,
                                          ID3DBlob** error_blob) noexcept;

HRESULT CreateRootSignatureDeserializerWithAgility(LPCVOID src_data,
                                                   SIZE_T src_data_size,
                                                   REFIID interface_iid,
                                                   void** pp_deserializer) noexcept;

} // namespace xsx::d3d
