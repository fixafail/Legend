#pragma once

#include <d3d12.h>

namespace xsx::d3d {

// A placed resource does not own its heap. This private interface holds the
// heap and identifies the imported buffers that support ordinary UAV states.
inline constexpr GUID kBackingHeapKey = {0xc209dfcc, 0xbd5f, 0x4d57, {0x99,0x8c,0x17,0x8d,0x9e,0x7d,0x42,0xd4}};

inline bool UsesDefaultBufferStates(ID3D12Resource* resource, D3D12_HEAP_TYPE type) noexcept {
    if (type == D3D12_HEAP_TYPE_DEFAULT) return true;
    if (type != D3D12_HEAP_TYPE_CUSTOM || !resource) return false;
    UINT size{};
    return SUCCEEDED(resource->GetPrivateData(kBackingHeapKey, &size, nullptr)) && size == sizeof(IUnknown*);
}

#ifdef XSX_ENABLE_TRACE_OP
UINT64 GpuBackingProbeMinimum() noexcept;
HRESULT CreateGpuBackingBuffer(ID3D12Device* device, UINT64 guest, const D3D12_RESOURCE_DESC& desc,
                               ID3D12Resource** output) noexcept;
bool GpuBackingsReadyToSubmit() noexcept;
#endif

} // namespace xsx::d3d
